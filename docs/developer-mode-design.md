# Developer Mode — 崩溃自恢复与设备可达性设计

> 迁移自 [andymai/stackchan-kai](https://github.com/andymai/stackchan-kai)，在 stackchan-pure 独立维护，作为历史参考保留。
> 文中的上游 Rust 路径/分支/提交为当时记录；C 固件的对应实现见 [ARCHITECTURE.md](ARCHITECTURE.md) 与 [RELIABILITY.md](RELIABILITY.md)。

> 状态：v1 设计稿 + v3 实现差异说明（下方「实现说明」为准）
> 日期：2026-12-21
> 关联：`1f1f328`（panic 停机）、`6d901f3`（OTA trial 回滚）、`f1e29e1`（crash latch）
> 适用分支：`main`（`feat/wake-word-esp-sr` 已合并）

---

## 实现说明（v3，2026-12-21 修订）

本设计的核心目标——**任何状态下设备都有一条可连回的通道**——已实现。
v2 曾采用"运行时门控"降低改动风险，但实测恢复态与正常态几乎无差别，
且仍执行 `board::bringup` 的舵机 boot-nod（USB 重枚举的电流尖峰源）。
v3 把恢复态收敛为**一条独立启动路径**，与下文的 v1 设计稿对应关系如下：

| 项 | v1 设计稿 | v3 实际实现 |
|---|---|---|
| `boot_state` | 结构体 + `Persistable` | `[u8; N]` 字节缓冲（esp-hal `persistent` 只接受数组）+ magic/checksum |
| panic handler | halt → reset | `note_panic()` + `software_reset()`，已落地 |
| 崩溃计数 | RTC streak + 30 s 健康窗 | `note_panic` / `note_healthy` / `health_task`，阈值 3，已落地。**v3.2 健康窗改为 180 s**（见下） |
| 恢复模式任务裁剪 | 只 spawn 最小控制面 | **启动早期分支**：在 OTA 检查 / crash latch 消费之后、`board::bringup` 之前进入静态 loop。零板级外设初始化、零任务 spawn；仅 USB-Serial-JTAG（defmt logger 已全局挂接）+ TIMG0 WDT + 1 Hz 心跳 |
| 恢复态 Wi-Fi / HTTP | 保留最小路由 | **不启动**——目标是恢复 USB 枚举，HTTP 控制面属于正常态 |
| 硬件 WDT | TIMG0 10 s | TIMG0 20 s；正常态由 `watchdog_task` 每 5 s 喂狗，恢复态在静态 loop 内直接喂狗 |
| WiFi 凭据 | RTC + NVS 两级 | 仅 RTC 镜像（`cache_wifi` / `cached_wifi`），已落地；NVS 为后续项 |
| `reset_reason` | 真实读取 | 启动早期无条件读取并打印；`render_log_entry` 也用它，已落地 |
| WDT 复位计入崩溃 | — | **v3.1**：WDT 硬件复位（`CoreMwdt0/1`、`CpuMwdt0/1`、`*RtcWdt`、`SysSuperWdt`）调用 `note_panic()`，连续挂死三次自动进恢复模式；此前 WDT 复位不经过 panic handler、streak 恒为 0，导致设备反复挂死却不进恢复 |
| 恢复态串口 post-mortem | — | **v3.1**：恢复模式进入静态 loop 前通过 defmt 打印 `reset reason` + 完整 panic 快照（`file:line` + `message`）+ `crash_streak`。无 panic 快照时（WDT/软件复位）明确提示查看 reset reason。这是恢复态唯一诊断通道（无 SD / HTTP） |
| 任务看门狗升级 | 只告警不复位 | **v3.2**：6 通道心跳（新增 `audio_tx`，覆盖 TX feeder 卡死）。任一通道连续 **2 个 5 s 窗口** stale → 记录 `FAULT_WATCHDOG_STALE` + 计入 streak + `software_reset()`；仅全通道健康时才喂硬件 WDT，20 s TIMG0 WDT 作为兜底（看门狗自身被饿死时生效）。恢复态 post-mortem 重放 `last fault` |
| 健康窗时长 | 30 s | **v3.2**：180 s。实测掉电卡死发生在启动后 ~30–40 s，30 s 窗口会在两次故障之间清零 streak 导致永远到不了 Recovery；3 分钟覆盖最坏故障时刻，稳定运行仍会清零 |
| 头部运动限速 | 直接写目标位，18° 跳变 = 900°/s | **v3.2**：`stackchan_core::MotionPlanner` 限速 120°/s + 限加速 600°/s² + `Pose::clamped` 目标夹紧。仅在上电/唤醒/力矩恢复/写失败时读一次编码器同步，其余按规划器开环喂步进；1 Hz 监督做堵转检测（>12° 连续 3 s 则重锚+暂停）与舵机电压欠压（<4.6 V 暂停） |
| HTTP 路由 | `/boot/mode` 等 | `GET/POST /boot/mode` 在正常态可用，见 `docs/http.md`；恢复态不可达 |
| bench 集成 | 结果写 RTC + HTTP 读取 | 未纳入本实现；bench 改为静默采集 + 明文 burst（`b2f14f8`），独立解决 |

v3 的关键取舍：恢复态不再是"功能降级版正常态"，而是一个静止的最小系统。
它不初始化 LCD、舵机、SD、射频、传感器或音频，因此不会重现导致 USB 掉线的
电流尖峰与中断风暴。代价是恢复态没有 HTTP 入口——这与本模式的目标一致：
排查通道是 USB-Serial-JTAG（GDB / defmt），不是 Web。进入恢复态时 `crash_streak`
已清零，下一次复位默认回到 Normal；也可通过重新烧录或正常态的
`POST /boot/mode {"mode":"normal"}` 预先指定。

下文 v1 设计稿保留作参考与演进方向。

---

## 1. 问题陈述（根因链）

本次 pan/tilt 标定失败暴露的不是单个 bug，而是三层设计缺口叠加：

| 层 | 现象 | 根因 | 源码证据 |
|---|---|---|---|
| L1 硬件 | `esp_hal::init()` 关闭全部硬件 WDT | 库默认行为，项目未重新武装 | `esp-hal-1.0.0/src/lib.rs:700-706`：`swd.disable()` / `rwdt.disable()` / `Wdt<TIMG0>::disable()` |
| L2 软件 | 所谓"看门狗"只告警不复位 | `watchdog.rs` 的 `check_all()` 仅 `defmt::warn!` + 更新 `/tasks` 快照，无 reset 调用 | `src/watchdog.rs:195-222`；`main.rs:142` 注释 "software task only (no hardware TWDT)" |
| L3 停机 | panic 后 halt，设备永久失联 | `1f1f328`（12-20）把 `software_reset()` 改为 `loop { spin_loop() }`，理由是避免 boot-time panic 造成 reboot-loop | `main.rs:136-149`；`crash.rs:10-15` |

**关键因果**：L3 的改动切断了 `6d901f3` 建立的 OTA 自动回滚链路——`ota.rs:219-247` 的 `check_boot_image(flash, latch_pending())` 依赖"下次 boot"才回滚，而 halt 后不存在下次 boot。

**本次标定失败的直接原因**（与 L1-L3 不同源，但同类）：bench 是独立 binary，不加载 crash handler、不 spawn watchdog，扫描完成后刻意在 `loop { Timer::after(5s) }` 停机；同时舵机大电流导致 USB-Serial-JTAG 反复断连，而 bench 只有 defmt 一条输出路径。结果是设备既不可远程恢复，也拿不到标定数据。

---

## 2. 设计目标与非目标

### 2.1 目标

1. **G1 — 崩溃自恢复**：偶发崩溃（≤2 次连续）自动重启，不打断用户。
2. **G2 — 防 reboot-loop**：确定性崩溃（≥3 次连续）不再无限重启，自动进入开发者模式。
3. **G3 — 设备始终可达**：开发者模式下 HTTP 控制面可用，无需物理接触即可诊断、刷机、恢复。
4. **G4 — 根因可取证**：崩溃现场（panic 消息、文件、行号、复位原因）跨重启保留并可读取。
5. **G5 — 裸机兜底**：硬件 WDT 武装，软件任务死锁时仍能复位。

### 2.2 非目标

- 不修复具体崩溃 bug——本设计只提供恢复框架。
- 不引入云依赖、不改动 OTA 签名与分区布局。
- 不改变现有 Normal 模式的任务集与性能特征（30 FPS / 零掉帧）。
- 不把 bench 并入主固件 binary——保持独立 example，但改造其收尾行为。

---

## 3. 模式定义

| 模式 | 用途 | 任务集 | 典型入口 |
|---|---|---|---|
| `Normal` | 日常运行，完整功能 | 全量（现有 22 个 spawn） | 默认启动 |
| `Developer` | 崩溃恢复 / 诊断 / 刷机 / 标定 | 最小控制面（见 §6） | 连续崩溃 ≥3、显式请求、配置标志 |

**命名说明**：用户语境中的"恢复模式"与"开发者模式"合并为同一个 `Developer` 模式——恢复是进入方式，开发者是能力集合。避免两套模式带来额外的状态复杂度。

---

## 4. 状态机与触发规则

### 4.1 状态图

```mermaid
stateDiagram-v2
    [*] --> Boot: power-on / reset
    Boot --> Normal: crash_streak < 3
    Boot --> Developer: crash_streak >= 3<br/>或 requested_mode=dev

    Normal --> Normal: panic (streak += 1)<br/>→ software_reset
    Normal --> Developer: 第 3 次 panic 后 boot
    Normal --> Healthy: 稳定运行 >= T_health

    Healthy --> Normal: panic (streak 从 1 重记)
    Healthy --> Developer: POST /restart {"mode":"dev"}

    Developer --> Normal: POST /restart<br/>或 POST /boot/mode {"mode":"normal"}
    Developer --> Developer: 硬件 WDT 复位<br/>（任务极简，不预期发生）
```

### 4.2 崩溃计数公式

设连续崩溃次数为 `S`，健康确认窗口 `T_health = 30 s`，阈值 `N = 3`：

```
panic 发生:     S ← S + 1
启动判定:       mode = (S ≥ N) ? Developer : Normal
稳定运行 T_health: S ← 0     （由 health_task 调用）
进入 Developer: S ← 0        （避免 dev 模式自身成为崩溃源）
退出 Developer: S ← 0
```

- `S < T_health` 内的连续崩溃视为同一次故障序列；
- 超过 `T_health` 未崩溃即视为恢复，`S` 清零，偶发崩溃对用户无感（G1）；
- 3 次快速连续崩溃后进入 Developer，彻底停止重启（G2）。

### 4.3 触发条件清单

| 优先级 | 触发 | 来源 | 是否需要 auth | 依赖 SD |
|---|---|---|---|---|
| 1 | 连续崩溃 ≥3 | `boot_state` RTC 持久计数 | 否 | 否 |
| 2 | `POST /restart` body `{"mode":"dev"}` | HTTP | 是（复用 `/restart` 的 destructive gate） | 否 |
| 3 | `POST /boot/mode` body `{"mode":"developer"}` | HTTP | 是 | 否 |
| 4 | `/sd/STACKCHAN.RON` 的 `[boot] mode = "developer"` | 配置 | 否 | **是** |

> 条件 4 依赖 SD，仅作为补充；SD 故障时由条件 1/2 保障可达性。

---

## 5. 持久化数据结构

新增 `src/boot_state.rs`，独立于 `crash.rs` 的 384 字节 latch（后者有固定布局与 host 测试，不宜改动）。

```rust
// src/boot_state.rs
#[repr(C)]
struct BootState {
    magic: u32,             // 0xDEV0_0D01
    crash_streak: u32,      // 连续崩溃次数
    requested_mode: u8,     // 0=none, 1=developer, 2=normal
    reserved: [u8; 3],
    checksum: u32,          // sum-of-words XOR
}

#[esp_hal::ram(unstable(rtc_fast, persistent))]
static mut BOOT_STATE: BootState = BootState::EMPTY;

pub fn load() -> BootState;          // 校验 magic + checksum，失败返回 EMPTY
pub fn store(s: BootState);          // 原子写入 + 重算 checksum
pub fn note_panic();                 // crash_streak += 1，panic handler 调用
pub fn note_healthy();               // crash_streak = 0，health_task 调用
pub fn request(mode: RequestedMode); // 下次启动模式
pub fn clear_request();
```

**生命周期**：RTC fast RAM 的 `persistent` 模式跳过开机零初始化，跨 `software_reset` 保留；断电丢失（可接受——断电属于人工介入，不需要延续 dev 标志）。

---

## 6. 任务集矩阵（核心）

Developer 模式只保留"让设备可被诊断和刷机"的最小集合。**故意不启动高电流与高崩溃风险的外设**——这同时解决本次 bench 的 USB 断连问题。

| 任务 | Normal | Developer | 理由 |
|---|---|---|---|
| `net_runner_task` / `wifi_task` | ✅ | ✅ | G3 必需 |
| `http_worker` | ✅ | ✅（裁剪路由） | G3 必需 |
| `watchdog_task` + 硬件 WDT | ✅ | ✅ | G5 必需 |
| crash 诊断 / event_log | ✅ | ✅ | G4 必需 |
| `render_task` | ✅ | ❌ | 静态 "DEV MODE" 帧由 boot 直接绘制一次 |
| `head_task` | ✅ | ❌ | **避免舵机大电流拉低电压导致 USB 断连** |
| `sensor_hub_task` | ✅ | ❌ | 非诊断必需 |
| `audio` / `wake_word` | ✅ | ❌ | 非诊断必需，且为历史崩溃高发区 |
| `camera` / tracking | ✅ | ❌ | GC0308 热复位问题，恢复期不碰 |
| `ble_task` | ✅ | ❌ | 释放射频给 WiFi，减少干扰 |
| `esp_now` / `mdns` / `sntp` | ✅ | 按需 | mDNS 建议保留（`.local` 可达） |

**路由裁剪**：Developer 模式仅保留 `GET /health`、`/state`、`/tasks`、`/crash`、`/settings`、`/hardware/status`、`POST /crash/clear`、`/boot/mode`、`/restart`、`/firmware/*`。其余返回 `503 developer mode`。

---

## 7. 硬件看门狗集成

回答上一轮的"看门狗为什么不生效"——本设计给出真正的复位能力。

### 7.1 武装

```rust
// main.rs，esp_hal::init() 之后立即执行
let mut wdt = Wdt::<TIMG0<'static>>::new();
wdt.set_timeout(MwdtStage::Stage0, Duration::from_secs(10));
wdt.enable();
```

`esp-hal 1.0.0` 的 `Wdt<TG>` 提供 `new() / enable() / disable() / feed() / set_timeout()`（`src/timer/timg.rs:651-786`），无需 fork。

### 7.2 喂狗点

| 模式 | 喂狗者 | 周期 | 说明 |
|---|---|---|---|
| Normal | `watchdog_task` 末尾 | 5 s | 与现有 tick 同频，超时 10 s 留 2× 余量 |
| Developer | `http_worker` 每次请求 + watchdog_task | 5 s | 控制面活着即视为系统健康 |

### 7.3 与 panic 的交互

- `panic handler` **不再 halt**：写 latch → `boot_state::note_panic()` → `software_reset()`（G1）。
- 因 `S` 持久计数，第 3 次 panic 后自动进 Developer，不会无限重启（G2）。
- Developer 模式任务极简，`Wdt` 由 watchdog_task 稳定喂狗；若仍超时复位，`S` 已清零，重新进 Developer 而非 Normal，不会形成 loop。

### 7.4 与 OTA trial 的交互

Developer 模式**禁止**自动回滚判定：`check_boot_image` 收到的 `crashed_last_boot` 在 dev 模式下传 `false`，避免恢复期反复回滚刷掉镜像。OTA 回滚只在 Normal 模式保留。

---

## 8. 设备可达性保证（WiFi 凭据问题）

**这是本设计最关键的约束**：当前 WiFi 凭据只来自 `/sd/STACKCHAN.RON`（`main.rs:1804-1815`）。SD 挂载失败时走 `Config::default()`，SSID 为空 → 不尝试联网 → 设备网络不可达。若崩溃根因恰是 SD 故障，Developer 模式仍然失联。

### 8.1 短期方案（覆盖崩溃重启场景）

在 Normal 模式成功联网后，把 `Config.wifi` 镜像到 `boot_state`（RTC RAM）：

```rust
// 联网成功后
boot_state::cache_wifi(&cfg.wifi);  // 写入 RTC fast RAM 的扩展区
```

Developer 模式下若 SD 读取失败，从镜像凭据联网。断电后镜像丢失，但断电属人工介入场景。

### 8.2 长期方案（覆盖断电 + SD 故障）

把凭据镜像到 flash NVS（项目已依赖 `esp_storage::FlashStorage`，见 `ota.rs`），断电保留。作为独立后续项，不阻塞 v1。

### 8.3 兜底

若两种凭据都不可用，Developer 模式退化为 BLE provisioning（现有 BluFi 栈），由手机配网——但需先确认 `esp-rtos` 的 SoftAP 能力，当前代码未启用，列为开放问题。

---

## 9. HTTP 接口扩展

| 路由 | 方法 | 响应 | auth |
|---|---|---|---|
| `GET /boot/mode` | GET | `{"mode":"normal"|"developer","crash_streak":N,"uptime_s":T}` | 否 |
| `POST /boot/mode` | POST | body `{"mode":"developer"|"normal"}`，下次启动生效 | 是 |
| `POST /restart` | POST | 现有路由扩展可选 body `{"mode":"..."}` | 是（现有 destructive gate） |
| `GET /crash` | GET | 现有，Developer 模式下始终可用 | 否 |
| `POST /debug/panic` | POST | 仅 `debug-assertions` 构建可用，注入 panic 供验证 | 是 |

Dashboard（`web/src/`）在 `/boot/mode` 返回 `developer` 时显示醒目 banner，并置灰非诊断控件。

---

## 10. Bench 集成（解决本次标定失败）

bench 的失败根因是"边扫边打日志"受 USB 断连影响。改造方案：

1. **结果落盘**：每次 `run_step` 的 `cmd/raw/actual/delta` 写入新的 `boot_state` 区域（RTC RAM），12 步全部完成后标记 `bench_result_pending = true`。
2. **完成后复位**：将 `loop { Timer::after(5s) }` 改为 `software_reset()`——舵机已归中，USB 断连不再影响结果。
3. **主固件暴露**：Normal boot 检测到 `bench_result_pending`，写入 `/sd/BENCH.LOG` 并清标志；`GET /bench/result` 返回结果。
4. **工具链**：`bench-trim --input /tmp/scfmr.log` 改为 `--http http://192.168.1.11/bench/result`，彻底绕开 defmt 捕获。

这样标定不再依赖 USB 日志完整性，设备也不会停在 bench halt 状态。

---

## 11. 改动清单（按文件）

| 文件 | 改动 | 规模 |
|---|---|---|
| `src/boot_state.rs` | **新增**：RTC 持久状态、崩溃计数、模式请求、WiFi 镜像、bench 结果区 | 中 |
| `src/lib.rs` | re-export `boot_state` | 小 |
| `src/main.rs` | panic handler 改回 reset；boot 早期模式判定；条件化 spawn；WDT 武装；health_task | 大 |
| `src/watchdog.rs` | 增加 `feed_wdt()`；dev 模式快照标记 | 小 |
| `src/crash.rs` | `render_log_entry` 的 `reset_reason` 改为读取 `esp_hal::system::reset_reason()` | 小 |
| `src/net/http.rs` | 新增 3 条路由；`/restart` 扩展 body；dev 模式路由裁剪；`/debug/panic` | 中 |
| `src/net/respond.rs` | `boot_mode_body()` / `bench_result_body()` | 小 |
| `web/src/` | Developer banner + 模式控件 | 中 |
| `examples/bench.rs` | 结果写 RTC RAM + 完成复位 | 中 |
| `tools/bench-trim/` | 增加 HTTP 输入模式 | 小 |
| `docs/http.md` | 路由文档 | 小 |

---

## 12. 分阶段实施

| 阶段 | 内容 | 可独立验证 | 风险 |
|---|---|---|---|
| **P0** | `boot_state` + panic 改回 reset + 崩溃计数 | 注入 3 次 panic，观察第 4 次 boot 进 dev | 中（改 panic handler） |
| **P1** | Developer 模式任务裁剪 + WDT 武装 | `POST /restart {"mode":"dev"}` 后 HTTP 可达、舵机不动 | 中 |
| **P2** | WiFi 凭据 RTC 镜像 | 拔 SD 后崩溃重启，dev 模式仍可 HTTP 访问 | 中 |
| **P3** | Bench 改造 + HTTP 结果读取 | 完整跑一次 pan/tilt 标定，无 USB 依赖 | 低 |
| **P4** | Dashboard banner + 文档 | UI 冒烟 | 低 |

每阶段单独提交、上板验证后再进入下一阶段。P0+P1 是核心，P2-P4 可并行或延后。

---

## 13. 验证计划

| 用例 | 操作 | 期望 |
|---|---|---|
| V1 偶发崩溃自恢复 | `POST /debug/panic` 一次 | 自动重启，Normal 模式，`crash_streak=0`（30 s 后） |
| V2 连续崩溃进 dev | 连续 3 次 `POST /debug/panic`（每次 <30 s） | 第 4 次 boot 进 Developer，HTTP 200，`GET /boot/mode` 显示 `developer` |
| V3 dev 模式可达 | dev 模式下 `curl /health`、`/crash`、`/tasks` | 全部 200，无 crash |
| V4 dev 模式无高电流 | dev 模式观察舵机 | 无动作，USB 不重枚举 |
| V5 退出 dev | `POST /restart` | 回 Normal，任务全量启动 |
| V6 WDT 兜底 | 人为阻塞 watchdog_task | 10 s 内硬件复位，crash latch 记录 |
| V7 SD 故障可达 | 拔 SD → 触发崩溃 → dev 模式 | 从 RTC 镜像凭据联网，HTTP 200 |
| V8 bench 无 USB 依赖 | 跑 bench → 自动复位 → `GET /bench/result` | 12 行完整结果，`bench-trim` 输出建议值 |

---

## 14. 风险与开放问题

| # | 风险 / 问题 | 影响 | 缓解 / 待确认 |
|---|---|---|---|
| R1 | WiFi 凭据镜像引入敏感信息到 RTC RAM | 物理访问可读取 | 与现有 SD 明文存储风险同级；可接受 |
| R2 | panic handler 恢复 reset 后，若 boot-time 确定性 panic，仍会重启 3 次 | 3 次重启窗口 | 可接受（有上限）；`1f1f328` 的顾虑被计数机制解决 |
| R3 | 硬件 WDT 与 OTA trial 窗口冲突 | 误回滚 | dev 模式禁用自动回滚（§7.4） |
| R4 | `esp-rtos` SoftAP 能力未确认 | 兜底方案不可用 | 需查 `esp-rtos` 源码；v1 不依赖 |
| R5 | Developer 模式 dashboard  embedding 体积 | 编译产物增大 | 复用现有 `web/dist`，仅加 banner |
| R6 | bench 结果写入 RTC RAM 空间 | 384B latch + boot_state 可能不足 | 需测算：12 行 × ~32B ≈ 384B，可能需独立区域 |

---

## 15. 结论

本设计把"崩溃后不失联"从现在的**三重失效**（WDT 关闭 + 软件看门狗不复位 + panic halt）转换为**分层恢复**：偶发崩溃快速自愈，确定性崩溃进最小控制面模式，硬件 WDT 兜底，WiFi 凭据脱离 SD 单点依赖。同时把本次标定失败的 bench halt 问题一并纳入，用结果持久化 + 自动复位替代 USB 日志依赖。

核心改动集中在 `boot_state.rs`（新）与 `main.rs`（启动分支），其余为接口与工具链适配。建议按 P0→P1 先落地核心，经验证后再推进 P2-P4。
