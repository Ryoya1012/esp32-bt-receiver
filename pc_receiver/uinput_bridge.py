import sys
import os
import time
import termios
import subprocess
import struct
import glob
import serial

try:
    import evdev
    from evdev import UInput, ecodes, AbsInfo
except ImportError:
    print("Error: 'evdev' library not found.")
    print("Please install it using: sudo apt install python3-evdev  OR  pip install evdev")
    sys.exit(1)

# HID Keyboard Usage Code to Linux Evdev Key Code mapping table
HID_TO_EVDEV = {
    0x04: ecodes.KEY_A, 0x05: ecodes.KEY_B, 0x06: ecodes.KEY_C, 0x07: ecodes.KEY_D,
    0x08: ecodes.KEY_E, 0x09: ecodes.KEY_F, 0x0A: ecodes.KEY_G, 0x0B: ecodes.KEY_H,
    0x0C: ecodes.KEY_I, 0x0D: ecodes.KEY_J, 0x0E: ecodes.KEY_K, 0x0F: ecodes.KEY_L,
    0x10: ecodes.KEY_M, 0x11: ecodes.KEY_N, 0x12: ecodes.KEY_O, 0x13: ecodes.KEY_P,
    0x14: ecodes.KEY_Q, 0x15: ecodes.KEY_R, 0x16: ecodes.KEY_S, 0x17: ecodes.KEY_T,
    0x18: ecodes.KEY_U, 0x19: ecodes.KEY_V, 0x1A: ecodes.KEY_W, 0x1B: ecodes.KEY_X,
    0x1C: ecodes.KEY_Y, 0x1D: ecodes.KEY_Z,
    0x1E: ecodes.KEY_1, 0x1F: ecodes.KEY_2, 0x20: ecodes.KEY_3, 0x21: ecodes.KEY_4,
    0x22: ecodes.KEY_5, 0x23: ecodes.KEY_6, 0x24: ecodes.KEY_7, 0x25: ecodes.KEY_8,
    0x26: ecodes.KEY_9, 0x27: ecodes.KEY_0,
    0x28: ecodes.KEY_ENTER, 0x29: ecodes.KEY_ESC, 0x2A: ecodes.KEY_BACKSPACE,
    0x2B: ecodes.KEY_TAB, 0x2C: ecodes.KEY_SPACE, 0x2D: ecodes.KEY_MINUS,
    0x2E: ecodes.KEY_EQUAL, 0x2F: ecodes.KEY_LEFTBRACE, 0x30: ecodes.KEY_RIGHTBRACE,
    0x31: ecodes.KEY_BACKSLASH, 0x33: ecodes.KEY_SEMICOLON, 0x34: ecodes.KEY_APOSTROPHE,
    # On XKB jp, both LANG5 and the physical grave key should reach <HZTG>.
    0x94: ecodes.KEY_GRAVE,
    0x35: ecodes.KEY_GRAVE, 0x36: ecodes.KEY_COMMA, 0x37: ecodes.KEY_DOT,
    0x38: ecodes.KEY_SLASH, 0x39: ecodes.KEY_CAPSLOCK,
    0x3A: ecodes.KEY_F1, 0x3B: ecodes.KEY_F2, 0x3C: ecodes.KEY_F3, 0x3D: ecodes.KEY_F4,
    0x3E: ecodes.KEY_F5, 0x3F: ecodes.KEY_F6, 0x40: ecodes.KEY_F7, 0x41: ecodes.KEY_F8,
    0x42: ecodes.KEY_F9, 0x43: ecodes.KEY_F10, 0x44: ecodes.KEY_F11, 0x45: ecodes.KEY_F12,
    0x4A: ecodes.KEY_HOME, 0x4B: ecodes.KEY_PAGEUP, 0x4C: ecodes.KEY_DELETE,
    0x4D: ecodes.KEY_END, 0x4E: ecodes.KEY_PAGEDOWN, 0x4F: ecodes.KEY_RIGHT,
    0x50: ecodes.KEY_LEFT, 0x51: ecodes.KEY_DOWN, 0x52: ecodes.KEY_UP,
}

MODIFIER_KEYS = [
    (1 << 0, ecodes.KEY_LEFTCTRL),
    (1 << 1, ecodes.KEY_LEFTSHIFT),
    (1 << 2, ecodes.KEY_LEFTALT),
    (1 << 3, ecodes.KEY_LEFTMETA),
    (1 << 4, ecodes.KEY_RIGHTCTRL),
    (1 << 5, ecodes.KEY_RIGHTSHIFT),
    (1 << 6, ecodes.KEY_RIGHTALT),
    (1 << 7, ecodes.KEY_RIGHTMETA),
]

def toggle_mozc():
    # Avoid ibus CLI side effects on the current XKB layout.
    try:
        import gi
        gi.require_version('IBus', '1.0')
        from gi.repository import IBus, GLib
    except (ImportError, ValueError):
        return False
    try:
        IBus.init()
        bus = IBus.Bus()
        engine = bus.get_global_engine() if bus.is_connected() else None
        if engine is None:
            return False
        target = "mozc-on" if engine.get_name() in ("mozc-off", "xkb:jp::jpn") else "mozc-off"
        return bus.set_global_engine(target)
    except GLib.Error:
        return False


def session_toggle():
    # The system bridge runs before login. Only a graphical user session
    # can access Mozc. Never send typed data to the user service.
    runtime = f"/run/user/{os.getuid()}"
    if not os.path.exists(runtime + "/bus"):
        return False
    try:
        result = subprocess.run(
            ["/usr/bin/systemctl", "--user", "start", "esp32-mozc-toggle.service"],
            env={"XDG_RUNTIME_DIR": runtime, "DBUS_SESSION_BUS_ADDRESS": "unix:path=" + runtime + "/bus"},
            timeout=4, check=False)
        return result.returncode == 0
    except (OSError, subprocess.TimeoutExpired):
        return False


def find_serial_port():
    ports = glob.glob('/dev/ttyUSB*') + glob.glob('/dev/ttyACM*')
    if ports:
        return ports[0]
    return None

def read_reports(ser):
    # UART0 also carries ESP-IDF logs. Consume binary payloads as whole frames.
    line = bytearray()
    while True:
        byte = ser.read(1)
        if not byte:
            continue
        if byte == b'\xaa':
            line.clear()
            header = ser.read(2)
            if len(header) == 2:
                kind, length = header
                payload = ser.read(length)
                if len(payload) == length:
                    yield kind, payload
        elif byte == b'\n':
            if b'HID Device Disconnected' in line or b'Starting Bluetooth Scan' in line:
                print("Bluetooth disconnect or ESP32 restart. Releasing inputs.")
                yield 2, bytes(7)
                yield 1, bytes(3)
            elif b'HID Device Connected:' in line:
                print("Bluetooth HID connected.")
            line.clear()
        elif len(line) < 512:
            line.extend(byte)


def main():
    port = sys.argv[1] if len(sys.argv) > 1 else find_serial_port()
    if not port:
        print("Error: No ESP32 serial port detected (/dev/ttyUSB* or /dev/ttyACM*).")
        print("Please specify port as argument: python3 uinput_bridge.py /dev/ttyUSB0")
        sys.exit(1)

    if os.getenv("ESP32_PORT") == port and not os.path.exists(port):
        print(f"Waiting for ESP32 at {port}...")
        while not os.path.exists(port):
            time.sleep(3)

    print(f"Connecting to ESP32 on {port} (115200 baud)...")
    try:
        # Keep the ESP32 running when opening the CH340 port.
        ser = serial.Serial(port=None, baudrate=115200, timeout=1.0, exclusive=True)
        ser.dtr = ser.rts = False
        ser.port = port
        ser.open()
        # Do not pulse the reset line when a service restart closes the port.
        attrs = termios.tcgetattr(ser.fileno())
        attrs[2] &= ~termios.HUPCL
        termios.tcsetattr(ser.fileno(), termios.TCSANOW, attrs)
    except serial.SerialException as e:
        print(f"Serial error: {e}")
        print("Make sure your user is in 'dialout' group: sudo usermod -a -G dialout $USER")
        sys.exit(1)

    # Set up Virtual Mouse and Keyboard via Linux uinput
    mouse_caps = {
        ecodes.EV_REL: [ecodes.REL_X, ecodes.REL_Y, ecodes.REL_WHEEL, ecodes.REL_HWHEEL],
        ecodes.EV_KEY: [ecodes.BTN_LEFT, ecodes.BTN_RIGHT, ecodes.BTN_MIDDLE, ecodes.BTN_SIDE, ecodes.BTN_EXTRA]
    }
    kb_caps = {
        ecodes.EV_KEY: list(set(list(HID_TO_EVDEV.values()) + [k for _, k in MODIFIER_KEYS]))
    }

    try:
        v_mouse = UInput(mouse_caps, name="ESP32-Virtual-Mouse")
        v_kb = UInput(kb_caps, name="ESP32-Virtual-Keyboard")
    except PermissionError:
        print("Permission error accessing /dev/uinput.")
        print("Run with: sudo python3 uinput_bridge.py")
        print("Or add user to 'input' group and check udev rules.")
        sys.exit(1)

    print("Virtual Mouse & Keyboard initialized successfully.")
    print("Listening for Bluetooth HID events from ESP32...")

    last_mouse_buttons = 0
    mode = os.getenv("ESP32_JIS_MOZC")
    toggle = {"1": toggle_mozc, "session": session_toggle}.get(mode)
    consumed = set()
    active_keys = set()
    last_modifiers = 0

    for pkt_type, payload in read_reports(ser):
        length = len(payload)
        # PKT_TYPE 0x01: Mouse Report
        if pkt_type == 0x01 and length >= 3:
            buttons = payload[0]
            dx, dy = struct.unpack('bb', payload[1:3])
            wheel = struct.unpack('b', payload[3:4])[0] if length >= 4 else 0

            # Relative movement
            if dx != 0:
                v_mouse.write(ecodes.EV_REL, ecodes.REL_X, dx)
            if dy != 0:
                v_mouse.write(ecodes.EV_REL, ecodes.REL_Y, dy)
            if wheel != 0:
                v_mouse.write(ecodes.EV_REL, ecodes.REL_WHEEL, wheel)

            # Button states
            btn_map = [
                (0x01, ecodes.BTN_LEFT),
                (0x02, ecodes.BTN_RIGHT),
                (0x04, ecodes.BTN_MIDDLE),
                (0x08, ecodes.BTN_SIDE),
                (0x10, ecodes.BTN_EXTRA)
            ]
            for mask, btn_code in btn_map:
                cur = bool(buttons & mask)
                prev = bool(last_mouse_buttons & mask)
                if cur != prev:
                    v_mouse.write(ecodes.EV_KEY, btn_code, 1 if cur else 0)

            last_mouse_buttons = buttons
            v_mouse.syn()

        # PKT_TYPE 0x02: Keyboard Report
        elif pkt_type == 0x02 and (length == 7 or length >= 8):
            modifiers = payload[0]
            # Some BLE keyboards omit the reserved byte before the six key slots.
            start = 1 if length == 7 else 2
            keys = set(payload[start:start + 6]) - {0x00}

            # Consume a successful toggle until release, including repeated reports.
            consumed.intersection_update(keys)
            if toggle and not modifiers:
                for key in (keys - active_keys - consumed) & {0x35, 0x94}:
                    if toggle():
                        consumed.add(key)
            keys -= consumed

            # Update modifiers
            for mask, key_code in MODIFIER_KEYS:
                cur = bool(modifiers & mask)
                prev = bool(last_modifiers & mask)
                if cur != prev:
                    v_kb.write(ecodes.EV_KEY, key_code, 1 if cur else 0)
            last_modifiers = modifiers

            # Keys released
            for k in active_keys - keys:
                if k in HID_TO_EVDEV:
                    v_kb.write(ecodes.EV_KEY, HID_TO_EVDEV[k], 0)

            # Keys pressed
            for k in keys - active_keys:
                if k in HID_TO_EVDEV:
                    v_kb.write(ecodes.EV_KEY, HID_TO_EVDEV[k], 1)

            active_keys = keys
            v_kb.syn()

if __name__ == '__main__':
    if sys.argv[1:] == ['--toggle-mozc']:
        sys.exit(0 if toggle_mozc() else 1)
    try:
        main()
    except serial.SerialException as exc:
        print(f"Serial connection lost: {exc}", file=sys.stderr)
        sys.exit(1)
