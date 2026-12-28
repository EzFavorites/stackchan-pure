# P0 烧录与验证操作卡

固件已编译完成：`build/stackchan-pure.bin`（1,572,880 B / 0x180010），无警告无错误。
体积增长来自复用的上游 `78/esp-wifi-connect` C++ 组件及其配置门户资源。

## 本版相对旧 bench 的关键变化（针对"太吵"反馈）

| 项 | 旧 bench | 本版 P0 |
|---|---|---|
| 播放方式 | **循环播放 9 段** | **单次触发，播完即停** |
| 默认音量 | 25% | **10%** |
| 触发手段 | 自动循环 | 串口命令 / HTTP `/speak`，人工控制 |
| 停止手段 | 无 | `stop` 命令，块边界淡出 |
| 音频路径 | Rust 自研 I2S/DMA | xiaozhi 同款 std TX 32-bit + TDM RX + esp_codec_dev |
| 硬件初始化 | 缺 AW9523 复位 | AXP2101 rail + AW9523 + AW88298 硬件复位（P0-b） |
| WiFi 配置 | 空 SSID，要改源码重编译 | 直接读设备 NVS `wifi` 命名空间与 SD `/sd/STACKCHAN.RON`，复用上游 `WifiManager` |

## 0. 调试通道硬规则（先读，避免再卡在抓日志上）

以前抓日志反复失败，根因是**临时拼命令 + 多个 reader 抢串口 + 端口名每次手敲 +
复位参数用错**。现在统一走 `tools/device.sh`，**唯一入口**见
`docs/DEVICE-OPS.md`，硬规则不再讨论：

1. **单一 reader**：`espflash` 附着串口时，绝不能再开 `cat`/python/screen 去读同一个口。
   第二次 open 会拉 DTR，把芯片拽进下载模式，日志立刻断。
2. **不要手动切 DTR/RTS**：让工具负责复位，不要自己 toggle 控制线。
3. **flash 分区分块写**：每个分区一次独立 `espflash write-bin -b usb-reset`，
   **不要**合成 `build/merged.bin` 一次写 15 MB——USB-Serial-JTAG 上单次大连接
   在 deflate 中途稳定超时（2026-12-28 实测 3 次自动重试 + 手动 + 不同 baud
   全挂），失败后设备可能停在 download 模式。分块写每块秒级成功，最后一块
   `--after hard-reset` 启动 app。
4. **monitor/log 不能用 `-b usb-reset`**：它能连上但收不到 app 串口输出；
   必须用 espflash 默认复位 + `--after hard-reset`。
5. **烧录只走 `./tools/device.sh flash`，禁止手工拼 espflash / 切 DTR-RTS**：
   USB-Serial-JTAG 偶发拒绝连接，且 `--after hard-reset` 偶发不生效会把芯片留在
   flasher stub（现象：设备离线、没有 app、读串口也无输出，看起来像“少了程序”）。
   脚本现已内置：连接失败自动重试 3 次 → 写完后轮询 `/health` 最多 25 s 确认 app
   真正上线，并核对 `/health.version` == 当前 git HEAD（不一致即报错退出）；
   失败时给出明确提示。出现异常只需重新执行 `./tools/device.sh flash`，
   不要手工 `espflash write-bin`、不要自己 toggle 控制线（只会让状态更乱）。
6. **严禁任何临时串口访问**：容器内 `esptool.py -p /dev/ttyACM0`、
   `cat /dev/cu.*`、`python -c "serial.Serial(...)"` 一律禁止。
   pyserial 默认 `dtr=True/rts=True` 会 USB 复位 ESP32-S3 USB-Serial-JTAG
   （2026-12-25 失联事故根因：`reset_reason=UsbReset`、ioreg 0 子设备、
   `kiri usb list` 空）。仓库内唯一允许的串口打开路径是
   `tools/serial_guard.py`（**不用 pyserial**：`O_NOCTTY|O_NONBLOCK` 打开
   `/dev/cu.*`、只设数据路径（8N1），**从不触碰 DTR/RTS**——2026-12-27 实测连
   pyserial 的"benign" `TIOCMBIC` 也会复位 USB-Serial-JTAG（uptime
   221663→13070、首行 `rst:0x15`），这是旧 `log live` 复位根因；`capture`
   扫到 ROM 复位标记退出码 6，`log live` 报错而非假 PASS）。

网站已打包进 app（`web_asset.c`，120428 字节 HTML），不需要单独烧录。
`device.sh` 自动探测端口、拒绝被占用的端口、把日志落到带时间戳的文件；
动手前先跑 `./tools/device.sh preflight`。

## 1. 上电并确认串口

上电后执行（脚本自动找 `/dev/cu.usbmodem*`，不用手敲设备名）：
```bash
cd /Users/unique/Desktop/github/stackchan-kai/firmware-c
./tools/device.sh ports
```

## 2. 烧录（一条命令）

```bash
./tools/device.sh flash
```

脚本逐分区分块写：每个分区一次独立 `espflash write-bin` 连接（`0x0` bootloader、`0x8000`
partition table、`0xd000` ota_data、`0x20000` app；有 `build/srmodels/srmodels.bin` 再写
`0xE00000`），每块独立 reset/连接，最后一块 hard-reset 进 app；**不合成**
`build/merged.bin`（单次 15 MB 大连接在 USB-Serial-JTAG 上稳定超时）。网站 HTML 已编进 app，不单独烧。
（烧录会擦掉当前 flash 里的旧 bench/audio_bench，正好停掉循环播放。）

## 3. 抓日志（一条命令，自动落盘）

```bash
./tools/device.sh log 20 boot     # 复位抓完整启动日志，20 秒
./tools/device.sh log 15 live     # 不复位，附着到正在跑的 app
```
日志写到 `logs/YYYYMMDD-HHMMSS-{boot|live}.log`，抓完自动打印 tail。

需要交互式敲命令（help/vol/play/stop）时用：
```bash
./tools/device.sh monitor
```
（这也是单一 reader，进去后不要另开窗口读串口。）

## 4. 手动控制播放（核心验证）

```
help                          # 看命令列表
vol 5                         # 先把音量调到 5%（更安静）
play greeting en              # 单次播放，播完即停
play greeting zh              # 单次播放中文
stop                          # 需要时立即淡出停止
```

- 每次 `play` 只播一次，不会循环；
- 想连续听第二次，再敲一次 `play`；
- 太吵随时 `vol 3` 或 `stop`。

## 5. 听感判据（本次只看这一条）

- 音量 5–10%，`play greeting en` 听是否清晰、无破音/爆音/金属撕裂；
- 不依赖电脑外录、不做 10 次循环；用户本人听感为准；
- 异常立即 `stop` 并留串口日志。

## 6. Web（复用设备原有 WiFi 配置）

新固件**不再使用空 SSID**，也不需要为了联网重新编译凭据。启动时会按以下顺序取配置：

1. NVS `wifi` 命名空间：`ssid`/`password`、`ssid1`/`password1` … `ssid9`/`password9`
   ——与 xiaozhi/StackChan 的 `SsidManager` 完全一致；
2. SD 卡 `/sd/STACKCHAN.RON` 的 `wifi: (ssid: "...", psk: "...")` ——导入到上游
   `SsidManager` 并放到候选列表最前，因此 SD 配置优先于旧 NVS 条目；
3. `CONFIG_APP_WIFI_SSID/PASSWORD` 仅作最后兜底，正常设备不需要填。

启动日志中应能看到（SSID/密码只打印 SSID 与 psk 长度）：

```
I (xxx) app/wifi-sd: imported SD credential ssid='...' psk_len=...
I (xxx) app/wifi: using upstream WiFi manager with N saved network(s); first ssid='...'
I (xxx) app/wifi: WiFi connecting to ...
I (xxx) app/wifi: WiFi connected to ..., IP=192.168.x.x
```

若 SD 卡缺失但 NVS 有凭据，会跳过第一行，直接进入 `using upstream WiFi manager`。
若两者都没有，固件不会进入配网 AP（P0 的 Web 服务已占用 80 端口），只打印
`no WiFi credential in NVS wifi namespace or /sd/STACKCHAN.RON`；此时音频串口验证仍可继续。

## 7. HTTP / SSE 已知约束（P0 已处理）

- `esp_http_server` 所有 URI handler 在**单一任务 `httpd_thread`** 中串行执行；
  因此 `/state/stream` 每次只发一帧完整 `AvatarSnapshot` + `retry: 1500` 后立即返回，
  保证仪表盘打开时 `/speak`、`/volume`、`/mute` 不被长连接阻塞。
- 客户端主动关闭 SSE/keep-alive 时，传输层会产生 `errno 104 (ECONNRESET)`；
  已将 `httpd_txrx` 标签降为 ERROR，避免正常断开刷 WARN。
- 上游 `WifiManager::SetPowerSaveLevel(PERFORMANCE)` 已调用（`WIFI_PS_NONE`），
  避免 `listen_interval=10` 下的 modem sleep 导致 HTTP 间歇超时。

## 8. HTTP 稳定性与音量基线（实测结论）

- **HTTP 服务不是自研**：使用 ESP-IDF 官方 `esp_http_server`（`components/app_web/app_web.c`），
  只注册路由 handler。
- **抓日志会打断 Wi-Fi/HTTP**：在同一台 Mac 上用 `espflash monitor`（含 `tools/capture_log.py`）
  附着 USB-Serial-JTAG 时，设备网络会整体不可达（ping 与 HTTP 同时超时），退出监控也不会立即恢复，
  需要复位。**因此做 HTTP/Web/播放验证时不要挂串口监控**；已实测不挂监控时连续 24 s 的
  `GET /` 全部 200、ping 16–56 ms。
- **音量基线**：AW88298 音量曲线 0%=-50 dB、100%=0 dB；源 PCM 素材峰值约 -12 dBFS、
  RMS 约 -29 dBFS，直接配 10% 音量会低到听不见。`tools/gen_assets.py` 在构建期把素材峰值
  归一化到 0.85 FS（仅增益，不改波形/内容），配合 `CONFIG_AUDIO_DEFAULT_VOLUME_PCT=70`
  （对齐 xiaozhi 默认），实测可听且可控；运行时仍可 `POST /volume` 或串口 `vol` 调整。

## 9. P1 舵机与表情（已烧录，待目视确认）

- `bsp_servo.c`：SCSCL UART1 1 Mbps，ID1 pan / ID2 pitch，角度映射复用 Rust 固件已标定值。
- `bsp_display.c`：SPI3 + ILI9342C/E，AW9523 复位 + AXP2101 背光，直接绘制 13 种表情；
  不引入 LVGL 或动画系统。
- Web 路由已开放：`POST /look-at {"pan_deg":25,"tilt_deg":0,"hold_ms":30000}`、
  `POST /emotion {"emotion":"happy","hold_ms":10000}`（均经 `app_core` 队列）。
- 只读诊断：`GET /audio/metrics` 返回 `samples_written` / `codec_write_failures` /
  `cancel_count` / `queue_depth_peak` / `last_play_ms` / `probe_tone_plays`，不用挂串口即可验收。
- 实测：两条 P1 路由均 204，音频回归 `samples_written=53562`、零写入失败；
  启动日志 `bsp/servo`、`bsp/display` 全部 OK，无栈溢出/重启。

## 10. P2a 传感器（已烧录验收）

- `GET /sensors` 返回前端契约：`imu`（accel_g / gyro_dps）、`ambient_lux`、
  `audio_rms`（暂 0.0，RX 麦克风 RMS 留到 P3）、`body_touch`（left/centre/right 0..3）。
- `GET /state/stream` 的 `battery.percent` 现在来自 AXP2101 电量寄存器 0xA4。
- 设备端实测：`accel_g≈(0.018, 0.992, 0.005)`、`gyro_dps` 近零、
  `ambient_lux≈4.65`、`body_touch=(0,0,0)`、`battery.percent=100`；
  未触碰时三区全 0，触摸头后壳体可看到对应区 1..3。
- `GET /settings` 仍是 503（P2b 才做持久化）；`/tasks`、`/events` 仍 404。
- 音频回归：`POST /speak {"phrase":"greeting","locale":"en"}` → 204，
  `samples_written=53562`、`codec_write_failures=0`、`last_play_ms=2186`。
- 排错记录：首版按旧注释把 Si12T 探测放在 0x50，读到该器件恒定 0xFF
  （三区全 3）；改为先判 BMI270 在 0x69 后优先探测 0x68 的 Si12T，读数恢复全 0。

## 11. P2b 设置持久化 / 事件 / 健康（已烧录验收）

- `GET /settings` 200：完整 `Settings` JSON，密钥字段以 `***` 脱敏；
  从设备原有 `/sd/STACKCHAN.RON` 恢复 `ssid=CMCC-Kd5P`、`country=CN`、
  `tz=Asia/Shanghai`、`volume_pct=25`、`head=(-18, 49)`、`wake_word_enabled=true`。
- `GET /settings/backup` 200（需鉴权）：返回未脱敏 JSON，用于备份。
- `PUT /settings` 200 `{"reboot_required":bool}`：省略块保留当前值、`***` 哨兵
  保留原 PSK/token；音频立即生效，其余字段重启生效（C 固件不做 WiFi 软重连）。
  实测把 `mdns.hostname` 改为 `stackchan-c2` → 重启后从 RON 恢复该值 → 改回 `stackchan`。
- `POST /behavior` 200 `{"reboot_required":true}`：`soliloquy_enabled` /
  `hourly_chime_enabled` / `battery_icon_enabled` / `toast_overlay_enabled` 四开关。
- `GET /tasks` 200：2 s 窗口 6 通道，实测 `imu≈183`、`ambient=4`、`power=2`，无 stale。
- `GET /events` 200：`{total, events:[{at_ms, kind, message}]}`，记录 boot 与
  speak/volume/mute/look-at/emotion/behavior/settings 操作。
- 音量变化说明：P0 时未加载 RON，固件用 `CONFIG_AUDIO_DEFAULT_VOLUME_PCT=70`；
  P2b 起按设备原 `/sd/STACKCHAN.RON` 的 `audio.volume_pct=25` 应用（与 Rust 原版一致）。
  可用 `POST /volume {"level":70}` 临时调高，或用 `PUT /settings` 持久化到 RON。
- 音频回归：`POST /speak greeting/en` → 204，`samples_written=53562`、
  `codec_write_failures=0`、`last_play_ms=2185`；P1 `/look-at`、`/emotion` 均 204。
