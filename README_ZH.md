# ESP32-P4 Brookesia Phone

[English](README.md)

基于 **微雪 ESP32-P4-WIFI6-Touch-LCD-7B**（1024×600 MIPI DSI 屏 + GT911 触摸 + 板载 ESP32-C6 SDIO Wi-Fi 6 + OV5647 MIPI CSI 摄像头）二次开发的手机风格多媒体终端固件。

基于 **ESP-IDF 5.5.6** 与 **LVGL 9.5.0** 构建。

## 主要功能

- **ESP-Brookesia 手机桌面（1024×600 深色主题）**
  - 内置中文字库（Noto Sans SC 精简字集 + 回退字体）
  - 通过无侵入 CMake 构建补丁将 MIPI DSI 的 LVGL partial draw buffer 移至 PSRAM，为 ESP-Hosted SDIO 与 I2S 保留充裕的片内 DMA 内存
  - 修复版 SquareLine Smart Gadget 示例（接入 SNTP 实时北京时间三针表盘 + 常驻底部导航栏）
- **Wi-Fi 设置与自动校时**
  - 支持扫描附近 2.4 GHz 网络、手动输入 SSID、NVS 持久化保存、断线自动重连与备用网络回退
  - 联网后自动通过 SNTP 校时，状态栏实时显示时间与 Wi-Fi 信号强度
- **局域网 Web OTA（`http://BOARD_IP/`）**
  - 双 OTA 分区 + Bootloader 回滚保护：仅在新固件完成界面启动、Wi-Fi 重连并拉起服务后自动确认有效
  - 支持通过 `idf.py menuconfig -> Phone OTA` 开启一次性 12 位屏幕更新码
  - 统一关键操作租约（`op_guard`）：录音、音乐播放、摄像头录像/拍照期间自动拦截 OTA，重启前优雅卸载 TF 卡与机内 FAT 卷
- **OV5647 MIPI CSI 摄像头（`http://BOARD_IP:81/`）**
  - 支持本机 640×480 实时预览与局域网 HTTP MJPEG 推流（`/stream`）、单帧抓图（`/snapshot.jpg`）、ISP 图像参数调节（`/api/status`、`/api/settings`）
  - 支持拍照到 TF 卡（1920×1080 JPEG）和录制无声 AVI 视频（640×480 MJPEG）
- **双存储文件管理器（`http://BOARD_IP/storage`）**
  - 支持 15.875 MiB 机内 Flash FAT 分区（`/files`）与外接 TF 卡（`/sdcard`）
  - 触屏与网页端均支持浏览、上传、下载、重命名、删除、弹出与格式化
- **音频应用**
  - **音乐播放器**：支持 MP3 / WAV 解码播放、进度拖动与音量调节
  - **录音机**：I2S 麦克风录音保存为 WAV，内置 DSP 降噪与实时频谱显示

## 硬件要求

- 微雪 **ESP32-P4-WIFI6-Touch-LCD-7B** 开发板
- 可选：OV5647 MIPI CSI 摄像头、TF（microSD）卡、扬声器
- USB 数据线（供电、烧录与串口日志）

## 构建与烧录

```bash
git clone https://github.com/rowlet-930/esp32p4-waveshare-7B-brookesia-phone.git
cd esp32p4-waveshare-7B-brookesia-phone
idf.py set-target esp32p4
idf.py build
idf.py -p PORT flash monitor
```

将 `PORT` 替换为开发板实际串口号。

## 局域网 Web 接口

开发板连上 Wi-Fi 后（将 `BOARD_IP` 替换为触屏「设置」中显示的 IP）：

| 地址 | 用途 |
| :--- | :--- |
| `http://BOARD_IP/` | 局域网 Web OTA 固件上传页面 |
| `http://BOARD_IP/storage` | 网页版文件管理（机内 FAT 与 TF 卡） |
| `http://BOARD_IP:81/` | 摄像头控制页（实时预览、拍照、录 AVI、ISP 参数调节） |
| `http://BOARD_IP:81/stream` | HTTP MJPEG 连续视频流（浏览器 / OpenCV 可直接打开） |
| `http://BOARD_IP:81/snapshot.jpg` | 获取最新单帧 JPEG 抓图 |
| `http://BOARD_IP:81/api/status` | 摄像头与录像状态 JSON |

首次通过 UART 完成完整烧录（写入支持回滚的 Bootloader 与自定义分区表）后，后续应用更新可直接通过局域网浏览器访问 `http://BOARD_IP/` 上传 `build/esp_brookesia_demo.bin`，或使用命令行推送：

```powershell
curl.exe --fail-with-body -H "Content-Type: application/octet-stream" --data-binary "@build/esp_brookesia_demo.bin" http://BOARD_IP/update
```

## 开源协议

- 本项目 `main/` 下的二次开发代码采用 **MIT 协议**（详见 [LICENSE](LICENSE)）。
- `components/brookesia_core` 与 `components/brookesia_app_squareline_demo` 保留原 **Apache-2.0 协议**（详见 `components/brookesia_core/license.txt`）。
- `main/assets/phone_settings_font.c` 衍生自 Noto Sans SC，遵循 **SIL OFL 1.1 协议**（详见 `main/assets/NotoSansSC-OFL.txt`）。


TF 多扇区 DMA、HTTP 传输与 NOR 批量擦除的实现和复测方法见[存储提速说明](docs/storage-performance.md)。优化覆盖层以 ESP-IDF 5.5.6 为验证基线。
