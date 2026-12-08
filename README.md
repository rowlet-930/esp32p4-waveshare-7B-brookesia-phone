# ESP32-P4 Brookesia Phone

[中文说明](README_ZH.md)

A feature-rich ESP-Brookesia phone-style multimedia & utility firmware built for the **Waveshare ESP32-P4-WIFI6-Touch-LCD-7B** (1024×600 MIPI DSI + GT911 touch + ESP32-C6 Wi-Fi 6 over SDIO + OV5647 MIPI CSI camera).

Built on **ESP-IDF 5.5.6** and **LVGL 9.5.0**.

## Features

- **ESP-Brookesia Phone UI (1024×600 Dark)**:
  - Custom Chinese font support (`Noto Sans SC` subset + fallback)
  - Non-intrusive CMake build patch placing the MIPI DSI partial LVGL draw buffer in PSRAM to preserve internal DMA RAM for SDIO/Wi-Fi and I2S
  - Fixed SquareLine Smart Gadget demo with real-time SNTP clock hands and persistent navigation bar
- **Wi-Fi Settings & SNTP**:
  - 2.4 GHz AP scan, manual SSID entry, NVS credential persistence, automatic reconnect with fallback profile, and SNTP clock sync (UTC+8 by default)
- **LAN Web OTA (`http://BOARD_IP/`)**:
  - Dual OTA slots with bootloader rollback confirmation (`esp_ota_mark_app_valid_cancel_rollback`) after UI + Wi-Fi + HTTP startup
  - Optional one-time verification code (`menuconfig -> Phone OTA`)
  - Unified critical operation lease guard (`op_guard`) preventing OTA during active recording, playback, or camera saving, plus graceful FAT/SD unmount before restart
- **OV5647 MIPI CSI Camera (`http://BOARD_IP:81/`)**:
  - On-screen 640×480 live preview + LAN HTTP MJPEG stream (`/stream`), JPEG snapshot (`/snapshot.jpg`), and ISP image controls (`/api/status`, `/api/settings`)
  - TF card 1920×1080 JPEG photo capture and 640×480 MJPEG AVI video recording
- **Dual-Storage File Manager (`http://BOARD_IP/storage`)**:
  - 15.875 MiB internal flash FAT volume (`/files`) + TF card (`/sdcard`)
  - On-screen and Web UI for browsing, uploading, downloading, renaming, deleting, ejecting, and formatting
- **Audio Suite**:
  - **Music Player**: MP3 / WAV playback with timeline seeking and volume control
  - **Voice Recorder**: I2S microphone capture to WAV with real-time DSP noise reduction and spectrum visualization

## Hardware Requirements

- Waveshare **ESP32-P4-WIFI6-Touch-LCD-7B**
- Optional: OV5647 MIPI CSI camera module, TF (microSD) card, speaker
- USB cable for power, flashing, and serial monitoring

## Build & Flash

```bash
git clone https://github.com/rowlet-930/esp32p4-waveshare-7B-brookesia-phone.git
cd esp32p4-waveshare-7B-brookesia-phone
idf.py set-target esp32p4
idf.py build
idf.py -p PORT flash monitor
```

Replace `PORT` with your board's serial port.

## Web Endpoints

Once connected to Wi-Fi (replace `BOARD_IP` with the IP shown in **Settings**):

| Endpoint | Description |
| :--- | :--- |
| `http://BOARD_IP/` | LAN Web OTA firmware upload page |
| `http://BOARD_IP/storage` | Web file manager (internal FAT & TF card) |
| `http://BOARD_IP:81/` | Camera control panel (preview, photo, AVI record, ISP controls) |
| `http://BOARD_IP:81/stream` | HTTP MJPEG live stream (OpenCV / browser compatible) |
| `http://BOARD_IP:81/snapshot.jpg` | Single JPEG snapshot |
| `http://BOARD_IP:81/api/status` | Camera & recording status JSON |

After the initial UART flash (which writes the rollback-enabled bootloader and custom partition table), subsequent application updates can be pushed over Wi-Fi via browser at `http://BOARD_IP/` or via `curl`:

```bash
curl --fail-with-body -H "Content-Type: application/octet-stream" \
  --data-binary "@build/esp_brookesia_demo.bin" http://BOARD_IP/update
```

## License

- Custom application code in `main/` is licensed under the **MIT License** (see [LICENSE](LICENSE)).
- `components/brookesia_core` and `components/brookesia_app_squareline_demo` remain under the **Apache License 2.0** (see `components/brookesia_core/license.txt`).
- `main/assets/phone_settings_font.c` is derived from Noto Sans SC under the **SIL Open Font License 1.1** (see `main/assets/NotoSansSC-OFL.txt`).


Storage performance improvements (TF DMA, HTTP transfers and NOR erase batching) and reproduction steps: [storage performance notes](docs/storage-performance.md). Tested build target: ESP-IDF 5.5.6.
