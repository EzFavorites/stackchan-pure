# C 固件 vs Rust 固件功能差距清单（Rust 对齐计划）

> 基线：Rust 固件 `crates/stackchan-firmware` + `crates/stackchan-core` + `crates/stackchan-net`
> + `crates/stackchan-{aw88298,axp2101,bmi270,...}`（约 42k LOC）。
> 对照对象：`firmware-c/`（现有 P0–P2：音频播放、舵机、表情、传感器、设置持久化、健康）。
> 目标：Web 前端 `web/` 零改动，C 固件在 HTTP 契约与行为语义上与 Rust 版本对齐，功能完整实现。

图例：`✅ 已实现` / `🟡 部分实现` / `❌ 缺失` / `🆕 本阶段新增`

## 0. 总体结论

现有 C 固件覆盖 Rust 的**控制面基础子集**（`/`, `/speak`, `/volume`, `/mute`, `/emotion`,
`/look-at`, `/behavior`, `/settings`(GET/PUT/backup), `/sensors`, `/tasks`, `/events`,
`/state/stream`（单帧重连版）、`/audio/metrics`），并已补齐 P3a 控制面/状态机、P3b 可靠性、
P3c 语音第一批（麦克风 RMS / lip-sync / listen + sidecar / UDP tee / 唤醒词 WakeNet）。

Rust 的完整功能面还缺 3 大类：

1. **控制面与状态机**：`/state`、`/health`、`/head/offsets`、`/mood`、`/palette`、`/face-geometry`、
   `/motion`、`/dance`、`/reset`、`/sleep`、`/wake`、`/toast`、`/listen`、`/pair`、`/look-at-point`、
   `/face-target`、`/camera/*`、`/crash`、`/crash/clear`、`/boot/mode`、`/hardware/status`、
   `/sensor-history`、`/state/ws`、`/mcp`、`/restart`、`/factory-reset`、`/firmware/update`。
2. **行为与表现**：8 种 decorator、4 种 palette、4 种 face geometry、5 种 mood、bubble 气泡、
   toast 叠加、电池图标、休眠/唤醒、眨眼/呼吸/空闲漂移、情绪自由循环、私语（soliloquy）、
   named motion（greet/nod/shake/laugh）、dance 关键帧播放、舵机平滑/限位/零位偏移、
   自动松力矩、头部追踪/注意力。
3. **外设与系统服务**：麦克风采集与 `audio_rms`、唤醒词（ESP-SR WakeNet）、listen 窗口、
   sidecar HTTP agent（录音上传/回复/朗读）、摄像头 GC0308 采集+追踪+预览、
   IR NEC 遥控、PY32 LED 环/舵机电源、AXP2101 按键、FT6336U 触摸、ESP-NOW 配对/镜像、
   mDNS + DNS-SD、SNTP + BM8563、BLE（桌面协议/配网）、签名 OTA、
   崩溃锁存/三连崩恢复模式/看门狗升级、runtime store、sensor history、MCP 工具集。

## 1. HTTP 路由逐条对照（Rust `net/http.rs` 共 50 条）

| 路由 | Rust 语义 | C 现状 | 计划 |
|---|---|---|---|
| `GET /` | 内嵌 dashboard | ✅ | — |
| `GET /health` | `{uptime_ms, version, free_heap, crash_streak, ota_slot, ota_image}` | ❌ | 新增（`crash_streak` 为 C 侧新增） |
| `GET /state` | 完整 `AvatarSnapshot`（含 decorator/mood/geometry/last_reply） | ❌（SSE 内硬编码 neutral） | 新增，与 SSE 共用 |
| `GET /state/stream` | SSE 状态推流 | 🟡 单帧+retry 重连 | 🆕 改为真实快照与变更推送（兼容单帧重连） |
| `GET /state/ws` | RFC6455 WebSocket 文本帧 | ❌ | 新增（httpd_ws） |
| `GET /sensors` | imu/ambient/audio_rms/body_touch | ✅（设备验证：IMU≈1g、ambient、audio_rms、touch） | ✅ 接麦克风 RMS |
| `GET /sensor-history` | 60×1 Hz 历史 | ❌ | 新增 |
| `GET /tasks` | 2 s 窗口 6 通道 | ✅ | 补新通道 |
| `GET /hardware/status` | `{servo_power:{enabled,attempts,settled}}` | ❌ | 新增（PY32 舵机电源） |
| `GET /events` | `{total, events}` | ✅ | 补写操作记录 |
| `GET /settings` | 脱敏 Settings | ✅ | — |
| `GET /settings/backup` | 明文 Settings | ✅ | — |
| `PUT /settings` | 合并 + 原子写 + `reboot_required` | ✅ | 补 runtime/音频立即生效 |
| `POST /emotion` | 情绪 + hold 计时 | 🟡 忽略 hold | 🆕 接入状态机 |
| `POST /look-at` | 头部目标 + hold | 🟡 忽略 hold | 🆕 接入状态机 |
| `POST /look-at-point` | 3D 点 → pan/tilt | ❌ | 新增 |
| `POST /face-target` | 归一化 2D → pan/tilt | ❌ | 新增 |
| `POST /motion` | greet/nod/shake/laugh | ❌(501) | 新增 |
| `POST /dance` | 关键帧脚本（≤1024） | ❌ | 新增 |
| `POST /reset` | 清空所有 hold | ❌(501) | 新增 |
| `POST /speak` | 烘焙短语/音效 | ✅ | 运行期合成 chirp |
| `POST /listen` | 监听窗口（3 s，Ear + ack） | ✅ | 含侧车录音 |
| `POST /pair` | ESP-NOW 配对窗口 | ✅（avatar 配对窗口 + `app_esp_now` allowlist） | 待设备验证 |
| `POST /volume` | 0–100，持久化 | 🟡 未持久化 | 🆕 持久化 RON |
| `POST /mute` | 静音，持久化 | 🟡 未持久化 | 🆕 持久化 RON |
| `POST /mood` | neutral/calm/playful/focus/sleepy，持久化 | ❌(501) | 新增 |
| `POST /palette` | default/dark/cute/dog，持久化 | ❌(501) | 新增 |
| `POST /behavior` | 4 个布尔，持久化 | ✅ | 🆕 实时生效（Rust 标注 live） |
| `POST /face-geometry` | default/chibi/wide/sleepy，持久化 | ❌(501) | 新增 |
| `POST /toast` | info/warn/error + 文本，3 s TTL | ❌ | 新增 |
| `POST /sleep` / `POST /wake` | 手动休眠/唤醒 | ❌ | 新增 |
| `POST /head/offsets` | 零位偏置，持久化 | ❌(501) | 新增 |
| `GET /head/offsets` | 读回偏置 | ❌ | 新增 |
| `GET /crash` | 最近 panic 日志（404/503） | 🟡 恒 404 | 🆕 RTC 锁存 + SD 落盘 |
| `POST /crash/clear` | 删除 CRASH.LOG | ❌(501) | 新增 |
| `GET /boot/mode` | `{mode, crash_streak, uptime_s}` | ❌ | 新增 |
| `POST /boot/mode` | 请求下次 boot 模式 | ❌ | 新增 |
| `POST /mcp` | JSON-RPC 2.0，37 个工具 | ❌ | 新增 |
| `POST /camera/mode` | 预览开关 | ✅（`app_camera` 预览 blit；chirp 边沿） | ✅ 设备验证（A/B 0 掉线、15 FPS） |
| `POST /camera/capture` | 抓帧写 `/sd/CAPTURE.565` | ✅（202，下一帧落盘） | ✅ 设备验证（153600 B 57–140 ms） |
| `GET /camera/snapshot` | 返回 QVGA RGB565BE | ✅（读 `/sd/CAPTURE.565` + X-Frame-*） | 待设备验证（GET 未单测） |
| `POST /restart` | 重启（需 token） | ❌ | 新增 |
| `POST /factory-reset` | `{"confirm":"erase"}` 清配置/NVS/日志 | ✅（SD 文件擦除 + 200 ms 重启） | 待设备验证 |
| `POST /firmware/update` | 签名 OTA | ❌ | 新增 |

## 2. 行为与表现差距

| 能力 | Rust 实现 | C 现状 | 计划 |
|---|---|---|---|
| 情绪 13 种 | `Emotion` + `StyleFromEmotion` | 🟡 静态形状可画 | 🆕 完整样式（瞳孔/眉/嘴/腮红 + 调制） |
| 情绪 hold 与优先级 | `RemoteCommandModifier` 手动保持 | ❌ | 🆕 状态机 |
| 情绪自由循环 | `EmotionCycle`（4 s dwell） | ❌ | 🆕 |
| mood 5 种 | `StyleFromMood`（影响人格/速度） | ❌ | 🆕 |
| palette 4 种 | `Palette::colors()` | ❌ | 🆕 |
| face geometry 4 种 | `FaceGeometry::baseline()` | ❌ | 🆕 |
| decorator 8 种 | `Decorator` + `draw.rs` | ❌ | 🆕 |
| bubble 气泡 | `BubbleState` + 过期 | ❌ | 🆕 |
| toast 叠加 | `toast::push` 3 s TTL | ❌ | 🆕 |
| 电池图标 | `BatteryOverlayFromPerception` | ❌ | 🆕 |
| 眨眼/呼吸/微表情/漂移 | `Blink/Breath/IdleDrift/...` | ❌ | 🆕 定时动画 |
| 休眠模式 | `sleep.rs`（闭眼/松头/暂停） | ❌ | 🆕 |
| 私语气泡 | `Soliloquy` | ❌ | 🆕 |
| 手势预设 greet/nod/shake/laugh | `NamedMotion::script()` | ❌ | 🆕 |
| Dance 关键帧播放 | `DancePlayer` | ❌ | 🆕 |
| 舵机平滑/限位/偏置/松力矩 | `head.rs` + `HeadFrom*` | 🟡 直接写目标角 | 🆕 |
| 摄像头预览 vs 表情切换 | `camera_mode` | ✅（预览期间 avatar 暂停 blit） | ✅ 设备验证 |
| 触摸/体感/光照/电量反应 | `EmotionFrom*` / `DecoratorFrom*` | ❌ | 🆕 |
| 按钮短按/长按 | `button.rs` | ❌ | 新增 |
| IR 遥控 | `ir.rs` + `EmotionFromRemote` | ❌ | 新增 |
| LED 环 | `render_leds` + py32 | ❌ | 新增 |
| 头部跟踪 | `AttentionFromTracking` | ❌ | 新增 |

## 3. 音频 / 语音差距

| 能力 | Rust | C 现状 | 计划 |
|---|---|---|---|
| P0 输出链路（24 kHz 32-bit TX + AW88298） | ✅ | ✅ 已验收 | 保持冻结 |
| 麦克风采集（ES7210 TDM RX，16 kHz） | `audio.rs RX task` | ✅ xiaozhi 路径（esp_codec_dev + esp_ae_rate_cvt） | ✅ 设备验证（7/7） |
| `audio_rms` 实时 RMS | ✅ | ✅（RX 任务，线性 0..1） | ✅ 设备验证（7/7） |
| chirp 音效（wake/pickup/startle/low_battery/camera） | 运行期合成 | ✅（`app_audio` chirp 合成） | ✅ 设备验证（7/7） |
| listen 窗口 + listen/thinking 状态 | ✅ | ✅（`POST /listen` → capture + sidecar） | ✅ 设备验证（7/7） |
| sidecar HTTP agent（上传 PCM→回 text/emotion/audio_url→播报） | `agent_sidecar.rs` | ✅（`app_sidecar`） | ✅ 设备验证（7/7，16→24 k） |
| 唤醒词 WakeNet（wn9_hiesp / wn9_xiaotexiaote） | `wake_word.rs` + esp-sr | ✅ `app_wake_word`（xiaozhi 移植，非 Rust） | ✅ 设备验证（7/7，唤醒） |
| 音频调试 UDP tee | `audio_debug.rs` | ✅（`app_audio_debug`，320 样本/20 ms 原始帧） | ✅ 设备验证（7/7，UDP 采集） |
| 优先级抢占/淡出 | `Priority` + fade | ✅ `audio_queue`（Priority 0..3 + 抢占/8 ms 淡出 + 满队列 Critical 驱逐） | ✅ 设备验证（7/7，barge-in 设计确认） |
| 定时提醒（phrase/motion） | `reminders.rs` | ✅（`app_core` reminders） | 待设备验证（SNTP/RTC/chime/reminders） |

## 4. 系统 / 可靠性差距

| 能力 | Rust | C 现状 | 计划 |
|---|---|---|---|
| 崩溃锁存（RTC）+ `/sd/CRASH.LOG` | `crash.rs` | ❌ | 🆕 |
| 三连崩 Recovery 模式 | `boot_state.rs` | ❌ | 🆕 |
| 引导模式 HTTP | `/boot/mode` | ❌ | 🆕 |
| 任务看门狗升级（stale→计数→复位） | `watchdog.rs` | 🟡 仅统计 | 🆕 |
| 硬件 WDT | TIMG0 | 🆕 ESP-IDF TWDT | 🆕 |
| 重启 / 恢复出厂 | ✅ | ❌ | 🆕 |
| runtime store（palette/mood/geometry/offsets） | `/sd/RUNTIME.RON` | ❌ | 🆕 |
| sensor history 60 s | ✅ | ❌ | 🆕 |
| 事件环 | ✅ | ✅ | 补齐来源 |
| 控制写事件记录 | ✅ | 🟡 | 🆕 |
| mDNS + DNS-SD `_stackchan._tcp` + pose 文本 | ✅ | ❌ | 🆕 |
| SNTP + 时区 + BM8563 | ✅ | ❌ | 🆕 |
| WebSocket 状态推流 | ✅ | ❌ | 🆕 |
| ESP-NOW（配对/命令/姿态镜像） | ✅ | ✅ `app_esp_now`（STKC 帧 + 静态 peer/PMK/LMK/channel + /pair 窗口 + pose 镜像/心跳） | 待设备验证 |
| BLE（NUS 桌面协议 / 电量 / 情绪 / 配网 / 配对码） | ✅ | ❌ | 🆕 |
| mDNS follower 模式 | ✅ | ❌ | 🆕 |
| 签名 OTA + trial/rollback | ✅ | ❌ | 🆕 |
| MCP 服务端 37 工具 | ✅ | ❌ | 🆕 |
| 舵机电源（PY32 pin0）与 `/hardware/status` | ✅ | ❌ | 🆕 |

## 5. 分阶段实现计划

- **P3a 控制面 + 状态机**（本轮）：`app_avatar` 状态机/渲染（palette/geometry/decorator/bubble/toast/
  battery/sleep/blink/drift/autonomy）、`app_head` 平滑/偏置/舞步、`app_runtime`（RUNTIME.RON）、
  全部缺失 HTTP 路由（state/health/head offsets/mood/palette/geometry/motion/dance/toast/sleep/wake/
  reset/look-at-point/face-target/restart/factory-reset/mcp）、`/state/ws`、SSE 实时快照、
  `POST /volume`/`/mute` 持久化、`/hardware/status`。
- **P3b 可靠性 + 系统**：crash 锁存/CRASH.LOG、Recovery 模式、`/boot/mode`、看门狗升级、
  sensor-history、事件补全、SNTP+时区、mDNS、ESP-NOW、LED 环、按键/触摸/IR。
- **P3c 语音**：麦克风采集 + `audio_rms`、chirp 音效、listen 窗口、sidecar agent、
  UDP 调试、定时提醒、唤醒词 WakeNet、OTA。
- **P3d 视觉**：GC0308 采集、`/camera/mode|capture|snapshot`、追踪、BLE 桌面协议、follower。

> 每阶段结束执行一次「P0 音频回归」（`/speak greeting/en` → `samples_written=53562`、
> `codec_write_failures=0`）。

---

## 6. 实现状态快照（截至 0ca41f2，2026-12-29 设备验收轮完成）

> 上面的 ❌/🟡 是立项时的基线，不代表当前进度。下面是当前 `firmware-c` 的实际状态（截至 HEAD `0ca41f2`，2026-12-29 设备验收轮已把大部分 P3c 语音 + 相机 + auth + LED/LCD + 舵机 + 传感器 + OTA 端到端验证为 ✅；见 §6.3b）。

### 6.1 已完成并设备端验收

- **P0 音频输出**：24 kHz 32-bit TX + AW88298（`greeting/en` 干净、音量 25%、单次触发）。
- **P1 舵机 / 表情**：SCSCL 50 Hz 规划器、ILI9342C 渲染（13 情绪 / 8 decorator / 4 palette /
  4 geometry / 5 mood / blink / breath / drift / dance / 4 named motion）。
- **P2a 传感器**：BMI270、Si12T 三区体感、LTR-553、AXP2101 电量、60 s sensor-history、SSE `battery.percent`。
- **P2b 配置存储**：SD 挂载 + `/sd/STACKCHAN.RON` 原子读写、`GET/PUT /settings`、`/settings/backup`、
  `/behavior`、`/tasks`、`/events`。
- **P3a 控制面（全部验收）**：50 条 HTTP 路由、`POST /mcp`（37 工具，与 Rust 清单逐项核对无重名）、
  `/state`、`/state/stream`（单帧+retry）、`/state/ws`（500 ms 推送）、鉴权（写路由 + backup；
  `/restart`、`/factory-reset` 始终要求非空 token；401 + `WWW-Authenticate: Bearer`；写操作记录事件）。
- **P3b 第一批（已验收）**：
  - RTC 崩溃锁存（`app_boot`，112+384 字节 `.rtc_noinit`，校验算法对齐 Rust）+ `--wrap=esp_panic_handler`；
    三次 panic → Recovery 静态模式（串口 10 s 周期诊断）；`/sd/CRASH.LOG`、`GET /crash`、`POST /crash/clear`。
  - 看门狗：ESP-IDF TWDT（4 s panic）+ 1 s supervisor + 2 s 通道 stale → `note_fault(1)` + 受控复位；
    180 s 健康窗口清 streak；`/boot/mode`、`POST /boot/mode`。
  - 时间服务：BM8563 驱动（`bsp_rtc`）+ SNTP（`app_time`，1 h 重同步、Wi-Fi 重连重同步、回调写 RTC）；
    完整 `tz_offset_minutes` 映射；启动日志 `boot @ ... (RTC, UTC)` / `(RTC, <tz>)`；
    `speech_locale`/`sntp_servers`/`tz` 运行期修改生效。
  - mDNS：UDP 5353 + `_stackchan._tcp` A/PTR/SRV/TXT（`txtvers=1 version=... path=/ mcp=/mcp kai=1 yaw pitch`），
    1 s 心跳 + 姿态即时公告（100 ms 节流 + 0.1° deadband）；follower 解析入站 TXT 驱动 `look_at`。
  - 输入：FT6336U 触摸（16 ms 轮询上升沿 tap）、AXP2101 按键（短按 tap / 600 ms 长按切 camera mode）、
    RMT NEC 红外（GPIO21）；Si12T 体感触摸唤醒；`app_input_tap()` + 控制台 `tap` 诊断。

### 6.2 已实现，待烧录验收（本轮代码已构建通过）

- `app_audio` 运行期 chirp 合成：`wake_chirp`/`pickup_chirp`/`startle_chirp`/`low_battery_chirp`/
  `camera_mode_entered_chirp`/`camera_mode_exited_chirp`（正弦表与 Rust `stackchan-tts/baked.rs` 一致）。
- 整点 chime（`app_time.c` `chime_task`）：`behavior.hourly_chime_enabled` 启动捕获、RTC 直接读取
  （UTC 整点，与 Rust 一致）、±5 s 窗口、`WakeChirp`、失败/越窗退避。
- LED 环稳态渲染（`app_avatar.c`）：13 情绪调色板 + 6 s 呼吸包络 + `BRIGHTNESS_PEAK=102` +
  Listening teal + Startled 峰值；Dance 关键帧 RGB 覆盖优先。
- **5 个新持久化控制**（`behavior:` 块，默认值与旧行为一致）：`led_enabled`（bool，默认 true，LED 总开关；
  false 立即熄灭并停所有 LED 输出）、`led_brightness`（0–100，默认 40 → peak=round(pct*255/100)=102 复现现状，
  呼吸谷值保留 0.6×peak，surprised 恒峰值，作用于稳态/listen/dance RGB）、`lcd_enabled`（bool，默认 true，
  false 背光 0 + 暂停所有 blit，背光恢复时强制全帧重绘，不影响舵机/音频/网络/HTTP）、
  `lcd_backlight`（0–100，默认 60 匹配 `bsp_power_set_backlight(60)`，运行期立即生效）、
  `camera_follow_enabled`（bool，默认 true，false 时 tracker_step/latch/cascade 全部跳过且清 tracking hold 让头回 idle、
  清 gaze perception，预览/capture 仍可用）。三 bool + servo 由 `app_core_apply_settings` 立即应用，
  `POST /behavior` 与 `PUT /settings` 均返回 `reboot_required:false`；数值走 `PUT /settings`（clamp 0..100）。
- **sleep LED 缺口修复**：`avatar_task` 稳态 LED 无 sleeping 门控，`app_core_sleep()` 写全 0 后 33 ms
  又点情绪色。现 `led_visible = !sleeping && led_enabled` 统一门控稳态/dance RGB/listen（clear 幂等不受影响）；
  `/wake` 边沿重置节流时间强制立即刷新；dance 在 sleep 中不再覆盖亮灯。
- LED/LCD/跟随控件的纯数学抽到 `components/app_avatar/led_ring.c`（host 可测，无 FreeRTOS 依赖），
  `tests/test_led_settings.c` 覆盖 peak 缩放、呼吸谷值比例、0% 全灭、565 打包、RON 默认值/往返/clamp。
- OTA（`app_ota`）：SCFW 解析 + TweetNaCl Ed25519 验签（流式 SHA-512，不复制 payload）+
  `esp_ota_*` 写非活动槽 + RTC trial 标记 / 60 s 确认 / 崩溃回滚；
  `POST /firmware/update` 实际顺序为 401 always-auth → 409 in-flight → 503 OTA disabled → 413 cap →
  400 truncated → 200/403/500（C 端 401 优先；与 Rust 参考的 409→503→401 顺序属有意差异，见 §6.4）；
  `/health` 的 `ota_slot`/`ota_image` 取真实值。`CONFIG_APP_OTA_PUBLIC_KEY` 为空时保持 503。
- 分级恢复策略（吸收“死机不恢复”教训）：新增独立 RTC 硬件看门狗 RWDT（`wdt_hal`，10 s stage0
  `RESET_SYSTEM`，保留 RTC 崩溃状态；由 supervisor 仅在健康窗口干净时喂狗）；panic handler 移入
  IRAM；supervisor 判 stale 后先走 `app_boot_set_pre_reset_hook` 安全停机（释放舵机力矩）→ 记录 fault
  → 受控复位；自动进入的 Recovery 在 60 s 冷却后自动重启回 normal（手动 `/boot/mode recovery` 保持）。
- 防失联基础（详见 `docs/RELIABILITY.md`）：启动顺序改为“救援 HTTP（Normal 8081 / Recovery 80）→
  最小电源/SPI → 设置 → WiFi + net_watch → 其余非致命外设”；Recovery 也启动 WiFi + 救援 HTTP（不再纯串口）；
  `web_guard` 每 4 s 自检 `GET /health`，连续 3 次失败受控复位（OTA 中暂停）；`net_watch` 离线 8 s 强制
  Station 重启、120 s 重启系统；健康通道扩展 avatar/input/time/mdns 并加入任务栈余量上报，
  外设缺失时 `app_health_disable_channel()` 豁免避免复位循环；HTTP 请求体 10 s / OTA 120 s 超时、
  WS 并发上限 3、token 读取 ≤100 ms 有界锁；BSP 初始化全部去掉 `ESP_ERROR_CHECK` 致命断言；
  触摸/按键/IR 失败日志 5 s 限速；brownout 计入 crash streak。
- 舵机安全闭环（吸收 Rust 事故教训）：`bsp_servo` 新增 SCSCL 位置/电压/温度/故障回读
  （寄存器 56/62/63/66 + 超时/校验），`bsp_servo_init()` 不再盲写 (0,0)；`app_head`
  在开机/唤醒/力矩重使能/写失败后先读编码器锚定规划器再下发（同步失败每 500 ms 重试且拒绝下发），
  trim 在 `app_head_init()` 之前应用，offset 先叠加再夹紧，1 Hz 监督堵转（滞后 >12° 连续 3 次 → 重锚 + 停 5 s）
  与供电跌落（<4.6 V → 停 3 s）；`app_head_get_actual` 返回真实回读值。
- 舵机 trim：`head.pan_trim_deg` / `head.tilt_trim_deg` 接入 `bsp_servo_set_trims`，默认 0 / 49°。
  注：M5Stack 原厂零位（yaw raw 460 / pitch 620、3.2 raw/°）与本项目 512 中心 + 3.41 raw/° 的
  差异仍由 trim 补偿（本机 -18° / 49°），未改映射公式。
- 提醒与 chime 使用 `behavior.speech_locale`（默认 `en`）。

### 6.2b 表情渲染 / 动画重新移植（2026-12-24，主机端验证完成，待设备目视）

- 表情渲染移到 `app_face` 纯 C 组件（`face_prim` / `face_style` / `face_draw` / `app_face`），
  按 Rust `Face::draw` + embedded-graphics 光栅规则逐像素移植；`bsp_cores3` 只保留
  `bsp_display_init/blit`。`app_avatar` 保留状态机/动画并拆为 `app_avatar.c` + `avatar_task.c`。
- 动画移植：StyleFromEmotion（300 ms 缓动）、StyleFromMood、StyleFromIntent、
  Blink（attention/engagement 速率）、三角波 Breath、IdleDrift（xorshift32）、
  IdleMicroExpression、Soliloquy（xorshift32）、GazeFromAttention、MicrosaccadeFromAttention、
  DecoratorFromBodyTouch / Loud / Shake，以及原有 8 种装饰器/气泡/电池/toast/passkey/sleep。
- 预留感知接口 `app_avatar_set_perception()`（attention/tracking/point、engagement centroid、
  intent、body_touch_any、audio_rms），待 P3c/P3d 感知任务填充；零输入即回落到自主动画。
- 主机端 golden：`crates/stackchan-sim/src/bin/face_golden.rs` 生成 79 个标签
  （57 帧 CRC32 + 22 动画数值），`tests/run_face_tests.sh` 编译 `app_face` 直接对比，
  97/97 通过。
- 架构整理：`main/` 只保留 `app_main.c`（C）；新增 `app_wifi`（C++ 桥仅限此处）、
  `app_console`、`app_rescue`；拆 `app_settings`/`ed25519`/`app_avatar` 使手写源码 ≤800 行。

### 6.2c P3c 第一批：麦克风 RMS + lip-sync（2026-12-24 立项；2026-12-29 设备验收 ✅）

- `app_audio` 新增 `audio_rx_task`：`bsp_audio_mic_open()` 打开 ES7210 TDM RX，
  16 kHz 下每 ~33 ms（528 样本）计算线性 RMS（full-scale=1.0），推入
  `app_sensors_set_audio_rms()`，`/sensors`、sensor-history、SSE 可直接读到。
- TX 播放期间按 240 样本块计算 lip-sync 包络并置 TX gate（含 150 ms tail）：
  麦克风 RMS 门控为 0，避免自激；`app_audio_tx_lip_sync()` 向渲染层提供包络。
- `app_face` 新增 `MouthFromAudio` 纯算法（dB 映射 -50..-10 dBFS、attack 20 ms /
  release 100 ms 单极点、1/64 量化），行为与 Rust 一致（主机 golden 5 个数值标签）。
- `app_avatar` 每 tick 从 `app_sensors_get()` 合并 `audio_rms`/`body_touch_any` 到
  `app_avatar_set_perception()` 预留接口；TX 包络优先、空闲用麦克风 RMS 驱动
  `app_face_frame_t.mouth_open`。

### 6.2d P3c 第二批：listen 录音 + sidecar agent（2026-12-24 立项；2026-12-29 设备验收 ✅）

- `app_audio`：新增 listen 捕获窗口（20 ms 帧 / 320 样本，上限 30 s，PSRAM 缓冲；
  `app_audio_capture_start/poll`）与任意 PCM 播放入队（`app_audio_play_pcm_owned`，
  沿用块边界取消/淡出/TX lip-sync）。
- 新增 `app_sidecar` 组件：
  - `POST /listen` 触发（`app_core_listen` 同时起 Ear + Wake chirp + sidecar 捕获）；
  - 捕获完成后检查 Wi-Fi 链路，进入 Thinking（15 s 上限），POST 原始
    `audio/L16;rate=16000;channels=1` 到 `behavior.agent_sidecar_url`，带
    `Authorization: Bearer`（`agent_sidecar_token`）、`X-Session-Id`（`/sd/SESSION.UUID`，
    首次用 UUIDv4 生成并持久化）、`X-Persona-Name`（`persona_name`）；
  - 解析 `{text, emotion, audio_url}`：info toast + 事件记录 + `last_reply`
    （经 app_core 回调）+ 情绪标签（2.5 s hold）+ `ExitThinking`；
  - `audio_url` 可选 GET（同源 token）→ 16 kHz s16 PCM 播放入队；
  - 失败路径（capture/link down/post failed/timed out/missing text）：warn toast +
    事件记录 + `last_reply.ok=false` + Sad 2.5 s，并清 Thinking；
  - URL 仅接受 `http://ipv4:port[/path]`，与 Rust 解析一致；空 URL 时任务空闲。

### 6.2e P3c 第三批：音频 UDP 调试 tee（2026-12-24 立项；2026-12-29 设备验收 ✅）

- 新增 `app_audio_debug` 组件：`behavior.audio_debug_udp_target` 非空且为
  `ipv4:port` 时订阅 `app_audio` 原始 16 kHz 麦克风帧流，每 20 ms 一帧
  （320 s16 LE = 640 字节，无头）通过 UDP 发往目标；Wi-Fi 断开时关闭 socket，
  重连后重建；无效/空 target 仅记日志并空闲。
- `app_audio` 新增无阻塞帧监听接口 `app_audio_add_frame_listener()`（最多 4 个，
  RX 任务分发，供 debug tee / wake-word 共用）及 `app_audio_tx_gate_active()`。

### 6.2f P3c 第四批：麦克风采集 xiaozhi 路径 + 唤醒词 WakeNet（2026-12-24 立项；2026-12-29 设备验收 ✅）

- `bsp_audio` 麦克风采集改为 xiaozhi 官方路径（**不参考 Rust**，Rust 唤醒链路未跑通）：
  `esp_codec_dev_open({16 bit, 4ch, mask ch0, 24 kHz})` +
  `esp_codec_dev_set_in_channel_gain(ch0, 30 dB)` + `esp_codec_dev_read()`（TDM slot0 已解交织）
  与 xiaozhi `CoreS3AudioCodec::EnableInput/Read` + `AudioService::ReadAudioData` 逐行一致。
- 唤醒词：新增 `app_wake_word` 组件，纯 ESP-SR WakeNet（非 Rust）：
  `esp_srmodel_init("model")` 加载 srmodels.bin 注册表 → `esp_wn_handle_from_name` →
  `create(DET_MODE_90)` → 512 样本/32 ms AlignedFramer（16 字节对齐，满足 dl_fft FFT 契约）
  → `detect()`；`behavior.wake_word_enabled` 默认关，`wake_word_model` 为空回退 `wn9_hiesp`
  （注册表同时打进 `wn9_xiaotexiaote_tts2`）。
- 门控「仅在静默时监听」与 Rust 任务一致：自身 TX 播放 + 150 ms 尾音、休眠态跳过检测，
  `framer` 复位丢弃部分块，前后门音频不拼接；检测命中后 `app_core_listen(4000 ms)`，
  与 `POST /listen` 汇聚到同一捕获 + sidecar 流水线；命中后 5 s 冷却防级联重触发。
- 分区表新增 `model`（data/spiffs @0xE00000，1.9 MB），`sdkconfig.defaults` 加
  `CONFIG_MODEL_IN_FLASH=y`、`CONFIG_SR_WN_WN9_HIESP=y`、`CONFIG_SR_WN_WN9_XIAOTEXIAOTE_TTS2=y`；
  esp-sr CMake 在构建期生成 `build/srmodels/srmodels.bin` 并 flash 到该分区（572 KB，双模型）。
- 纯算法已抽到 `app_wake_word/wake_framer.{c,h}` 并用主机测试
  `tests/test_wake_framer.c`（`cc` 直接编译，无设备）：320→512 分块边界、
  reset 丢部分块、16 字节对齐、ring 回绕顺序 + 最旧丢弃、drain 上限。通过。

### 6.2g P3c 第五批：音频优先级 / 抢占淡出队列（2026-12-24 立项；2026-12-29 设备验收 ✅）

- 从 Rust `crates/stackchan-firmware/src/audio.rs` 迁移 `Priority` 与抢占语义：
  纯算法抽到 `app_audio/audio_queue.{c,h}`（无 ESP-IDF 依赖）：
  - 等级 `APP_AUDIO_PRIORITY_BACKGROUND(0) < NORMAL(1) < IMPORTANT(2) < CRITICAL(3)`，
    对齐 `stackchan_core::voice::Priority`（`#[repr(u8)]` 判别值顺序）。
  - 容量 4（对齐 Rust `AUDIO_TX_QUEUE`）；入队 FIFO；
    队满时非 Critical 直接丢弃（返回 `ESP_ERR_NO_MEM`），Critical 依照
    Rust `try_dispatch_utterance` 驱逐最旧非 Critical 槽位并插到队首，其余保序；
    全为 Critical 时丢弃新入项。
  - 出队按最高等级优先、同级最旧优先（Rust 采样器取 FIFO 队首；C 侧按等级取以兑现
    Priority「高等级抢占低等级」契约，同等级仍为 FIFO）。
  - 严格更高等级（`audio_queue_should_preempt`，空闲时 in-flight 记为 Background）
    置抢占标志。
- `app_audio.c`：单槽 latest-wins → 队列 + 播放任务按块边界检查：
  - 抢占/停止只在 chunk 边界（`PLAY_CHUNK=240`≈10 ms）观测；已写出样本时先
    `write_fade_tail`（8 ms 线性淡出）再切换，不 stop/disable I²S；
  - 停止改为 stop epoch（`app_audio_stop` 递增并清空队列 + 释放 PCM）；
  - 新增 `app_audio_play_phrase_priority` / `app_audio_play_pcm_owned_priority`；
    既有 `app_audio_play_phrase` / `app_audio_play_pcm_owned` 默认 `NORMAL`
    （对齐 Rust 所有生产调用点均为 Normal）；
  - `queue_depth_peak` 改为真实队列长度峰值；`cancel_count` 统计抢占/停止打断的播放。
- 主机测试 `tests/test_audio_queue.c`：等级常量与严格抢占判断、同级 FIFO、按等级出队、
  满队列丢弃非 Critical、Critical 驱逐最旧非 Critical 且保序插队首、全 Critical 拒绝、
  drain 保序；`tests/run_host_tests.sh` 统一跑 face golden + wake_framer + audio_queue。
- UDP tee（`behavior.audio_debug_udp_target`）已在 6.2e 接入（fe0c07d），本轮核对无需改动。

### 6.2h P3b 余项：ESP-NOW 配对/命令/姿态镜像 + `/factory-reset` 核对（2026-12-24，待设备验证）

- 从 Rust `crates/stackchan-net/src/esp_now.rs` + `crates/stackchan-firmware/src/net/esp_now.rs`
  移植 ESP-NOW：
  - 新增 `app_esp_now` 组件；纯协议编解码抽到 `esp_now_proto.{c,h}`（无 ESP-IDF 依赖）：
    帧头 `STKC` + version 1 + kind 0x00..0x06（Heartbeat / SetEmotion / LookAt / Reset /
    Speak / EnterPairing / PoseMirror）、心跳 6 字节、PoseMirror 体 `{"pan_deg":F,"tilt_deg":F}`
    （1 位小数，NaN/inf → 0.0）、MAC（裸 12 hex / 冒号 17）/ 32-hex 密钥解析。
  - 任务（`app_esp_now.c`）：按 `esp_now` 配置 `esp_wifi_set_channel`（可选）/ `esp_now_init`
    / `esp_now_set_pmk` / 静态 peer（LMK + encrypt）/ 广播 peer（`ff:ff:ff:ff:ff:ff`，不加密）
    / `esp_now_register_recv_cb`；`esp_now.enabled=false` 时完全空闲。
  - RX：接收回调只拷贝入队，任务内按 allowlist（静态 peer MAC 或配对窗口）过滤后解码；
    SetEmotion/LookAt/Speak/EnterPairing 的 JSON 体复用 HTTP 解析器并调 `app_core_*` /
    `app_audio_play_phrase`；Heartbeat / PoseMirror 仅记录不执行（不镜像他人姿态）。
  - TX：200 ms tick（同 Rust `TX_TICK_MS`；`tx_rate_hz` 仅配置校验、不调速），姿态变化
    >0.5° 发 PoseMirror，否则 1 Hz 发 Heartbeat（都发过则顺延心跳截止）。
  - 配对窗口：`app_avatar_enter_pairing` 的 `dec_pairing_*` 新增 `app_avatar_pairing_active()`
    作为 allowlist 门（`POST /pair`、MCP `enter_pairing`、入站 EnterPairing 均经由
    `app_core_pair` 汇聚），与 Rust `esp_now::PAIR_WINDOW` 等价。
  - 主机测试 `tests/test_esp_now_proto.c`（纳入 `run_host_tests.sh`）：帧头/心跳/PoseMirror
    编码-解码往返、错误分支（短帧/坏 magic/版本/未知 kind/超长/短缓冲）、非有限姿态归零、
    姿态阈值、MAC 与 hex key 解析。
- `/factory-reset`：核对 `app_web_system.c` 已按 Rust 语义真实执行（token 强制 + `{"confirm":"erase"}`、
  SD 不可用 503、逐文件 unlink 同 Rust 6 个文件 + `RUNTIME.RON/RUNTIME.NEW`、202 后 200 ms
  重启），仅状态表过期，本轮更新为已实现/待设备验证。

### 6.2i P3d 第一批：GC0308 摄像头选型 + 采集 + `/camera/*` 真实帧（2026-12-24 立项；2026-12-29 设备验收 ✅，`GET /camera/snapshot` 另待测）

- **选型（上游）**：查 xiaozhi-esp32 (`main/boards/m5stack/core-s3/m5stack_core_s3.cc` +
  `main/boards/common/esp_video.cc`) 与 m5stack/StackChan (`firmware/main/hal/board/stackchan.cc`
  `InitializeCamera`)：二者在 CoreS3 上均用 `espressif/esp_video` 的 V4L2 DVP + SCCB 路径
  (esp_cam_sensor 的 GC0308 驱动)，Kconfig `CONFIG_CAMERA_GC0308=y` +
  `CONFIG_CAMERA_GC0308_DVP_*_320X240_20FPS=y`。按 IDF 5.5.4 固定 `espressif/esp_video: "2.4.1"`
  (requires IDF >= 5.4；2.5/2.6 面向 P4/IDF6)，在 `main/idf_component.yml` hoist 依赖，
  未引入 IDF6 manifest；SCCB 复用已有 I2C1 (`bsp_i2c_bus()`)，传感器 20 MHz 自时钟，
  XCLK/RESET/PWDN 不占 GPIO（同 xiaozhi 引脚表）。
- 格式选择：`CONFIG_CAMERA_GC0308_DVP_RGB565_BE_320X240_20FPS` +
  `..._DEFAULT_FMT_RGB565_BE_320X240_20FPS`（esp_video 2.4.1 映射为 `V4L2_PIX_FMT_RGB565X`），
  帧字节即 `/sd/CAPTURE.565` 的 `rgb565be` 契约，抓帧零转换/零拷贝（DQBUF 后直接写 SD）。
- 实现：
  - `bsp_cores3/bsp_camera.c`（BSP 层）：`esp_video_init` DVP+SCCB → open
    `ESP_VIDEO_DVP_DEVICE_NAME` → `VIDIOC_S_FMT` RGB565X 320x240 → 2×mmap/`REQBUFS`/`QBUF`
    → `STREAMON`；`bsp_camera_fetch/release` 零拷贝借出/回收帧；`VIDIOC_S_DQBUF_TIMEOUT`
    1 s 防止传感器卡死；校验协商格式不符则标记不可用。
  - `app_camera`（应用层）：`camera_frame_be_to_native` 纯算法（RGB565 BE→面板 native
    uint16，主机测试）；DVP 20 FPS 常驻取帧（传感器格式固定无 fps set_para），消费端
    （预览 blit / luma stats / tracker / cascade / publish）由 `camera_pace.{c,h}`
    节流到 15 FPS（`frame_ms = ceil(1000/15) = 67 ms`，早到帧仍 fetch+release 保持
    驱动队列流转，capture 不被节流），`app_avatar_camera_mode()` 时转换并
    `bsp_display_blit` 预览，`app_camera_request_capture()` 时把下一帧写
    `/sd/CAPTURE.565`；初始化失败非致命（仅日志）。
  - 路由/联动：`POST /camera/capture` → `app_camera_request_capture()`（202 同 Rust）；
    `GET /camera/snapshot` 已按 Rust 读 SD + `X-Frame-Format/Width/Height`（存在性/503/404 对齐）；
    `POST /camera/mode` → `app_core_set_camera_mode()`，边沿播放 `camera_mode_entered/exited_chirp`，
    `avatar_task` 在 camera_mode 期间跳过 avatar blit（modifier 继续跑）；camera_mode 下 tap 与
    MCP `take_photo` 都触发抓帧。
  - 主机测试 `tests/test_camera_frame.c`（纳入 `run_host_tests.sh`）。
### 6.2j P3d 第二批：纯 C 追踪算法移植（motion tracker + Viola–Jones cascade）（2026-12-24，主机端验证完成，待设备验证）

- **来源**：`crates/tracker`（`lib.rs` motion tracker + `luma.rs` + `cascade.rs` +
  `cascade_data.rs`）。这是**主机可测的纯算法**，与 Rust 真值逐字段对照，不依赖设备。
- 实现：
  - `components/app_tracker/tracker_luma.c`：RGB565→luma + 分块平均（`fill_block_luma`）。
  - `components/app_tracker/tracker_track.c`：`tracker_step`（warmup / tracking / holding /
    returning / global-event）、8×6 网格差分、时间窗、连通域标签、P 增益映射、死区、
    空闲回归、`target_smoothing_alpha` EMA、pose clamp。
  - `components/app_tracker/tracker_cascade.c`：Viola–Jones integral image + stump 级联
    evaluate / scan / scan_around_centroid（Q16.16 scale，与 Rust 相同约定）。
  - `components/app_tracker/tracker_cascade_data.c`：`tracker_frontal_face`（由 Rust
    `cascade_data.rs` 生成的 90 KB 级联数据）。
  - `components/app_tracker/CMakeLists.txt` + `main/CMakeLists.txt` 注册 `app_tracker`。
  - 主机测试 `tests/test_tracker.c`（65 checks：luma 极值、warmup、no-motion、idle-return、
    左右/上下 patch 方向、全局光照拒绝、死区、reset、α 平滑、undersized frame、pan 饱和、
    integral 边界、tiny edge 级联 fires/rejects、frontal 级联拒绝 flat+noise、ROI clamp、
    rgb565 帧转换），纳入 `tests/run_host_tests.sh`。
- **关键修复**：`label_blobs` 的 `visited[]` 未初始化 → 栈垃圾使连通域偶发漏算（-O2 下
  非确定）。补 `memset` 后 65/65 通过且 5 次运行确定。Rust `cargo test -p tracker` 55/55 通过。
- 主机验证：`bash tests/run_host_tests.sh` 全部通过（face golden 102、wake_framer、audio_queue、
  esp_now_proto、camera_frame、tracker 65）。
- 待设备：目视跟踪/俯仰方向、cascade 人脸检测（tracker→head 接线见 6.2k）。

### 6.2k P3d 第三批：tracker overlay 集成（camera 帧 → tracker → 头姿）（2026-12-24，主机端验证完成，待设备验证）

- **来源**：Rust `camera.rs`（tracker step + `build_tracker_config` overlay）、
  `attention_from_tracking.rs`（lock/release 状态机）、`head_from_attention.rs`（优先级：
  dance > tracking > hold > idle）。
- 实现：
  - `components/app_tracker/tracker_latch.c` + `include/tracker_latch.h`：
    `AttentionFromTracking` 的 attention 侧状态机（lock_ticks=3 / release_ms=1500；
    Holding 仅在见过 fresh Tracking 后才计入；Warmup/Returning/GlobalEvent 清零计数）。
    纯算法，无 IDF 依赖，主机可测。
  - `app_head`：新增 `app_head_set_track_pose(active, pan, tilt)` 目标槽，优先级
    dance > tracking > hold > idle（与 Rust `HeadFromAttention` priority 20 的语义一致：
    跟踪不抢 dance 覆盖，也不抢 hold）；servo 总开关关时清掉 tracking 位。
  - `app_camera`：camera 任务在 capture/preview 之外每帧跑 `tracker_step`，
    结果过 latch；锁定期间 `app_head_set_track_pose(true, pose)`，释放时关。
    `build_tracker_config()` 从 `app_settings_get` 覆盖 fov_h/fov_v/
    target_smoothing_alpha/flip_x/flip_y（对齐 Rust `build_tracker_config`，
    无 SD 配置时走 `tracker_default_config`）。
  - 级联 overlay：见 6.2l（face engagement 状态机 + resumable sweep）。
- 主机验证：`tests/test_tracker.c` 增至 85 checks（+7 个 latch 用例：3 连 Tracking 锁定、
  Holding 无前驱 Tracking 永不锁、Warmup/GlobalEvent 清零、release 窗口、reset 忘状态）。
  Rust 对照 `cargo test -p stackchan-core attention_from_tracking` 19/19 通过。
- 构建：`firmware-c/build.sh build` 通过（`0x1f9fc0`，app 分区余 60%）。
- 待设备：目视点头/摇头跟随、翻转开关效果、锁定延迟 ~100 ms、释放 1.5 s 后回 idle。

### 6.2l P3d 第四批：face 级联 overlay（resumable sweep + engagement 状态机 → gaze/表情）（2026-12-24，主机端验证完成，待设备验证）

- **来源**：Rust `camera.rs` 的 cascade gating（`CASCADE_PERIOD=16`、
  `CASCADE_ROI_DIM=96`、`CASCADE_SLICE_WINDOWS=32`、`last_face` 回放）+
  `attention_from_tracking.rs::advance_engagement`（`FACE_LOCK_HITS=3`、
  `FACE_RELEASE_MISSES=10`）。
- 实现：
  - `components/app_tracker/tracker_engage.c` + `include/tracker_engage.h`：
    `advance_engagement` 的纯 C 镜像（Idle→Locking→Locked→Releasing→Idle；
    Locked/Releasing 再遇 face 重新确认；face 无 centroid 防御性 no-op）。
    无 IDF 依赖，主机可测。
  - `app_camera`：每 `CASCADE_PERIOD` 帧启动 `tracker_cascade_scan_begin`
    （ROI 中心 = 最大运动 blob），随后每帧 `tracker_cascade_scan_slice(32)`
    协同推进；中间帧回放 `last_face`；无运动候选则取消 sweep 并丢 face。
    `tracker_engage_step` 推进 hysteresis；锁定/人脸 centroid 通过
    `app_avatar_set_perception` 喂给 gaze/表情（engaged / has_face_centroid /
    face_nx,ny / attention=Tracking）。
  - 级联 scratch（96×96 ROI integral ≈122 KiB）PSRAM 分配；失败则级联跳过
    （仅运动跟踪）。
- 主机验证：`tests/test_tracker.c` 增至 104 checks（+6 个 engage 用例：3 连 face 锁定、
  单 hit 后 miss 重置、Locked 10 miss 释放、Releasing 再遇 face 重锁、
  face 无 centroid 防御、reset 忘状态）。Rust 对照
  `cargo test -p stackchan-core advance_engagement` 通过。
- 构建：`firmware-c/build.sh build` 通过（`0x20ed70`，app 分区余 58%）。
- 待设备：人出现在画面中央 → 3 帧锁定后 gaze/头部跟随；人脸离开 → 10 帧释放回 idle；
  no-motion 时仅 motion 跟踪（cascade 只在有 blob 时跑）。



### 6.2m P3d 第五批：desktop（NUS）协议纯 C 移植（2026-12-24，主机端验证完成）

- **来源**：`crates/stackchan-desktop-protocol`（LineFramer + inbound JSON
  dispatch + outbound builders + `is_safe_relative_path`），无 IDF 依赖。
- 实现：`components/app_desktop/stackchan_desktop_protocol.c`（618 行）+
  `include/stackchan_desktop_protocol.h`。NUS 新行分帧（8 KB 上限、
  溢出丢弃至下一换行恢复）、`cmd/evt/time/snapshot` 顶层分发、
  `time:[epoch,tz]` 数组形式、base64 chunk 解码、路径穿越拒绝。
  GATT/NimBLE 服务器（BLE 服务 + 桌面任务接线）待 6.2n。
- 主机验证：`tests/test_desktop_protocol.c` 90 checks 全过（分帧碎片/
  CRLF/溢出、各 cmd 解析、time 数组、base64、安全路径、outbound JSON）。
- 构建：`firmware-c/build.sh build` 通过（含 NimBLE 开启，
  `0x210830`，app 分区余 58%）。

### 6.2n P3d 第六批：BLE GATT 服务器（NimBLE）（2026-12-24，主机端构建验证完成，待设备验证）

- **来源**：Rust `ble/server.rs` 的 GATT 面（服务/UUID/安全门控/写入
  wire 契约），NimBLE（IDF 5.5.4）实现；协议契约对齐 Rust，Web/桌面
  客户端零改动。
- 实现：`components/app_ble/app_ble.c`（596 行）+ `include/app_ble.h`。
  服务：DIS 0x180A、Battery 0x180F、Stack-chan 8a1c0001（emotion 字节）、
  Audio 8a1c0020（volume+mute rw+notify）、Avatar control 8a1c0030
  （emotion/look/reset/speak 写入，wire：emotion 3B、look 6B i16 厘度、
  speak 2B 短语/语言）、View 8a1c0040（camera_mode rw+notify、capture）、
  Provisioning 8a1c0010（SSID rw / PSK w）、BluFi 0xFFFF、NUS 6e400001
  （desktop RX/TX）。控制写需 EncryptedAuthenticated（否则
  INSUFFICIENT_AUTHENTICATION）；BluFi 例外（ESP provisioning app
  在配对前发送）。配网 auth 门对齐 Rust `apply_wifi_credentials`：
  ATT 写层要求 EncryptedAuthenticated（比 Rust commit 时门控更早/更
  严），PSK 长度 8-63 校验在 commit 前，空 PSK 允许（开放 AP），与
  Rust 一致。
  （desktop control 任务接线见 6.3 待实现）。
- 构建：`firmware-c/build.sh build` 通过（NimBLE 全链，`0x246ad0`，
  app 分区余 54%）。主机测试不回退（desktop 90 checks / tracker 104）。
- 待设备：手机 nRF Connect 发现 `Stack-chan`、passkey 配对、
  emotion/audio/camera 特征读写、BluFi 配网、desktop NUS 收发。

### 6.2o P3d 第七批：desktop control 任务（status/owner/name/unpair/
time/turn/folder push）（2026-12-24，主机端构建验证完成，待设备验证）

- **来源**：Rust `desktop_control.rs` 的命令面语义（Ack/StatusData
  wire 经 `stackchan_desktop_build_ack/status_ack` 复用 6.2m 主机测试的
  构建器）。
- 实现：`components/app_desktop_ctrl/desktop_control.c`（361 行）+
  `include/app_desktop_control.h`。BLE NUS RX → 队列 → 专用任务
  （BLE 栈不碰 SD/flash）。
- 命令面：`status`（StatusData：name/sec/sys.uptime/sys.heap）、
  `owner`（log+ack）、`name`（`/sd/DEVICE.NAM` 原子写 + 软复位）、
  `unpair`（NimBLE `ble_store_clear()`）、`time`（epoch → BM8563 UTC 写，
  Hinnant civil 逆算法，无 libc gmtime）、`turn`（首文本块 → toast 预览
  64B）、`char_begin`/`file`/`chunk`/`file_end`/`char_end`（folder push：
  路径安全校验、每文件 256 KB 上限、`/sd/desktop/<char>/<path>` 原子写、
  失序 opcode → `ok:false`）。
- 新增 BSP：`bsp_sd_write_bytes_atomic` / `bsp_sd_write_desktop_file`
  （open-or-create `/sd/desktop/`）+ `bsp_rtc_set_epoch`。
- 构建：`firmware-c/build.sh build` 通过（`0x246ad0`，app 分区余 54%）。
  主机测试不回退（desktop 90 / tracker 104 / camera_frame）。

### 6.2p P3d 第八批：passkey LCD overlay + `name` 启动重播 +
provisioning commit（2026-12-24，主机端构建验证完成，待设备验证）

- 实现：`app_ble_passkey()` getter；avatar 渲染任务在
  `app_face_render_frame` 后叠 `face_draw_passkey`（`FACE_CANVAS_W/H`
  画布，非 sleeping 且 passkey != 0 时）。
- `name` 启动重播：`app_ble_init` 读 `/sd/DEVICE.NAM` 恢复设备名
  （裁掉尾部换行），再 `ble_svc_gap_device_name_set`。
- provisioning commit：SSID 写入暂存、PSK 写入触发
  `commit_provisioning()` → `app_wifi_add_credential` +
  `app_wifi_reconnect_now()`，PSK 无条件清空（不留密文）。
- 构建：`firmware-c/build.sh build` 通过（`0x246ff0`，app 分区余 54%）。
  主机测试不回退（desktop 90 / tracker 104）。

### 6.2q P3d 第九批：BluFi 帧解析端口 + app_blufi 拆分（2026-12-24，主机端验证完成）

- **来源**：Rust `stackchan_net::blufi`（1012 行 host 测试模块）→
  `components/app_blufi/app_blufi.c`（纯 C、无 ESP-IDF、可主机测试）+
  `include/app_blufi.h`。帧布局 `[type][fc][seq][len][data][crc16 LE?]`；
  CRC16-CCITT（0x1021 / 0xFFFF）；type 字节低 2 位（00 control /
  01 data）、高 6 位 subtype；encrypted 帧跳过 CRC 校验；
  `blufi_build_report_wifi_status()` 出 3 字节 payload。
- **BLE 接线**：`components/app_blufi/ble_blufi.c` 从 `app_ble.c`
  拆出（含分片重组、SSID/PSK 暂存、commit、GetVersion /
  ReportWifiStatus / Error 应答）。`app_ble` ↔ `app_blufi` 通过回调
  解耦（`app_ble_set_blufi_rx_cb` / `app_ble_notify_blufi`），无组件
  依赖环。`app_blufi_init()` 在 `app_main.c` 的 `app_ble_init()` 后注册。
- **规模**：`app_ble.c` 868 → 704 行（<800 约束）；总 BLE 代码分散
  到 `app_blufi` 组件（`app_blufi.c` 110 + `ble_blufi.c` 201）。
- 主机测试：`tests/test_blufi.c`（179 行 / 40 checks，CRC 已知向量、
  type 字节打包、round-trip ack、CRC 错、truncated、分片标志），
  已加入 `tests/run_host_tests.sh`。主机测试全绿（face 102 /
  wake_framer / audio_queue / esp_now / blufi / camera_frame /
  tracker 104 / desktop 90）。
- 构建：`firmware-c/build.sh build` 通过（`0x247860`，app 分区余 54%）。
- 待设备：ESP provisioning app 经 BluFi 0xFFFF 配网端到端。

### 6.2r P3d 第十批：desktop permission/render 语义 + 1 Hz battery notify（2026-12-24，主机端验证完成）

- **来源**：Rust `desktop_permission.rs` / `desktop_render.rs` →
  `components/app_desktop_ctrl/{desktop_permission.c,desktop_render.c}`。
  permission：tap-twice（同区两拍，左=deny/右=approve once，centre 取消）、
  释放沿手势、3 s 窗口、5 s 决策闩锁；纯 C 无分配，主机测试 34 checks。
  render：`waiting>0`→curious、`running>0`→happy、`total>0`→neutral、
  `total==0`→释放自治；25 s 保持（两个 10 s keepalive）；主机测试 14 checks。
- **接线**：`desktop_control_task` 现在消费 `SNAPSHOT`（render 驱动
  情绪/保持 + toast；permission 处理 prompt 到达/替换/撤回：LCD 唤醒、
  pickup_chirp、toast）；50 ms 队列超时驱动 body-touch 决策 tick，
  决策经 `stackchan_desktop_build_permission` 出站 + startle/wake_chirp。
- **snapshot.prompt 解析**：`stackchan_desktop_protocol.c` 增加
  `json_field_prompt`（id/tool/hint；absent/null=无 prompt，空 id 拒绝，
  对齐 Rust `parse_prompt`）；host 测试 90→101 checks。
- **1 Hz battery notify**：`app_ble` 新增 `battery_notify_task`，连接时
  每 1 s 检查 0x2A19 电平变化才 notify（断连/未变跳过）。
- **app_ble 入站多订阅**：单回调 → 4 槽订阅表（render/permission/control
  都看到 snapshot，对齐 Rust pubsub）。
- **desktop_time**：核对 Rust `desktop_time.rs` — C `bsp_rtc_set_epoch`
  用 Hinnant `days_from_civil` 逆（1970-01-01=day 0，周四），与 Rust
  `unix_to_datetime`/`days_to_ymd`（`(days+4)%7`，同闰年游走）语义一致；
  TIME_SYNC 处理已在 6.2o 接线。
- 构建：`firmware-c/build.sh build` 通过（`0x2481a0`，app 分区余 54%）。
  主机测试全绿：face 102 / tracker 104 / desktop 101 / permission 34 /
  render 14 / wake_framer / audio_queue / esp_now / blufi / camera_frame。
- 待设备：desktop 权限 tap-twice 真机、情绪渲染真机、battery notify
  nRF Connect 观察、time-sync 后 RTC 读取。

### 6.2s 审查 findings 修复（2026-12-24，构建 + 主机测试验证完成）

- **BLOCKER-1（栈溢出）**：`desktop_control_task` 8K 栈 / `desktop_outbound_task`
  4K 栈，但 `rx_item_t`（9048 B）+ `outbound_t`（8200 B）+ `reply_status`
  栈上 `buf[8192]` 启动即溢出。修复：队列项改堆分配（持 `heap ptr + len`），
  `8 KB line` / `9 KB inbound` 由生产者 malloc、处理/发送后 free，队列满/oom
  路径无泄漏；`reply_status` 缓冲改堆。新增 host 测试
  `tests/test_desktop_queue_item.c`（3 checks 断言队列项保持指针大小）。
  提交 `20eb09a170`。
- **MINOR-1**：删 `json_field_i32/i64` 未用 helper（time-sync 直接用
  strtoll/strtol），消除 `-Wunused-function`。提交 `993d1babfa`。
- **MINOR-2**：本地 `BLE_UUID128_INIT` 改名 `SC_BLE_UUID128_INIT`
  （与 NimBLE 头宏冲突），消除重定义警告。提交 `0d6fa7ebda`。
- **MINOR-3**：BLE CHR_SPEAK 忽略 `data[0]` phrase / `data[1]` locale 恒播
  greet。修复为按 `stackchan_net::ble_command::decode_speak` 映射
  wire byte 0-8 → 音频短语表（wake/pickup/startle/low-battery/camera chirp、
  greeting、acknowledge_name、battery_low），locale 0=en 2=zh，对齐
  `POST /speak` 语义。提交 `5f94d0c24e`。
- **MINOR-4**：`tracker_cascade_scan_begin` / `scan_around_centroid` 文档承诺
  截断返回 false 但无 len 参数。增加 `frame_len` 参数并校验
  `frame_w*frame_h*2 > frame_len` → false；更新相机调用方与主机测试
  （tracker 105 checks）。提交 `64822fc5c9`。
- **Q-1**：`docs/http.md` 补 `GET /audio/metrics` 路由行（固件诊断，6 个计数字段，
  web 不消费）。提交 `4b376c6d0e`。
- **Q-3**：配网 auth 门对齐 Rust `apply_wifi_credentials`。C ATT 写层已要求
  EncryptedAuthenticated（比 Rust commit 时门控更早/更严）；补 PSK 长度
  8-63 校验于 commit 前（空 PSK 允许开放 AP），一致。记录于 6.2n。
  提交 `14466a636f`。
- 构建：`firmware-c/build.sh build` 通过（`0x248310`，app 分区余 54%），
  0 新增警告。主机测试全绿：face 102 / tracker 105 / desktop 101 /
  permission 34 / render 14 / queue_item 3 / blufi / wake_framer /
  audio_queue / esp_now / camera_frame。

### 6.2t 设备首轮验收：内部 RAM 耗尽 + 屏幕字节序/band 竞态修复（2026-12-24，构建 + 主机测试验证完成）

- **背景**：烧录 `2d77606` 后启动日志（`logs/docker-boot-0.txt`）显示
  `heap_init` 内部 RAM 仅 75 KiB，4104 ms 起 SD 读 / camera DVP DMA /
  BLE controller / HTTPD / mcp / console / time / mdns 全部
  `ESP_ERR_NO_MEM`，主 HTTP 80 未起（WiFi 连上但无法通信）。同时 owner
  目视反馈：屏幕颜色与 Rust 不一致、表情线条错位/缺线。
- **根因 1（内部 RAM）**：`nm` 显示内部 DRAM ≥1 KiB 静态 144.0 KiB，
  其中 `app_ble` `s_line_pool`（64 KiB）+ `s_framer`（8 KiB）、
  `app_audio` `tone`（24 KiB）+ `chirp_buf`（16 KiB）、`app_wake_word`
  `s_wake`（6 KiB）合计 ~115 KiB。
  **修复**：`sdkconfig.defaults` 开启
  `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY` + `NOINIT`，上述缓冲全部
  `EXT_RAM_BSS_ATTR` 移入 `.ext_ram.bss`（PSRAM）；`app_health` `s_events`
  （6.6 KiB）+ `app_sensors` `s_hist`（3.1 KiB）一并移入；`app_wake_word`
  `drain_ring` 栈 scratch 从 2560 降为 512 采样（原 5 KiB 在 4 KiB 任务栈
  上）。内部 DRAM ≥1 KiB 静态 **144.0 → 18.8 KiB**（释放 125 KiB）。
  提交 `4d37b05c` + `71b972be`。
- **根因 2（陈旧 err）**：`app_main.c` 里 `app_blufi_init()` 是 `void`，
  原代码 `err = app_blufi_init(); if (err != ESP_OK)` 用陈旧 `err`（来自
  `app_ble_init`）导致同一失败重复日志。修复：`app_blufi_init()` 单独调用
  无返回值检查；每个 init 步骤各记一次失败。提交 `4d37b05c`。
- **根因 3（屏幕字节序）**：Rust `ILI9342CRgb565`（`ColorOrder::Bgr` +
  `ColorInversion::Inverted`）推大端（高字节先）；C 画布是 native-LE u16，
  `bsp_display_blit` 原样 `memcpy` 进 band 直发 SPI → 高低字节反了。
  **修复**：`bsp_display_blit` 拷贝进 band 时逐像素 `lcd_swap16`
  （native-LE → BE wire）；avatar 与 camera 预览（`camera_frame_be_to_native`
  已转 native-LE）统一走此契约。提交 `dcdb3fab`。
- **根因 4（SPI mode）**：C `spi_mode = 2`，Rust `SpiMode::_0`。修复为 0。
- **根因 5（band 异步竞态）**：`esp_lcd_panel_io_spi`（`trans_queue_depth=10`）
  `draw_bitmap` 异步入队，返回时 DMA 未完成；下一轮 `memcpy` 覆盖正在传输的
  `band` → 线条错位/缺线。**修复**：注册 `on_color_trans_done` + counting
  semaphore，每 band 后等 DMA 完成再复用 `band`（200 ms 超时返回
  `ESP_ERR_TIMEOUT`，不 deadlock）。提交 `dcdb3fab`。
- 构建：`firmware-c/build.sh build` 通过（`0x246f30`，app 分区余 54%）。
  主机测试全绿（face 102 / tracker 105 / desktop 101 / permission 34 /
  render 14 / queue_item 3 / blufi / wake_framer / audio_queue / esp_now /
  camera_frame）。
- 待设备：重新烧录后核对 `mem[start..boot complete]` 内部 RAM 回升、
  主 HTTP 80 可达、SD/camera/BLE 初始化成功、屏幕颜色正确且表情完整。

### 6.2u 设备第二轮验收：WakeNet 崩溃（PSRAM spinlock）+ 舵机真断电（2026-12-24，构建 + 主机测试验证完成）

- **WakeNet 崩溃**：烧录 `b5db9a7`（内存+显示修复）后启动到 4861 ms
  `Guru Meditation Error: Core 0 panic'ed (Interrupt wdt timeout on CPU0)`，
  addr2line → `app_wake_word.c:148 drain_ring` → `spinlock_acquire`。
  根因：`wake_state_t` 整体 `EXT_RAM_BSS_ATTR` 入 PSRAM，内嵌
  `portMUX_TYPE ring_lock` 也在 PSRAM —— ESP32-S3 spinlock 必须内部 DRAM，
  外部总线读自旋触发中断看门狗。**修复**：`ring_lock` 移出结构体为文件级
  `static portMUX_TYPE s_ring_lock`（普通内部 .bss），三处
  `taskENTER/EXIT_CRITICAL` 改用 `&s_ring_lock`；同时 `drain_ring` 栈
  scratch 2560→512 采样（5 KiB→1 KiB，wake task 栈 4096 B），循环 drain
  直到排空（`wake_ring_drain` 已支持部分 drain 保留最新样本）。
  提交 `ba21e83`。
- **舵机假断电**：`servo_enabled=false` 仍带电（servo 在动/发吵）。
  根因：`bsp_py32_init` 无条件拉高 pin0；`app_head_init` disabled 分支
  只跳过 init 不关电；disabled 分支 torque 释放条件
  `bsp_servo_is_initialized()` 恒 false → 从不断电；`pre_reset_safe_stop`
  的 torque-off 在 s_lock==NULL 时 INVALID_STATE。
  **修复**：`bsp_py32_init` 只初始化设备/锁并置 pin0 低（安全默认）；
  新增 `bsp_py32_set_servo_power(bool)`（读改写 pin0 DIR/PULLUP/OUT、
  200 ms settle、更新 `/hardware/status`）；`app_head_init` disabled 分支
  断电兜底；`app_head_set_enabled(false)` 先 torque-off 再断电；
  `head_task` disabled 分支断电一次；`pre_reset_safe_stop` 加断电兜底；
  `app_main` 在 settings 后、`app_head_init` 前按 `servo_enabled` 决定
  电源。提交 `7da169a`。
- 构建：`./build.sh build` 通过（`0x2473f0`，app 分区余 54%）。
  主机测试全绿（face 102 / tracker 105 / desktop 101 / permission 34 /
  render 14 / queue_item 3 / blufi / wake_framer / audio_queue / esp_now /
  camera_frame）。
- 待设备：重烧后核对无 WakeNet 崩溃、`/health` 正常、`/hardware/status`
  `servo_power.enabled=false` 且舵机无动作/无噪声；切回 enabled=true 时
  power on + torque on + 动作正常。

### 6.2v 显示竞态二次修复（残留 sem token）+ 硬件 trace 开关（2026-12-24，构建 + 主机测试验证完成）

- **显示偶发线条错位（二次）**：`bsp_display_blit` 的 `s_tx_inflight`
  条件等待在 ISR 先于检查完成时被跳过，留下残留 semaphore token，下一
  band 过早消费并覆盖在途 DMA（偶发 8 行错位）。**修复**：删除
  `s_tx_inflight`，每个 band 无条件等 `xSemaphoreTake`（一次
  draw_bitmap → 一次 color-trans-done）；入口与错误/超时路径
  `drain_tx_done()` 清残留；`trans_queue_depth` 10→2。
  提交 `bcc477f`。
- **硬件 trace 开关**：新增 `components/app_trace`（`hw_trace.h`：
  `HW_LOGI/HW_LOGW`），编译门 `CONFIG_STACKCHAN_HW_TRACE`（默认 y），
  运行期开关默认 ON（`CONFIG_STACKCHAN_HW_TRACE_DEFAULT`），console
  `hwlog on|off|status`；每行 `[hw]<tag>` 前缀、单 `hw` ESP_LOG tag。
  覆盖 bsp_servo（init/torque/set_pose/read_pose，1–10 Hz 限速）、
  bsp_py32（init/servo power on-off/LED 5 Hz）。提交 `d81e794`。
- 构建：`./build.sh build` 通过（`0x247a20`，app 分区余 54%），
  0 新增警告。主机测试全绿（face 102 / tracker 105 / desktop 101 /
  permission 34 / render 14 / queue_item 3 / blufi / wake_framer /
  audio_queue / esp_now / camera_frame）。
- 待设备：重烧后核对表情无错位、`hwlog status` 可查、servo/power/LED
  trace 行可见且可 `hwlog off` 静音。

### 6.2x 相机预览刷新卡顿：主机测量 + I/O 修复 + 帧供/面板 trace（2026-12-25，构建 + 主机测试验证完成）

- **背景**：CoreS3 上 `camera_mode` 开 → 预览每帧刷新“数秒”（本机
  观察帧间隔 >1 s，CPU 明显空闲）。主机微基准（cambench）：单帧全部
  CPU ≈0.2 ms（`be_to_native` 0.019 ms、blit band 交换/拷贝 ~0 ms、
  `tracker_step` 0.111 ms、cascade 全扫描 0.063 ms、32 窗口切片
  0.044 ms）⇒ CPU 不是瓶颈；卡顿在 I/O。
- **根因（esp_video 内部核实）**：DQBUF 等待 `ready_sem`
  （`esp_video.c:1322`，超时 1 s，`VIDIOC_S_DQBUF_TIMEOUT`）；驱动
  `VIDIOC_REQBUFS` 把 buffer 数钳制到 2
  （`esp_video_device_common.c:144-149`），帧缓冲在 PSRAM
  （`DVP_MEM_CAPS`）。2 缓冲下 camera task 持有帧跨 blit+tracker+cascade
  ~ms 时，DVP 只剩 1 个可写缓冲；任何额外阻塞（面板 band DMA 等、
  head I2C1 锁、SD SPI3 写）→ DVP 无缓冲可用 → 下一 DQBUF 等新帧。
  另：预览路径 `camera_frame_be_to_native` + `bsp_display_blit`（内部
  又 `lcd_swap16`）对 camera 帧做了净零的双重字节交换，白耗一次
  153600 B 拷贝 + 一个 153600 B PSRAM 中间缓冲。
- **修复**：
  - `bsp_camera.c`：`CAM_BUFFER_COUNT` 2→3（+150 KiB PSRAM，让 DVP 在
    相机任务持帧期间继续填）；`bsp_camera_fetch` DQBUF 失败时
    `HW_LOGW` 记录等待 µs。
  - `bsp_display.c`：band 循环重构为 `blit_bands(frame, be_copy, tag)`；
    新增 `bsp_display_blit_be`（RGB565X 帧原样 `memcpy` 进 band，不再
    逐像素交换）。`bsp_display_blit` 委托 `blit_bands(...,"sw")`。
    新增 `[hw]display blit[sw|be] ...` 拷贝/DMA 分段统计 + 超时计数。
  - `app_camera.c`：预览直接 `bsp_display_blit_be(data)`（零转换，无
    中间缓冲，删除 153600 B PSRAM `preview`）；`bsp_camera_release()`
    提前到 cascade 门之后（帧在 tracker_step / scan_begin 后不再被读，
    slice 只读 scratch），在 head/avatar 锁阻塞之前归还 DVP 缓冲。
    新增每 32 帧 `[hw]camera f32 ...`（interval/fetch/blit/track/pub
    均 + max，fails；15 FPS 消费节流后 interval 均值≈67 ms、skip>0）。
  - `app_camera/CMakeLists.txt` +`app_trace`。
  - `tests/test_camera_frame.c` 新增“swap∘be_to_native == 原字节”恒等
    测试（证明直推 BE 帧与旧路径网线像素一致）。
- 构建：`./build.sh build` 通过，0 新增警告；主机测试全绿
  （camera_frame 含新恒等测试）。
- 待设备：重烧后核对 `[hw]camera f32` interval≈67 ms（15 FPS 消费节流，skip>0）、
  fetch 均/最大 <100 ms 且 `DQBUF wait` / `fetch fail` 零；`[hw]display
  blit[be] dma` 均值 ~2 ms、`to=0`（无 `draw_bitmap tx timeout`）；
  camera_mode 开→首帧 / 关→表情回绘 ≤200 ms；`mem` 内部不变。
- 已知（benign，b4f3df4 设备验收）：相机 ON 250 s 段偶发
  `E:RX:153600-3840`（~0.14% 帧；idle 0 次）：`esp_cam_ctlr_dvp_cam.c:786`
  在 VSYNC 帧尾按 `fb_size_in_bytes != received_size` 校验，收到 0 个半块时
  SYNC_END 末尾仍无条件 memcpy 1 个 `dma_buffer_hsize`（3840 B）→ 3840 ≠
  153600 → 打日志、`received_size = 0`，在 SYNC_END 末尾 `dvp_start_capturing()`
  重置 GDMA 重臂下一帧；不调用 `on_trans_finished`，坏帧不进 V4L2 队列 →
  消费者看不到短帧（f32 fails=0、无 short frame 日志），丢 1 帧对
  preview/tracker/capture 无实质影响（15 FPS 节流下 skip 本身也会吸收）。
  非 15 FPS 节流/WiFi 改动所致（DVP 路径未改）；计数 0/3/7 在 5000 帧/窗口
  上是 Poisson 噪声；无 `D-ISR OVF`/`VS-ISR OVF` 日志说明事件队列未溢出，
  无需 3→8 或改 managed_components。

### 6.2y 显示 dirty-band blit（逐 band 脏区追踪 + 按 span 推送）（2026-12-25，主机端验证完成，待设备验证）

- **背景**：`bsp_display_blit` 每帧全量推送 30 band（240/8），表情/眨眼/
  气泡/toast 等局部变化也全屏刷。Rust 侧 `DirtyBands` 按 band 追踪脏区、
  只推送变化 band。本阶段把同语义移植到纯 C（不照搬 Rust 代码）。
- **脏区追踪**：新增 `components/app_face/face_dirty.{c,h}`（纯整数数据，
  无 HAL 依赖，主机端可测）。30 个 band × 半开 x-span `[x0,x1)`（120 B，
  无内部 DRAM 静态占用）。`face_dirty_state_diff` 对渲染后的 canvas 与
  上一帧 shadow 做逐像素 diff，得到精确每 band span；`span`/`rect`/
  `union`/`full` 助手与 Rust `DirtyBands` 语义一致（span 粒度，非整 band）。
- **按 band blit**：`bsp_display_blit_bands(frame, x0, x1)` 新增（保留
  `bsp_display_blit` 全量接口）。复用既有 5120 B band 缓冲 + 每 band
  LE→BE 交换 + 无条件等 DMA（`bcc477f` 契约）+ 入口 drain。
- **接入**：`avatar_task` 渲染后 diff → 有变化 band 走 banded blit，
  首帧 / 相机退出 / blit 失败强制全量；相机预览帧仍全量（`app_camera`
  未动）。shadow 帧 153600 B 走 SPIRAM 优先堆分配（非内部 DRAM 静态）。
- **可观测**：每 2 s `HW_LOGI("display", "face blit: bands=N/30 ...")` +
  `/health` 新增 `display_blit{bands,bytes,us,full}`。
- **测试**：`tests/test_face_dirty.c`（主机端，真实渲染帧 diff 对比暴力
  扫描；眨眼仅眼 band、静态零、清回背景 union、palette 全 dirty、blit
  失败后全量）+ Rust `DirtyBands` 单测镜像。接入 `run_host_tests.sh`。
- 构建：`./build.sh build` 通过。主机测试全绿（face 102 金样不变 +
  face_dirty 新增 + 其余全套）。
- 待设备：烧录后核对表情无错位、`/health` 的 `display_blit.bands`
  在静态表情下远小于 30、`hwlog` 中 `display` 行可见。


### 6.2z 运动平滑（S-curve + 启动锚定 + idle 漂移）与相机 AEC 亮度（2026-12-25，构建 + 主机测试验证完成）

- **运动 S-curve**：旧 `axis_step`（梯形，速度阶跃）换成
  `components/app_head/head_planner.{c,h}` 的 jerk-limited S-curve
  （主动 `v=80°/s a=300°/s² j=1500°/s³`，idle `20/120/500`），
  `head_axis_step`/`head_axis_settled`（含 acc→0 判停）。纯 C、无 ESP-IDF，
  主机端可测（`test_head_planner.c`）。
- **启动锚定 + grace**：`bsp_servo_init` 不再使能扭矩；首个 tick
  `bsp_servo_anchor_at_boot()`（先读编码器→写回为 goal（无运动）→再上
  扭矩），避免上电抽搐/呲呲。锚定后 4 s grace（`HEAD_GRACE_MS`）内 idle
  不动，随后才漂移。
- **定时写 + 死区**：写路径改 `bsp_servo_set_pose_timed`（~25 Hz，
  `move_time = 2×发送周期`，`speed=0`），0.1° 死区，settled 后停止写。
- **idle 漂移**：绝对随机跳 → `head_idle_target`/`head_idle_interval`
  相对 ping-pong（pan ±4°、tilt 0–4°，8–15 s 间隔），方向翻转，非绝对跳。
- **相机 AEC 亮度**：`bsp_camera.c` STREAMON 后经 SCCB 写
  `0xfe=0x00`→`0xd3=0xC0`（可调，默认 0xC0，厂 0x48 偏暗/灰），失败仅
  WARN 不破坏流。`camera_frame_stats`（BT.601 luma min/max/sum）+ 每 32 帧
  `[hw]camera stats f=… lum avg/min/max`（区分传感器暗 vs blit 故障）。
- **构建**：`./build.sh build` 通过（`0x24ad40`，app 分区余 54%），0 新增
  警告；主机测试全绿（含 `head_planner`、`camera_frame` 新增 stats 测试）。
- **待设备**：烧录后核对无上电抽搐、S-curve 平滑（限值内）、~25 Hz 定时
  写、idle 微漂移、`[hw]camera stats` 亮度正常、`[hw]head pose` 行、舵机
  静音；相机 AEC 后预览亮度正常、无 `RX`/DQBUF 卡死。


### 6.2aa 舵机禁用语义：只关控制与力矩、位置可读（2026-12-28 主机测试验证完成；2026-12-29 设备验收 ✅）

- **owner 语义调整**：`servo_enabled=false` 不再是「假断电」——只关
  「控制指令」与「力矩（torque）」，位置保持可读。disabled 状态下
  PY32 舵机电源轨保持上电、SCSCL 总线保持初始化，head 任务以 1 Hz
  只读 `PRESENT_POSITION_L` 刷新 `head_actual`（`GET /state` 返回真实
  角度，不再 null）。不写任何运动目标/时间/速度、不上扭矩、不产生运动。
- **启动流程**：`app_main` 在 settings 确认后无条件上轨电（含 disabled）；
  `app_head_init` disabled 分支以只读方式 `bsp_servo_init()`（不使能
  扭矩），任务首 tick 即 torque off + 1 Hz 只读。
- **使能恢复**：disabled→enabled 保持安全 anchoring——先读位姿→写回目标
  （无运动）→torque on（`bsp_servo_anchor_at_boot()`），不会一使能就窜动。
- **fail-safe 保留**：settings 不可读（SD 缺失 / init 失败）时仍轨电 OFF、
  总线不初始化、不发帧（`head_actual` 为 null）。
- **构建**：`./build.sh build` 通过，mem guard PASS；主机测试全绿
  （`test_head_lock` 新增 disabled 只读/rail 保持/零写入/re-enable anchor/
  fail-safe 覆盖）。
- **待设备**：烧录后核对 disabled 时 `/hardware/status` `servo_power.enabled=true`
  且舵机无力矩/无动作/无噪声，`/state` `head_actual` 为真实角度；切回
  enabled=true 时 anchor 顺序（无 dash）后动作正常。

### 6.3 仍待实现

- **P3d 视觉**：剩余为桌面 permission/render 的设备端观察（6.2r 待设备）
  与 `/factory-reset`、ESP-NOW 余项（见 §6.3b）。
  （permission/render/battery 6.2r；BluFi 6.2q；
  provisioning commit + name 重播 + passkey overlay 6.2p；
  desktop control 6.2o；GATT 服务器 6.2n；NUS 协议 6.2m；
  运动 tracker + latch + 头姿 6.2j/6.2k；face 级联 overlay 6.2l；
  GC0308 采集 + `/camera/*` 6.2i；mDNS follower `app_mdns`。）

> P3c 语音已全部代码就绪（麦克风 xiaozhi 路径 + 唤醒词 WakeNet + listen 捕获 + sidecar agent +
### 6.3b 设备验证队列（2026-12-29 更新；无验收环境时累计后统一验证）

> 2026-12-29 设备验收轮（b4f3df4 / bf83dff / 448b099 / f8bfee2 / 50102d7）已把大部分
> P3c 语音 + 相机 + auth + LED/LCD + 舵机 + 传感器 + OTA 端到端验证为 ✅。仍在队列的
> 条目列在下方「待验证」，已通过的不再重复排队。

**✅ 已设备验证（2026-12-29）**
- 相机 DVP / 截断 / tracker gate / 15 FPS / WiFi TX 修复：相机 A/B 0 掉线、
  `/health` 0/125 DOWN、f32 70 ms；capture 153600 B 57–140 ms；E:RX benign。
- 音频 / 语音 / WakeNet / sidecar（7/7）：`/audio/metrics`、`/speak`、唤醒、
  UDP 采集、sidecar 16→24 k、barge-in 设计确认。
- LED / LCD / backlight / camera_follow 控制 + web（14/14）+ Orca 浏览器
  （链路正常 / AuthDialog / 导航 / console 0）。
- auth 重构：后端 401×4、401→503 顺序、events、rescue、未配置&已配置两态；
  web UI；host tests 146 + guards。
- OTA 端到端：401/400/403/413→200→slot 1 trial→72 s confirmed；dev key 启用。
- 舵机 disabled 可读 + 授权测试：look_at / offsets / reset / motion / dance /
  sleep-wake；anchor raw 修复无 dash；位姿记录 1.6° / 56.57°。
- 传感器 / 遥测数值：`/sensors` IMU≈1g、ambient、audio_rms、touch；
  `/task` stale=[]；`/health`；`/crash` 清。
- `battery.voltage_mv`：AXP ADC 读取实测 4091–4204 mV（1 mV/LSB、REG 0x34/0x35、
  失败返回 null），非旧“always null”。
- flash 分区分块写验证：5 块 23 s、version 匹配、无 merged.bin；log live 不复位。
- 设备 / 工具：stackchan-pure 产物名、auth token 重设、curl 口径等。

**⏳ 待验证（仍未做 / 缺条件）**
- BLE / BluFi / desktop（BLE 已初始化，无 skipped ble；端到端发现/配对/BluFi/desktop 待验）。
- ESP-NOW（需第二设备）。
- `/factory-reset` 真擦除。
- 按键 / 触摸 / IR。
- SNTP / RTC / chime / reminders。
- mDNS DNS-SD。
- OTA 409 / trial 回滚。
- 唤醒并发 / 多次稳定。
- 真实 sidecar providers（STT / LLM / TTS key）。
- `/camera/snapshot` GET。
- tracker 真实场景精度。
- 舵机 >30° 物理 anchor。
- camera follow 动头。
- `battery.voltage_mv` 端到端数值核对（已实测 4091–4204 mV；长期稳定性 / 低电量曲线待验）。
- log boot 高 uptime。
- web 自动化测试（手工 Orca 浏览器已验）。
- 屏幕朝相机位姿已移走需手摆。

- 6.2b 表情渲染重构与动画移植（PSRAM 整帧 + 8 行带 blit、各动画肉眼/日志）。
- `docs/RELIABILITY.md §6` 的 6 项可靠性验收。
- 每个阶段/功能单独提交，验证出问题时按提交回退。

### 6.4 与 Rust 的已知细微差异

- `GET /health` 的 `version` 取 ESP-IDF `esp_app_desc` 版本（当前 `"1"`，Rust 为 crate 版本）。
- `GET /health` 新增 `crash_streak`（Rust 只在 `/boot/mode` 报）；两端口径一致：panic 钩子计数一次，
  未经过 panic 钩子的 WDT/brownout/CPU lockup 复位在 boot 时补计一次（有效 panic latch 不重复计），
  180 s 健康窗口清零；Recovery 进入时保留计数供 `/health`、`/boot/mode` 展示，自动 Recovery
  60 s 退出回 Normal 前清零（Rust 在进入 Recovery 时即清零）。
- BLE 自定义服务/特征 UUID 统一为 `8a1c00xx-7b3f-4d52-9c6e-5f5ba1e5cf01`、NUS 为
  `6e400001/2/3-b5a3-f393-e0a9-e50e24dcca9e`（此前 C 侧字节序写错，见 6.2n 修正）；SM IO 仍为
  `DISP_YES_NO`（Rust 为 `DisplayOnly`），NUMCMP 自动接受、DISP 由外设生成 6 位码显示。
- 崩溃复位原因字符串映射：`ESP_RST_UNKNOWN` 首次上电显示 `Unknown`（Rust 为 `ChipPowerOn`）。
- `POST /factory-reset` 删除列表 = Rust 6 个文件 + C 侧 `RUNTIME.RON/RUNTIME.NEW`。
- `app_health` 的 audio/audio_tx 通道最小事件数仍为 0（事件驱动，head=25 已对齐 Rust）。
- LED 呼吸亮度按 C 端 `now_ms()` 相位计算（Rust 用 monotic instant 同相位语义）。
- 语音队列出队按最高等级优先（同级 FIFO）；Rust 采样器取 FIFO 队首（仅满队列 Critical 头插）。
  C 侧按等级取以兑现 Priority 契约；同等级行为与 Rust 一致。
- 语音队列同优先级连发不再 latest-wins 取消（旧 C 行为），改为进入容量 4 队列依次播放，
  与 Rust 一致；P0 验收文档中「连点 3 次 `/speak` → cancel_count=2、仅最后一次播放」
  为旧语义记录，现应观察到 3 次完整播放（`cancel_count` 不再递增，除非有更高优先级抢占或
  `app_audio_stop`）。
- 相机：C 侧用 esp_video 2.4.1 DVP + GC0308 RGB565_BE 直接出帧（Rust 用 esp-hal LCD_CAM +
  gc0308 驱动）；预览按面板 native uint16 做 BE→LE 字节交换（Rust 预览缓冲直接用相机字节序，
  由 Rust 渲染管线适配）。
