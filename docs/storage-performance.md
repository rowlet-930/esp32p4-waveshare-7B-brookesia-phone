# TF 与机内 NOR 提速

本次移植包含 TF 多扇区 DMA、HTTP 对齐批量读写、TCP 窗口、Hosted 接收缓冲区，以及 NOR 连续簇写入和批量擦除。目标板为 Waveshare ESP32-P4-WIFI6-Touch-LCD-7B，覆盖层基于 **ESP-IDF 5.5.6**，升级 SDK 或相关组件时需重新审查；CMake 匹配不到预期源码片段会报错。

## 改动

- TF：4-bit / 40 MHz，16 KiB DMA 中转，128 B 对齐；CMD/D0～D3 驱动强度设为 1，并调整 VO4 与 GPIO45 上电顺序。仅修改 TF 所用 slot 0，保留 Hosted 所用 slot 1。
- HTTP：TF 上传使用 32 KiB 对齐批次，下载使用 16 KiB POSIX `read()`，避免 stdio 小缓冲区拆分多扇区请求；保留短尾、Range 和写入完成后的同步。
- TCP：发送缓冲区 34560 B、接收窗口 23040 B、接收邮箱 18。已有 `sdkconfig` 的用户须同步更新对应 `CONFIG_LWIP_TCP_*` 设置，或在备份个人配置后重新生成配置。
- Hosted：流式 SDIO 接收缓冲区优先分配在 PSRAM，降低片内 DMA 内存压力，并补齐异常尾包释放路径。使用项目 CMake 覆盖，不直接修改受管理组件。
- NOR：FatFs 沿 FAT 链确认连续簇后合并写入，碎片处停止；WL 先执行映射更新，再按最终映射擦除请求范围内的物理连续段，让底层使用对齐的 64 KiB 块擦除。每批最多 512 KiB，不扩大到其他文件所在扇区。
- WL 搬移：临时使用 4 KiB PSRAM 一次复制整个扇区，分配失败时退回原有 32 B 缓冲区。盘上配置和文件系统布局保持兼容，无需格式化。

机内 HTTP 上传达到 64 KiB 时默认启用 NOR 优化，PSRAM 缓冲区按文件大小分配，上限 512 KiB；其他普通写入继续使用原路径。运行时开关只在持有存储锁的上传或诊断作用域内开启。`X-NOR-Bulk: 0/1` 可覆盖单次上传策略。

## 参考实测

以下是移植前同型号实机的参考结果，1 MiB 文件，单位 KiB/s；不是本次 OSS 固件重新刷板后的测速，也不代表裸芯片峰值。

| 项目 | 原路径 | 优化后 |
| --- | ---: | ---: |
| TF Wi-Fi 上传 | 323 | 1795 |
| TF Wi-Fi 下载 | 568 | 3120 |
| NOR 本地写入 | 77.74 | 137.28 |
| NOR Wi-Fi 上传 | 76.44 | 128.85 |

NOR 上传 1 MiB 从约 13.4 s 缩短至 8.0 s。编程耗时仍约 3.9 s/MiB，大文件存储更适合 TF。速率会受卡型号、文件碎片、WL 映射位置、网络和运行任务影响。

## 复测

先停止录音、播放、拍摄和烧写任务，将 `BOARD_IP` 替换为设备地址。工具只创建自己的临时文件，读回校验后清理，不格式化存储。

```sh
idf.py build
# 网页默认上传策略；上传后下载校验 SHA-256
python tools/storage_benchmark.py http://BOARD_IP --suite files --default-upload
# 本地 NOR 对照，不带 --bulk 为原路径
python tools/storage_benchmark.py http://BOARD_IP --suite local --volumes internal --chunks 524288 --rounds 3
python tools/storage_benchmark.py http://BOARD_IP --suite local --volumes internal --chunks 524288 --rounds 3 --bulk
python tools/storage_http_check.py http://BOARD_IP --diagnostics --default-upload
```

诊断 API 为 `POST /api/storage/benchmark`，要求 `X-Storage-Request: 1`，限制单次 64 KiB～8 MiB、块大小 512 B～512 KiB，保留至少 128 KiB 空间。文件测速默认强制关闭批量路径以便 A/B 对比，`--default-upload` 使用网页默认策略，`--bulk` 强制开启批量路径。

主机测试需要 Linux/WSL、GCC/G++，先构建生成实际 FatFs/WL 覆盖源码，再运行：

```sh
bash tools/nor_bulk_host/run.sh /path/to/esp-idf
# 非默认构建目录可作为第二个参数
bash tools/nor_bulk_host/run.sh /path/to/esp-idf /path/to/project/build/oss-verify
```

测试使用 AddressSanitizer 和 UndefinedBehaviorSanitizer，覆盖连续/碎片文件、非对齐追加、短尾、磁盘写满、其他盘符、映射绕回与重新挂载；600 个模拟断电场景检查请求范围外的数据。它不保证正在写入的 FAT 文件在断电后完整，尚未做实物随机断电测试。

2026-12-08 的 OSS 移植使用公开默认配置、ESP-IDF 5.5.6 独立目录完整构建通过。主机测试全部通过，其中 600 个断电场景有 308 个实际打断/撕裂操作，重新挂载后请求范围外的数据保持一致。本次未刷写 OSS 固件到实机。

`main/storage/nor_bulk_copy.inc` 保留 Apache-2.0 标识，其回退路径基于 ESP-IDF 的 `WL_Flash::updateWL()`；生成的 SDK 覆盖源码保留上游版权声明，不将其改为 MIT。

本次开源移植不包含私有配置、Wi-Fi 凭据、SSH 密钥、设备标识清单、个人目录项、原始测速 JSON、串口日志或 Flash/用户文件备份。参考速度仅以汇总数值记录。
