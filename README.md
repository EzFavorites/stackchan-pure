# stackchan-pure

纯 C / ESP-IDF 重写的 Stack-chan（M5Stack CoreS3）桌面机器人固件。LAN-only、无云端依赖，支持表情与头部动作、本地感知、语音对话（唤醒词 + sidecar agent）、摄像头人脸追踪、BLE 桌面协议/配网、ESP-NOW 配对镜像与签名 OTA。

## 致谢与项目来由

本项目的**灵感来自 [andymai/stackchan-kai](https://github.com/andymai/stackchan-kai)**，感谢原作者及贡献者开源了完整的设计、硬件驱动经验、表情模型、HTTP/MCP 契约与主机端 golden 测试。`stackchan-kai` 的 Rust 固件在桌面玩具功能、表情渲染、控制面与可靠性设计上都很有参考价值；本仓库的表情渲染算法、Web 控制台、HTTP/JSON 契约与测试基线即迁移自该项目并在本仓库独立维护。

但 Rust 版本在 **CoreS3 上的音频链路（I²S / DMA / 编解码器时序）一直无法稳定解决**——出现过破音、无声、时好时坏等问题，最终未能跑通可用的音频输出与唤醒。因此本项目使用 **C（ESP-IDF v5.5.4）** 全面重构：

- 音频输出/麦克风复用 [xiaozhi-esp32](https://github.com/78/xiaozhi-esp32/) 验证过的路径（`esp_codec_dev`，AW88298 std TX 32-bit + ES7210 TDM RX）；
- 唤醒词使用官方 ESP-SR WakeNet（`wn9_hiesp` / `wn9_xiaotexiaote_tts2`）；
- 显示屏初始化参考 [M5Stack StackChan firmware](https://github.com/m5stack/StackChan/tree/main/firmware) 的 CoreS3 HAL（ILI9342C / GC0308）；
- 控制面、Web 仪表盘、表情算法、追踪算法等行为语义对齐 `stackchan-kai`，Web 前端零改动。

## 功能概览

- **音频 / 语音**：24 kHz 32-bit TX + AW88298、ES7210 4ch TDM 麦克风（xiaozhi 路径）、`audio_rms` 实时 RMS、TX lip-sync 嘴型、运行期 chirp / 整点 chime、优先级抢占队列（块边界淡出）、UDP 调试 tee、listen 捕获 + sidecar HTTP agent（`POST /listen` 上传 PCM → 文本/情绪/`audio_url` 播放）、ESP-SR WakeNet 唤醒词（静默门控、命中汇聚 `listen`）。
- **表情与动作**：纯 C 表情渲染器（`app_face`，与 `stackchan-kai` 主机 golden 逐帧对齐）、13 情绪 / 8 装饰器 / 4 palette / 4 geometry / 5 mood、眨眼 / 呼吸 / 漂移 / 微表情 / 私语、气泡 / toast / 电池图标 / passkey 叠加、休眠/唤醒、舵机 50 Hz 规划器（平滑、限位、偏置、堵转/掉压保护、自动松力矩）、命名动作与 dance 关键帧、LED 环呼吸。
- **控制面**：完整 HTTP 路由（`/`、`/state`、`/state/stream` SSE、`/state/ws`、`/health`、`/settings`、`/sensors`、`/sensor-history`、`/tasks`、`/events`、`/crash`、`/head/offsets`、`/mood`、`/palette`、`/face-geometry`、`/motion`、`/dance`、`/toast`、`/listen`、`/pair`、`/camera/*`、`/mcp`、`/firmware/update` 等）、`POST /mcp`（37 工具）、写路由 Bearer 鉴权与常时比较、SD `/sd/STACKCHAN.RON` 原子读写。
- **感知**：BMI270 IMU、Si12T 三区体感、LTR-553 光照、AXP2101 电量、FT6336U 触摸、AXP2101 按键、RMT NEC 红外、GC0308 摄像头（DVP + `/camera/mode|capture|snapshot`）、纯 C 运动追踪 + Viola-Jones 人脸级联与 overlay。
- **连接**：WiFi Station + `net_watch`、mDNS + `_stackchan._tcp`（含 follower 镜像）、SNTP + BM8563 RTC、ESP-NOW 配对/命令/姿态镜像、BLE NimBLE GATT 服务（DIS/电池/音频/头像/视图/配网/BluFi/NUS 桌面协议）。
- **可靠性**：RTC 崩溃锁存 + `/sd/CRASH.LOG`、连续崩溃 Recovery 模式、任务健康通道 + TWDT + RTC 硬件看门狗、救援 HTTP 8081、主 HTTP 自检守护、舵机安全闭环、ed25519 签名 OTA + trial/rollback、`/factory-reset`。
- **Web 控制台**：`web/` 为纯静态单页（SolidJS + Vite 单文件打包），在本仓库独立维护并由固件内嵌提供，默认跟随 `stackchan-kai` 的页面与契约。

## 硬件

M5Stack CoreS3 Stack-chan kit（ESP32-S3，16 MB flash，8 MB PSRAM）：
- 显示：ILI9342C 320×240（SPI，BGR，inverted）
- 音频：AW88298 功放 + ES7210 四路麦（I²S，xiaozhi 同款）
- 舵机：SCSCL 总线舵机（PY32 电源控制）
- 摄像头：GC0308（DVP）
- 传感器/输入：BMI270、Si12T、LTR-553、AXP2101、FT6336U、红外 NEC
- 存储：SD 卡（`/sd/STACKCHAN.RON` 配置，`/sd/RUNTIME.RON` 运行态）

分区表见 [`partitions.csv`](./partitions.csv)（nvs / otadata / ota_0 / ota_1 / assets / model / coredump），WakeNet 模型放在 `model` 分区（`build/srmodels/srmodels.bin`）。

## 仓库结构

```
CMakeLists.txt / build.sh / Dockerfile / partitions.csv / sdkconfig.defaults
main/                    启动编排 app_main.c
components/              app_* 业务组件 + bsp_cores3 板级支持层
assets/tts/              烘焙语音 PCM（en/zh：greeting / acknowledge_name / battery_low）
web/                     Web 仪表盘（SolidJS + Vite，独立维护）
tests/                   主机端测试（表情 golden、追踪、桌面协议、BluFi、ESP-NOW 等）
tools/                   资源生成、设备脚本（device.sh 等）
docs/                    架构 / HTTP 契约 / 可靠性 / 迁移差距与验收清单
```

## 构建

依赖 Docker 与 `espressif/idf:v5.5.4` 镜像（Kiri / OrbStack / Docker Desktop 均可，脚本会自动探测 Docker CLI）：

```bash
./build.sh build        # 编译固件，产出 build/stackchan-pure.bin 等
./build.sh menuconfig   # 可选：修改配置
```

`build.sh` 会先用 `web/dist/index.html` 生成 `components/app_web/web_asset.c`，用 `assets/tts/` 生成 `components/app_audio/assets/assets.c`，再调用 `idf.py`。

Web 仪表盘（已提交构建产物，无需 Node 即可编固件；改前端时）：

```bash
cd web
npm ci
npm run build           # dist/index.html + dist/index.html.gz（把更新后的 dist/index.html 一并提交）
```

## 烧录与测试

- 烧录/抓日志：**唯一入口**见 [`docs/DEVICE-OPS.md`](./docs/DEVICE-OPS.md) 与
  [`tools/device.sh`](./tools/device.sh)（macOS USB-Serial-JTAG，
  `./tools/device.sh preflight` → `flash` → `log`）。**禁止**临时 docker/pyserial/
  `cat` 直接开串口——pyserial 默认 `dtr=True/rts=True` 会 USB 复位 ESP32-S3
  USB-Serial-JTAG（2026-12-25 失联事故根因）。
  - Kiri Docker VM 的 USB 透传对 `esptool` 不可靠；烧录只走 `./tools/device.sh flash`
    （`espflash` 分区分块写，每分区一次独立连接；不合成 15 MB `merged.bin`，
    单次大连接在 USB-Serial-JTAG 上稳定超时），不要再容器内 `esptool.py`。
- 主机端测试（无需设备）：

```bash
./tests/run_host_tests.sh    # 表情 golden + 全部纯算法/协议主机测试
./tests/run_face_tests.sh    # 表情渲染 golden（与 stackchan-kai 对齐）
```

- 设备端验收状态、与 `stackchan-kai` 的已知差异与待验证清单见 [`docs/GAP-VS-RUST.md`](./docs/GAP-VS-RUST.md)。

## 文档

- [`docs/ARCHITECTURE.md`](./docs/ARCHITECTURE.md) — 分层、硬约束、硬件初始化顺序与模块边界
- [`docs/GAP-VS-RUST.md`](./docs/GAP-VS-RUST.md) — 与 `stackchan-kai` 的功能对照、实现状态与待设备验证队列
- [`docs/RELIABILITY.md`](./docs/RELIABILITY.md) — 设备不失联设计（看门狗 / 恢复模式 / 救援口）
- [`docs/P0-FLASH-AND-TEST.md`](./docs/P0-FLASH-AND-TEST.md) — 烧录与测试操作卡
- [`docs/http.md`](./docs/http.md) — HTTP 控制面契约
- [`web/README.md`](./web/README.md) — Web 仪表盘开发

## 许可与第三方

本项目以 **MIT OR Apache-2.0** 双许可发布（见 [`LICENSE`](./LICENSE)、[`LICENSE-MIT`](./LICENSE-MIT)、[`LICENSE-APACHE`](./LICENSE-APACHE)）。代码与设计迁移自 [andymai/stackchan-kai](https://github.com/andymai/stackchan-kai)（同许可），并参考/复用以下开源项目：

- [ESP-IDF](https://github.com/espressif/esp-idf)（Apache-2.0）及 Espressif 组件（`esp_codec_dev`、`esp-sr`、`esp_video`、`esp_lcd_ili9341`、`esp_audio_effects`、`esp-dsp`、`cjson` 等）
- [xiaozhi-esp32](https://github.com/78/xiaozhi-esp32/)（MIT）— CoreS3 音频/麦克风/唤醒路径参考
- [M5Stack StackChan firmware](https://github.com/m5stack/StackChan/tree/main/firmware) — CoreS3 显示/硬件 HAL 参考
- [NimBLE](https://github.com/apache/mynewt-nimble)（Apache-2.0）、[TweetNaCl](https://tweetnacl.cr.yp.to/)（公有领域）等

再次感谢 [andymai/stackchan-kai](https://github.com/andymai/stackchan-kai)：没有它的全部探索与积累，就没有这个 C 重构版本。
