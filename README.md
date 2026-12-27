# ESP32 Bluetooth HID Receiver for Ubuntu

ESP32-WROOM-32 で Bluetooth キーボードとマウスの HID レポートを受信し、USB シリアル経由で Ubuntu の仮想入力デバイスに渡します。Logicool K855（JIS 配列）での入力と、半角／全角キーによる Mozc の切り替えに対応しています。

```text
K855 / Bluetooth HID → ESP32 → CH340 USB シリアル → Python / evdev → /dev/uinput
                       BLE・Classic   115200 bps          systemd
```

> [!WARNING]
> 現在のファームウェアは、周囲で検出した未登録の HID 機器にも自動接続を試みます。メーカーや接続先を限定していません。ログイン前から仮想入力が有効になるため、第三者の機器が近くにある環境では常駐させないでください。

## 動作確認

- ESP32-WROOM-32、CH340（USB ID `1a86:7523`）、Ubuntu Wayland、IBus + Mozc
- PlatformIO の `espressif32 @ 6.9.0`、ESP-IDF 5.3.1、`esp32dev`
- K855 の BLE 接続、7 バイトの入力、電源入れ直し後の再接続、英字・ひらがな切り替えを実機で確認
- システムサービスの起動順と自動再起動を確認。再起動直後のログイン画面、X11、Classic HID 機器、実マウスでの操作は未確認
- キー変換表は一部の JIS 固有キーや特殊キーに未対応。マウスは先頭からボタン、符号付き 8 ビットの X・Y、任意のホイールという形式を想定

## 1. ファームウェア

PlatformIO Core を用意し、ESP32 を USB で接続します。以降はリポジトリのルートから実行してください。

```bash
pio device list
cd firmware
pio run
pio run -t upload --upload-port /dev/ttyUSB0
cd ..
```

ポート名は環境に合わせて変更します。再書き込み時は先に `sudo systemctl stop esp32-hid` を実行し、書き込み後に `sudo systemctl start esp32-hid` で復帰します。モニターとブリッジは同時にポートを使用できません。

## 2. Ubuntu の準備

```bash
sudo apt install python3-serial python3-evdev python3-gi gir1.2-ibus-1.0 ibus-mozc
sudo modprobe uinput
echo uinput | sudo tee /etc/modules-load.d/esp32-hid.conf
echo 'KERNEL=="uinput", MODE="0660", GROUP="input", OPTIONS+="static_node=uinput"' | sudo tee /etc/udev/rules.d/99-esp32-uinput.rules
sudo udevadm control --reload-rules
sudo udevadm trigger --sysname-match=uinput
ls -l /dev/uinput /dev/serial/by-id/
```

既に uinput の自動ロードと権限設定がある場合は重複設定を省けます。Ubuntu の入力ソースに「日本語（Mozc）」を追加します。

## 3. 自動起動

`esp32-hid.service` の `ESP32_PORT` を上で確認したパスに合わせます。以下はログインする一般ユーザーの端末から実行します。サービスの実行ユーザーはインストール時に置換します。

```bash
sudo install -Dm644 pc_receiver/uinput_bridge.py /usr/local/lib/esp32-hid/uinput_bridge.py
install -Dm644 esp32-mozc-toggle.service ~/.config/systemd/user/esp32-mozc-toggle.service
systemctl --user daemon-reload
sed "s/^User=@USER@$/User=$(id -un)/" esp32-hid.service | sudo tee /etc/systemd/system/esp32-hid.service >/dev/null
sudo systemctl daemon-reload
sudo systemctl enable --now esp32-hid.service
systemctl status esp32-hid.service
```

旧ユーザー版の `esp32-hid.service` がある場合は、システム版の有効化前に `systemctl --user disable --now esp32-hid.service` で停止します。システム版はディスプレイマネージャーより前に起動し、USB 未接続時は接続を待ちます。Bluetooth の接続完了までに時間がかかる場合があります。

ログイン後の半角／全角キーだけがユーザーサービスを呼び出します。Mozc の `mozc-on` と `mozc-off` を使用します。切り替えを使わない場合は `ESP32_JIS_MOZC=0` に変更します。

## 4. ペアリングと復旧

1. K855 の使いたい Easy-Switch キーを LED が高速点滅するまで約3秒長押しします。
2. ESP32 が BLE と Classic を交互にスキャンします。`journalctl -fu esp32-hid.service` で `Bluetooth HID connected.` を確認します。
3. 次回は同じ番号を短く押して接続を待ちます。再接続しない場合はキーボードの電源を入れ直します。

ブリッジ終了時は systemd が3秒後に再起動します。Bluetooth 切断ログを受け取ると、押下中のキーとボタンを解除します。常駐をやめるには `sudo systemctl disable --now esp32-hid.service` を実行します。

## 通信形式とテスト

UART は 115200 bps、8N1 です。`0xAA | 種別 | 長さ | HID データ` の先頭3項目は各1バイトです。種別はマウスが `0x01`、キーボードが `0x02`。キーボードの7バイト形式は修飾キーと6キー、8バイト形式は修飾キーの後に予約バイトを含みます。

```bash
python3 -m unittest discover -s pc_receiver -v
```

テストは模擬シリアルと仮想入力のモックを使うため、ESP32 や管理者権限は不要です。
