import io
import os
import unittest
from unittest.mock import Mock, patch

import uinput_bridge as bridge


def frame(kind, payload):
    return bytes([0xAA, kind, len(payload), *payload])


class BridgeTests(unittest.TestCase):
    def test_mixed_uart_and_disconnect(self):
        payload = bytes([0, 0xAA, 10, 0])
        stream = io.BytesIO(
            b"BLE scan started\n" + frame(1, payload)
            + b"I (120) HID Device Disconnected\r\n"
            + frame(2, bytes(8))
        )
        reports = bridge.read_reports(stream)
        self.assertEqual(next(reports), (1, payload))
        self.assertEqual(next(reports), (2, bytes(7)))
        self.assertEqual(next(reports), (1, bytes(3)))
        self.assertEqual(next(reports), (2, bytes(8)))

    def test_keyboard_and_mozc(self):
        for size in (7, 8):
            with self.subTest(size=size):
                reports = [(2, bytes([0] * (size - 6) + [key, 0, 0, 0, 0, 0]))
                           for key in (4, 0, 0x35, 0x35, 0, 0x35, 0)]
                keyboard = Mock()
                with (
                    patch.dict(os.environ, ESP32_JIS_MOZC="session"),
                    patch("sys.argv", ["bridge", "/mock-port"]),
                    patch.object(bridge.serial, "Serial"),
                    patch.object(bridge.termios, "tcgetattr", return_value=[0] * 7),
                    patch.object(bridge.termios, "tcsetattr"),
                    patch.object(bridge, "UInput", side_effect=[Mock(), keyboard]),
                    patch.object(bridge, "session_toggle", return_value=True) as toggle,
                    patch.object(bridge, "read_reports", return_value=reports),
                ):
                    bridge.main()
                self.assertEqual(toggle.call_count, 2)
                self.assertEqual([c.args for c in keyboard.write.call_args_list],
                                 [(1, bridge.ecodes.KEY_A, 1), (1, bridge.ecodes.KEY_A, 0)])
