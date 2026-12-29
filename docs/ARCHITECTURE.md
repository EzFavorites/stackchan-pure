# StackChan C 固件架构设计（P0 已签核版）

> 状态：**2026-12-22 三方评审通过；P0 已设备端验收通过（听感干净、指标零误差）；P1 舵机与显示已实现并烧录；P2 传感器 + 设置持久化 + 事件/健康指标全部实现并设备端验收通过（P0–P2 完成）。2026-12-24：P3a 控制面 + P3b 第一批代码完成；表情渲染/动画重新移植 + 架构整理（app_face 纯算法、BSP 收薄、main 单 C 入口）完成，主机端 golden 测试 97/97 通过；当前无验收设备，设备端统一验证延后。**
> 评审材料：`REVIEW-REQUEST.md`（发起）、`REVIEW-SUMMARY.md`（三方独立评审汇总与裁决）。
> `firmware-c/` 中的根目录构建文件与 `bsp_i2c` 属于草稿，P0 开工时按本稿收敛/重写。

## 1. 设计依据：调试经验倒推出的硬约束

上一轮 Rust 固件的排查结论直接决定了本方案的边界：

| 已验证事实 | 架构约束 |
|---|---|
| 素材干净、`tx_seq` 遥测与素材逐段吻合，TX 喂数无丢样/漂移 | 应用层和播放队列**不得**自行改写 PCM 采样；音频数据通路保持单一、直通 |
| 16-bit / 32-bit 槽宽都复现破音；xiaozhi 同板正常 | **禁止自研 I²S/DMA 时序**。直接复用 xiaozhi 的 std TX(32-bit)+TDM RX(4×16-bit)+`esp_codec_dev` 路径，作为不可穿透的黑盒 |
| DMA pacing 无 underrun、`errors=0` | 诊断重点从「喂数节奏」转向「输出链路状态」；只保留必要的写入失败/队列深度指标 |
| 时好时坏、非固定配置错误 | 启动时必须按 xiaozhi 顺序完成 codec open/close；音量/静音走 codec 标准 API，不硬写寄存器 |
| Web 前端契约已稳定（`web/src/types.ts`） | HTTP 路由与 JSON schema 作为**外部契约**冻结；C 固件适配 Web，而不是反过来 |
| 电脑外录校准不可靠 | 验证以「设备端指标 + 用户听感」为主，外录仅作辅助；P0 必须留可开关的音频诊断输出 |

## 2. 分层与依赖方向

```
┌──────────────────────────────────────────────────────────┐
│ web/  (现有 SolidJS 单页，零改动，只重新构建静态产物)      │
└───────────────────────┬──────────────────────────────────┘
                        │ HTTP / JSON / SSE（契约冻结）
┌───────────────────────▼──────────────────────────────────┐
│ app_web      路由、鉴权、settings 序列化、SSE 状态推流     │
│ app_core     命令总线与单一调度任务（事件 → 各服务）       │
├───────────────┬───────────────┬──────────────────────────┤
│ app_audio     │ app_head      │ app_avatar / app_face     │
│ 素材表/播放队列│ 舵机目标角    │ 表情状态机 / 纯算法渲染    │
│ + 独立音频任务 │ (P1)          │ (绘制、动画、golden 测试) │
├───────────────┴───────────────┴──────────────────────────┤
│ app_wifi / app_console / app_rescue / app_web / app_mcp  │
│ app_boot / app_settings / app_sensors / ...              │
├──────────────────────────────────────────────────────────┤
│ bsp_cores3   CoreS3 BSP：I²C / 音频 / 电源 / SPI / LCD blit│
│              ↑ 唯一允许接触 I2S、DMA、AW88298/ES7210 的层  │
├──────────────────────────────────────────────────────────┤
│ ESP-IDF v5.5.4 + esp_codec_dev ~1.6.2 + cJSON            │
└──────────────────────────────────────────────────────────┘
```

**铁律**

1. 依赖只能向下。`app_*` 不得 include `driver/i2s_*`、不得直接读写 codec 寄存器。
2. BSP 对外只暴露语义化 API：`bsp_audio_play_pcm16()`、`bsp_audio_set_volume_pct()`。
3. 所有来自 Web/命令源的写入都先进入 `app_core` 事件队列，由单一调度任务串行执行，
   避免「HTTP 任务直接调 codec」造成的并发写竞争。BSP 只做寄存器/总线/面板 blit，
   不放表情、动画、状态机等业务逻辑；这些属于 `app_face` / `app_avatar`。
4. **播放不跑在调度任务里**：`esp_codec_dev_write` 是阻塞调用，独占会让 `/mute`、`/volume`
   排队。播放运行在**独立音频任务**；取消只在块边界置退出标志 + 5–10 ms 淡出，
   不 stop/disable DMA channel，避免重复播放与 pop 音。
5. Web 契约字段（`types.ts`）不因内部重构而变；新增能力只能**追加**可选字段。

## 3. 关键模块职责

### 3.1 `bsp_cores3`（移植层，尽量薄）

- 引脚、I²C 地址、I²S 拓扑集中在一个头文件，来自 xiaozhi `config.h`：
  I2S0 MCLK=GPIO0 / WS=GPIO33 / BCLK=GPIO34 / DIN=GPIO14 / DOUT=GPIO13，
  I2C1 SDA=GPIO12 / SCL=GPIO11，24 kHz。
- **IDF 版本裁定（评审裁决）**：不整体引入 xiaozhi manifest（它要求 IDF `>=6.0.1`）；
  只裁切 `cores3_audio_codec.cc/.h`、`audio_codec.h`、`config.h` 四个文件到 IDF 5.5.4，
  剔除 IDF6 专属分支（`audio_codec.h:21-25`），组件锁 `esp_codec_dev ~1.6.2` +
  `espressif/cjson ^1.7.19`。
- TX：standard Philips I²S，32-bit 槽，PCM16 × 65536 写入高 16 位，BCLK=64×fs，
  MCLK=256×fs（`I2S_MLOCK_MULTIPLE_256` 写死，P0 不提供配置项）；
  RX：TDM 4×16-bit，共享 BCLK/WS。注：xiaozhi 的 RX `bclk_div=8` 与 4×16-bit 所需
  64×fs 存在表述矛盾，照抄其实际配置并以首日编译/回环实测锁定单一真值。
- **硬件初始化顺序（P0 必须，来自 `m5stack_core_s3.cc`，不是 `axp2101.cc`）**：
  1. I2C1 总线初始化；
  2. Pmic（AXP2101）电源轨：写 `0x90|=0b10110100`、`0x99=0b11110-5`、
     `0x97=0b11110-2`、`0x69=0b00110101`、`0x30=0b111111`、`0x90=0xBF`、
     `0x94=33-5`、`0x95=33-5`；
  3. AW9523：`0x02=0b00000111`、`0x03=0b10001111`、`0x04=0b00011000`、
     `0x05=0b00001100`、`0x11=0b00010000`、`0x12=0xFF`、`0x13=0xFF`；
  4. **AW88298 硬件复位**：AW9523 `0x02` 拉低（`0b00000011`）→10 ms→拉高
     （`0b00000111`）→50 ms。xiaozhi 中 `reset_pin=GPIO_NUM_NC`，完全依赖此步；
     缺它会无声或异常；
  5. `i2s_new_channel → std TX init → tdm RX init → channel enable → codec_if new
     → esp_codec_dev_new → open → set_vol`（**写死，不得调整顺序**）。
- AW88298 / ES7210 通过 `esp_codec_dev` 的标准接口创建，不复制寄存器魔法数到应用层。
- 音量走 `esp_codec_dev_set_out_vol`（语义 1=-49.5 dB、100=0 dB，xiaozhi 默认 70，
  本项目默认 25% 需明确映射），不硬写 HAGCCFG4。软件音量路径会就地改写输入 buffer，
  因此播放 buffer 必须可写，不得指向 flash 常量区。

### 3.1b 模块边界与文件规模（2026-12-24 整理）

- `main/` 只保留启动编排 `app_main.c`（C）。
- `app_wifi`：WiFi C API + `wifi_bridge.cpp`（C++ 仅限该组件，桥接上游
  `78/esp-wifi-connect` 的 C++ `WifiManager`）。
- `app_console` / `app_rescue`：串口控制台、救援 HTTP 服务。
- `app_face`：纯 C 表情渲染（`face_prim` / `face_style` / `face_draw` /
  `app_face`），不依赖 ESP-IDF，主机端 `tests/run_face_tests.sh` 直接编译对比 Rust golden。
- `app_avatar`：状态机与渲染任务（`app_avatar.c` / `avatar_task.c` / `avatar_internal.h`）。
- `app_audio`：播放任务与资源表在 `app_audio.c`，纯算法优先级队列在
  `audio_queue.{c,h}`（无 ESP-IDF 依赖，可主机测试）。
- `app_wake_word`：ESP-SR WakeNet 检测任务；纯分帧/环形缓冲算法在
  `wake_framer.{c,h}`（无 ESP-IDF 依赖，可主机测试）。
- `app_esp_now`：ESP-NOW 任务（RX 命令 / TX 姿态镜像+心跳）；纯帧协议在
  `esp_now_proto.{c,h}`（无 ESP-IDF 依赖，可主机测试）。配对窗口以 avatar 的
  `app_avatar_pairing_active()` 为 allowlist 门（`POST /pair` 等经 `app_core_pair` 汇聚）。
- `app_camera`：GC0308 采集/预览/抓帧任务；`bsp_cores3/bsp_camera.c` 是 esp_video
  (V4L2 DVP + SCCB，上游 xiaozhi/StackChan 同款) 的薄封装，输出 RGB565_BE 320x240
  （`/sd/CAPTURE.565` 契约，抓帧零拷贝）；纯字节序转换在 `camera_frame.{c,h}`。
- 主机端单元测试：`tests/run_host_tests.sh` 依次跑表情 golden、`wake_framer`、
  `audio_queue`、`esp_now_proto`、`camera_frame`（系统 `cc` 直接编译，无设备）。
- `app_settings`：RON 解析/序列化拆到 `settings_ron.c`；`app_ota` 的
  TweetNaCl 拆为 `ed25519_core.c` / `ed25519_sign.c`。
- 约定：手写源码单文件不超过 800 行；生成的二进制资源表（`assets.c` /
  `web_asset.c`）除外。

### 3.2 `app_audio`

- 管理烘焙 PCM 资源表（`phrase` + `locale` → 采样指针/长度）。
- 播放请求进入固定容量 4 的优先级队列（`audio_queue.{c,h}`，纯 C 可主机测试），
  语义对齐 Rust `audio.rs`：`Priority` 0..3（Background<Normal<Important<Critical）、
  入队 FIFO、严格更高优先级抢占当前播放、满队列时 Critical 驱逐最旧非 Critical 槽位。
  抢占/停止只在块边界生效并做 8 ms 淡出（铁律 4），不 stop/disable DMA。
  同优先级请求排队依次播放（不再 latest-wins 取消）。
- 只做分块与转换边界，不碰 I²S 配置。
- 暴露只读指标：`samples_written`、`codec_write_failures`、`cancel_count`、
  `queue_depth` 峰值、`last_play_ms`、codec open/close 返回码与调用顺序日志。
- 素材缺口：前端提供 9 phrase × 2 locale，本地仅 6 个 PCM；其余组合返回 400/404
  并列出可用项，不静默失败。

### 3.3 `app_core`

- FreeRTOS 队列 + 单调度任务；命令是「意图」，不是硬件调用。
- 任务心跳写入健康表，供 `GET /tasks` 使用；异常/恢复写入事件环形缓冲，供 `GET /events` 使用。
- 命令一律经队列传递，禁止跨任务共享 codec 锁，避免死锁/优先级反转。

### 3.4 `app_web`

- 复用 `web/dist/index.html`（单文件构建），由 `tools/gen_web_asset.py` 生成
  `web_asset.h` 字节数组嵌入固件（确定性强，不用 `EMBED_FILES`）。
- 路由分组：
  - 静态：`GET /`
  - 读：`/settings`（P0 返 **503**，前端有专门提示）、
    `/state/stream`(SSE)、`/tasks`、`/events`（P0 可 404）、
    `/sensors`（若实现则 `audio_rms` 必填）、`/crash`（P0 返 **404/503**，返 200 会渲染空红框）、
    `/head/offsets`
  - 写：`/speak`、`/volume`、`/mute` 在 P0 实现；其余写路由先返回
    **501 + 纯文本 `not implemented in P0`**（不能返 204——前端会对非 2xx 才报错，
    204 会弹「播放成功」假提示并污染验收记录）。
- **SSE 必须输出完整 `AvatarSnapshot`**：`web/src/store.ts:96-100` 无校验直接解析，
  `pushSample` 无条件解引用 `battery.percent`、`audio.volume_pct`、
  `head_pose.pan_deg/tilt_deg`；缺字段会静默吞错、历史曲线永久空白。
  P0 合法默认值：`emotion:"neutral"`、`mood:"neutral"`、`face_geometry:"default"`、
  `decorator:null`、`head_pose:{pan_deg:0,tilt_deg:0}`、`head_actual:null`、
  `battery:{percent:null,voltage_mv:null}`、`wifi:{connected:true,ip:<实际IP>}`、
  `audio:{volume_pct:<实时>,muted:<实时>}`、`camera_mode:false`、`last_reply:null`。
  SSE 事件为**无 event 名**的 `data: {AvatarSnapshot JSON}\n\n`，心跳 `: heartbeat\n\n`。
- 写路由统一 Bearer token 校验（空 token 表示开发期放行）；SSE 与读路由无鉴权
  （`EventSource` 不能带自定义头），例外：`GET /settings/backup` 需鉴权。
- httpd：`max_open_sockets=8`，SSE 独立上限 ≤2、控制路由保底 ≥2 槽，
  `keep_alive_enable=true`，连接任务栈 6144，加发送超时回收。

### 3.5 配置与持久化（P0 只读复用，P2 再补写回）

- WiFi 凭据**直接复用设备已有配置**，不另造格式：
  1. NVS namespace `wifi`，键 `ssid`/`password`、`ssid1`/`password1` … `ssid9`/`password9`
     ——与 `78/esp-wifi-connect::SsidManager` 完全一致；
  2. `/sd/STACKCHAN.RON` 的 `wifi: (ssid: "...", psk: "...")` ——读取后通过上游
     `SsidManager::AddSsid()` 导入，因此 SD 配置排到候选列表最前；
  3. Kconfig `CONFIG_APP_WIFI_SSID/PASSWORD` 仅作最后兜底，不再作为主配置源。
- `app_wifi` 通过 C ABI 包装上游 C++ `WifiManager`/`SsidManager`，WiFi 初始化顺序与
  xiaozhi `WifiBoard::StartNetwork()` 一致：`nvs_flash_init → esp_netif_init →
  esp_event_loop_create_default → WifiManager::Initialize → StartStation`。
- 不把 SSID/密码/token 写进源码或日志（日志只打印 SSID 与 psk 长度）。
- SD 格式兼容旧版 `/sd/STACKCHAN.RON` + `/sd/CRASH.LOG`；P2 前先冻结 schema 与只读迁移策略，
  `PUT /settings` 的 `"***"` 哨兵语义（保留 psk/token）必须保留。

## 4. 构建与验证

- 唯一构建入口：`espressif/idf:v5.5.4` 镜像 + `./build.sh`，目标 `esp32s3`。
- Docker 由 **Kiri.app** 提供：`/Applications/Kiri.app/Contents/Resources/bin/docker`
  （Engine 28.0.0）。PATH 里没有 `docker`，`build.sh` 必须探测该路径。
  镜像已在本地，`idf.py --version` 实测输出 ESP-IDF v5.5.4。
- 组件依赖通过 `idf_component.yml` 锁定版本；镜像初始组件缓存为空，首次构建需联网拉
  `esp_codec_dev ~1.6.2`、`espressif/cjson ^1.7.19` 与 `78/esp-wifi-connect ~4.0.0`，或预填缓存。
- `build.sh` 需挂载 `../web/dist` 并去掉强制 `-i -t`，映射串口设备供烧录。
- `partitions.csv` 去掉首行 BOM；P0 用 `-O2`（`CONFIG_COMPILER_OPTIMIZATION_SIZE` 对音频实时性不利）。

## 5. 窄开工计划（逐层叠加）

| 阶段 | 范围 | 完成判据 | 不做什么 |
|---|---|---|---|
| **P0（首个窄切片）** | 工程可编译；I2C + Pmic + AW9523 复位；xiaozhi 同款音频输出；独立音频任务；Web 静态页 + `/speak` + `/volume` + `/mute` + 完整 SSE 骨架；四层音频判据 | 见下方 P0 验收判据 | 不做舵机、显示、IMU、设置持久化、唤醒词、OTA |
| P1 | 头部舵机 + 表情显示（含 AW9523/LCD 最小路径，从 StackChan HAL 抽取，C 封装） | Web 的 `/look-at`、`/emotion` 有可见动作 | 不引入完整 App 框架/动画系统 |
| P2 | 传感器、设置持久化、事件/健康指标完善 | `/settings` 可保存并重启恢复 | 不做云端/AI Agent |
| P3 | 唤醒词、sidecar agent、摄像头、OTA | 端到端语音对话跑通 | 按 P0–P2 的稳定性结果再定 |

### P0 音频验收判据（四层，不依赖电脑外录）

1. **固定探针音**：烘焙 24 kHz/16-bit PCM16 1 kHz 正弦 0.5 s（峰值 -6 dBFS），
   与 `greeting/en` 各播 10 次，音量 50%、mute=false，间隔 ≥ 素材时长 +200 ms。
2. **设备端指标**：`samples_written` 严格等于 PCM 字节数/2（误差 0）、
   `codec_write_failures=0`、`cancel_count` 与实际一致、`queue_depth` 峰值合理、
   `last_play_ms≈素材时长(±10%)`、codec open/close 返回码与顺序日志正常。
3. **连点与可重复性**：3 次 100 ms 间隔连发 `/speak`，仅最后一次完整播放、无残留；
   10 次 `samples_written` 完全一致无漂移。
4. **用户听感**：固定音量/距离，10+10 次无咔哒/爆音/金属撕裂/音调漂移。
   任一指标或听感异常**立即停止**并留日志，不做长时间循环轰炸。

**每个阶段结束都必须做一次「音频回归」**：按上述四层判据重跑，
确认 P0 的清晰输出没有被后续改动破坏。这是本次重构最重要的验收门槛。

## 6. 决策点签核结果（2026-12-22）

| # | 决策 | 签核结果 |
|---|---|---|
| 1 | 应用/服务层全 C，舵机/显示允许独立 C++ 组件 + `extern "C"` 适配 | **同意** |
| 2 | 音频基线锁定 xiaozhi 32-bit std TX + `esp_codec_dev`，不保留 16-bit 分支 | **同意并写死** |
| 3 | P0 未实现写路由返回码 | **修改：204 → 501 + 纯文本** |
| 4 | 构建环境 | **同意：统一用 Kiri Docker + `espressif/idf:v5.5.4` 镜像，本机 IDF 豁免取消** |
| 5 | Rust 代码与 `firmware-c/` 并存，不删除 | **同意**，构建脚本禁止引用旧目录，烧录产物带版本标识防混刷 |
| 6 | P0 增补硬件初始化 + 设备端音频指标 + codec 顺序写死 + SSE 全字段 | **同意并补充** |
| 7 | WiFi 配置不自建格式：NVS/SD 直接复用上游 `SsidManager`/`WifiManager` | **用户追加要求（2026-12-22 晚）**，已并入 §3.5 |

签核人：用户　日期：2026-12-22

## 7. P0 验收结果与 P1 实现（2026-12-23）

### P0 设备端验收（全部通过）

- 听感：`greeting/en` 单次播放干净，无破音/爆音（用户确认）。
- 设备端指标（`GET /audio/metrics`）：单次 `samples_written=53562`（与素材采样数严格一致）、
  `codec_write_failures=0`、`last_play_ms≈2180`（素材 2232 ms，误差 <3%）；
  连点 3 次 100 ms 间隔 → `cancel_count=2`、最后一次完整播放，无失败。
- WiFi：复用 SD `/sd/STACKCHAN.RON` 与 NVS `wifi` 命名空间，IP `192.168.1.11`，
  `GET /` 200、内嵌 Web 120428 字节；抓串口日志会干扰 Wi-Fi/HTTP，已列为硬规则。
- 音量基线：素材构建期峰值归一化到 0.85 FS + 默认 70%（对齐 xiaozhi），可控单次触发。

### P1 最小路径（已实现，未引入 LVGL / 完整 App 框架）

- `bsp_servo.c`：StackChan `SCSCL` 总线（UART1 1 Mbps，TX=GPIO6/RX=GPIO7），
  ID1 pan / ID2 pitch；角度映射沿用本仓库 `crates/stackchan-firmware/src/head.rs`
  已标定参数（中心 512、1023/300 步/度、pitch trim +49°），限位 pan ±60° / tilt ±30°。
- `bsp_display.c`：StackChan `InitializeSpi` / `InitializeIli9342Display` 最小裁剪
  （SPI3 MOSI=37/SCLK=36/CS=3/DC=35，40 MHz，ILI9342C/E 自动判别 +
  AW9523 P1_1 复位 + AXP2101 DLDO1 背光）；直接按 8 行分批绘制 RGB565 表情，
  支持前端 13 种 emotion 字符串，无 LVGL / 动画系统。
- `bsp_power.c`：新增 `bsp_power_set_backlight()`（StackChan `Pmic::SetBrightness`）。
- Web：`/look-at`、`/emotion` 经 `app_core` 事件队列接入；P0 的 `/speak`、`/volume`、
  `/mute`、SSE 契约不变；新增只读诊断 `GET /audio/metrics`。
- 初始化失败非致命：舵机/显示故障只打 WARN，不影响 P0 音频与 Web。

### P2a 传感器（2026-12-23，已设备端验收）

- `bsp_cores3/bsp_sensors.c` + `bmi270_config_blob.h`：从本仓库 Rust 驱动逐行移植
  BMI270（0x69，8192 B config blob，±4 g @100 Hz / ±1000 dps @200 Hz）、
  Si12T（0x68，三区 0..3 强度）、LTR-553（0x23，分段 lux 公式）、
  AXP2101 电量（`bsp_power_read_battery_percent()`，寄存器 0xA4）。
  地址探测顺序按本板实际 strap：先 BMI270 CHIP_ID 区分 0x68/0x69，
  再在 0x68 空闲时优先选 0x68 作为 Si12T（0x50 上另有回 0xFF 的器件，不能误选）。
- `app_sensors`：单任务 deadline-driven 轮询（IMU 10 ms / touch 50 ms /
  ambient 500 ms / battery 1000 ms），互斥锁缓存快照；慢速 BMI270 blob
  上传在该任务内执行，不阻塞启动与 Web。
- Web：`GET /sensors` 返回完整 `SensorsSnapshot`（`audio_rms` 暂为 0.0，
  RX 麦克风 RMS 留待 P3，避免动 P0 音频链路）；SSE `battery.percent` 填入
  AXP2101 实际读数；`voltage_mv` 也来自 AXP2101 VBAT ADC（1 mV/LSB、
  REG 0x34/0x35，实测 4091–4204 mV；读失败才 null）。
- 设备端实测：`/sensors` 200，IMU `(0.018, 0.992, 0.005) g` / gyro 近零，
  `ambient_lux=4.65`，`body_touch=(0,0,0)`，`battery.percent=100`；
  音频回归 `samples_written=53562`、`codec_write_failures=0`、`last_play_ms=2186`。
### P2b 设置持久化与健康指标（2026-12-23，已设备端验收）

- `bsp_cores3/bsp_sd.c`：抽出统一 SPI2 SD 挂载与 `/sd/STACKCHAN.RON` 原子写
  （`STKCFG.NEW` → `rename`），`app_wifi/wifi.c` 改为复用，消除重复挂载。
- `app_settings`：RON schema v1 解析/生成（与 `stackchan_net::Config` 双向兼容），
  HTTP 渲染完整 `Settings` JSON（`GET /settings` 脱敏 `***`，`GET /settings/backup`
  鉴权后返回明文）；`PUT /settings` 按 Rust 语义合并——省略块保留当前值、
  `***` 哨兵保留密钥、音频立即生效、其余字段提示 `reboot_required`；
  `POST /behavior` 支持四个布尔开关。
- `app_health`：2 s 滚动窗口 / 20 桶的 6 个任务通道（audio、audio_tx、imu、
  ambient、power、head）与 64 条事件环形缓冲，提供 `/tasks`、`/events`；
  事件驱动通道 min=0（空闲健康），周期传感器通道沿用 Rust 的最小节拍阈值。
- 设备端实测：启动从 `/sd/STACKCHAN.RON` 恢复 `ssid='CMCC-Kd5P' hostname='stackchan'
  volume=25%`；`PUT` 将 hostname 改为 `stackchan-c2` 后重启仍恢复该值（再改回
  `stackchan`）；最小 PUT 与 `***` 哨兵保留真实 PSK、head trim `(-18, 49)`、
  `wake_word_enabled=true`；`/tasks` imu 183 beats/2s、ambient 4、power 2，无 stale；
  音频回归 `samples_written=53562`、`codec_write_failures=0`、`last_play_ms=2185`。
- 排错记录：初版 `/behavior` 在路由表重复注册导致 `ESP_ERR_HTTPD_HANDLER_EXISTS`
  重启循环；移除重复项并把 httpd 路由注册改为非致命 WARN。PUT 首测超时重启，
  将 1.4 KiB 配置结构体移出 httpd 栈（改堆分配）并将 httpd 栈 6144→8192 后稳定。
