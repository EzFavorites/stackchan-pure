# 可靠性基础：设备不失联设计（先于功能叠加）

本轮把“设备无论如何都不能失联”作为基础约束落地，而非继续叠加功能。核心原则：

1. **任一非关键子系统失败/卡死，都不能把设备从网络上带走**
2. **任何任务卡死都有上限：分级看门狗 + 受控复位 + 复位后仍可达**
3. **控制面（HTTP）自身可被探测和自愈；主服务卡死时仍有救援通道**

---

## 1. 启动顺序（可达性优先）

`main/app_main.c`：

```
app_boot_init()            读取复位原因/崩溃锁存，决定 Normal/Recovery，armed RWDT
nvs / netif / event loop
app_health_init()          纯内存，无硬件依赖
app_boot_set_pre_reset_hook() + app_boot_start_supervisor()
                           supervisor 立即开始喂 RWDT（任务 stale 检查在 boot 完成前不启用）
app_rescue_start()         救援 HTTP：Recovery 用 80；Normal 用 8081（独立高优先级任务）
app_settings_init()        读取 SD 配置（token / wifi / mDNS）；失败不致命
WiFi connect + net_watch  尽早入网；net_watch 常驻
--- 若 Recovery：进入 app_boot_run_recovery()（救援 80 + WiFi 在线）---
bsp_i2c / power / spi / py32 / audio  全部非致命（失败仅告警）
app_head / face / sensors / avatar / core / input / web / console / time / mdns 全部非致命
app_web_start_guard()      主 HTTP 自检守护
app_boot_mark_boot_complete()
```

要点：
- 即使音频、屏幕、舵机、传感器初始化失败或卡死，WiFi + 救援 HTTP 已经在线；
- 若 `app_main` 在 boot 阶段卡死，supervisor 45 s 未见到 `boot_complete` 即受控复位（期间 RWDT 兜底）；
- 所有 `ESP_ERROR_CHECK` 仅保留在 NVS/LWIP/health 这些“没有它们就无法提供控制面”的步骤。

## 2. 永不静默失联的恢复链

| 层级 | 触发 | 动作 | 结果 |
|---|---|---|---|
| 任务卡死 | 健康通道 2 s 窗口低于下限 | `app_boot_fault_restart()`：记录 fault → 释放舵机力矩 → 受控复位 | 计入 crash streak |
| 主 HTTP 卡死 | `web_guard` 每 4 s 请求自身 `GET /health`，连续 3 次失败（~17 s） | 同上，fault=WEB_STALE | 计入 crash streak；期间 8081 救援口仍可用 |
| 超级任务卡死 | supervisor 停止喂 RWDT | RTC 域硬件看门狗 10 s 强制 `RESET_SYSTEM` | 保留 RTC 崩溃状态 |
| 任意 panic | panic handler（已移入 IRAM）写 RTC 锁存 | 立即重启；RWDT 兜底 panic 打印卡死 | 重启后 `/crash`、`/sd/CRASH.LOG` 可查 |
| 连续 3 次故障 | crash streak ≥ 3 | 进入 Recovery：**WiFi + 救援 HTTP 80 保持在线**，舵机/音频/屏幕不启动 | 60 s 冷却后自动重启回 normal（自动进入时） |
| 单任务死锁 | 各业务任务心跳缺失 | 见第一行 | 同上 |
| 外设缺失 | 无 IMU/LTR/舵机/mDNS 空主机名 | `app_health_disable_channel()` 豁免对应通道 | 不会因硬件缺失反复复位 |
| 栈将耗尽 | 每 10 s 查各任务 `uxTaskGetStackHighWaterMark`，余量 <512 B | 记 WARN 日志 + `/events` 告警 | 在所有任务栈溢出前预警 |
| WiFi 断开 | `net_watch` 每 2 s 检查 IP 链路 | 离线 ≥8 s 强制 Stop/Start Station，之后每 10 s 重试；离线 120 s 受控重启 | 不再受上游 300 s 扫描退避影响 |
| 启动/设置阶段长阻塞 | supervisor 启动即喂狗；settings 锁等待有界（20/100 ms） | 不会把 httpd/救援口拖死 | — |

受控复位统一走 `app_boot_fault_restart(code, why)`，保证每次复位前都执行安全停机钩子（释放舵机力矩）。

## 3. 控制面隔离

- **主 HTTP（80）**：`recv/send` 超时 3 s；请求体读取总超时 10 s（408）；OTA 上传总超时 120 s（408）；
  `/state/ws` 最多 3 条并发流；OTA 进行中期间 `web_guard` 暂停探测，避免误复位。
- **救援 HTTP（8081；Recovery 为 80）**：独立 httpd 实例、优先级 6、仅 6 条路由：
  - `GET /health`（模式/复位原因/streak/fault/uptime/heap/IP/版本）
  - `GET /boot/mode`、`GET /tasks`（含每任务栈余量 `task_stacks`）、`GET /crash`
  - `POST /restart`（与主站相同的 always-auth：必须配置并携带 Bearer token）
- 主站卡死时，用户/运维仍可从 8081 观察 `/tasks` 判断哪个通道/任务异常。

## 4. 健康通道扩展

新增任务级心跳通道（任务循环存活，而不是“业务成功”）：
`avatar`（min 8/2s）、`input`（20/2s）、`time`（2/2s）、`mdns`（1/2s）。
原有 `imu/ambient/power/head` 改为**到达轮询时刻即记心跳**，I/O 失败不再伪装成任务死亡；
硬件确实不存在时通过 `app_health_disable_channel()` 永久豁免，避免复位循环。
`/tasks` 新增 `task_stacks` 字段（各任务剩余栈字节数）。

## 5. 本轮顺带修掉的阻塞/失联隐患

- 触摸/按键/IR 读取失败日志限速到 5 s 一次（原先每 16 ms 一条日志，会压垮串口/任务）；
- `app_settings_apply_audio()` 不再 `ESP_ERROR_CHECK`（音频初始化失败不会 abort）；
- token 读取不再在 httpd 上做 1.4 KiB 栈分配 + 无限等 settings 锁（`app_settings_current_token`，≤100 ms）；
- `brownout` 复位计入 crash streak，并触发 OTA trial 回滚判定；
- 关键任务栈增大：`reminders` / `chime` / `ota_trial` 3072 → 4096。

## 6. 待设备验证（需重新烧录）

> 当前设备的 USB-Serial-JTAG 仍处于之前被拉挂的状态（`espflash` 无法连接），
> 需拔插 USB 线或断电重启后烧录 `build/stackchan-pure.bin`（0x1ae8e0）。
> **2026-12-24 更新：当前无验收环境，以下设备端验证统一延后；代码按版本独立提交，
> 后续验证发现问题时可按提交回退定位。**

验收项：
1. `curl http://<ip>:8081/health` → `mode=normal`、`boot_complete=true`；`/tasks` 含 `avatar/input/time/mdns` 与 `task_stacks`。
2. `curl http://<ip>/health` 正常；`app_sup` 日志出现 `watchdog supervisor ... RWDT 10000 ms backstop`。
3. 拔掉 AP（或用手机热点模拟断网）→ 设备日志 `net-watch: link lost` → `forcing station restart`；
   热点恢复后 15 s 内自动重连；全程不重启。
4. 控制台 `wedge <task>`（如 `wedge app_avatar`）→ 2~4 s 内 `task(s) stale [...]` → 受控复位，
   重启后 `/crash` 可见且 `crash_streak=1`（`/health`、`/boot/mode` 同报）。
5. `POST /boot/mode` 进入 recovery 后重启 → 80 端口出现救援页（`/health` 显示 `mode=recovery`），WiFi 仍在线；
   自动 recovery 60 s 后自动回 normal。
6. 在设备上 `POST /firmware/update` 传大文件/慢客户端 → 主站阻塞期间 8081 `/health` 仍 200；
   超时返回 408 而非永久卡住。

## 舵机静音开关（behavior.servo_enabled）

- 持久化在 `/sd/STACKCHAN.RON` 的 `behavior.servo_enabled`（默认 `false`，owner 硬规则：
  舵机默认禁用，不允许任何默认/自动路径开启；fresh RON 或缺字段均保持关闭，
  显式 `servo_enabled: true` 仍会开启）。
- Web「开关 / Flags」页新增 **舵机运动 / Servo motion**，走 `POST /behavior`
  `{"field":"servo_enabled","value":false}`，返回 `reboot_required:false`（立即生效）；
  也可用 MCP `set_behavior_flag` 或 `PUT /settings` 的 `behavior.servo_enabled`。
- 关闭后：舵机任务立即释放力矩并丢弃一切 `look-at / motion / dance` 目标，
  控制接口仍返回 204 但不会驱动舵机；舵机保持无力矩、不产生任何运动目标/时间/速度
  写入。
- **只关控制与力矩，位置保持可读**（owner 2026-12-28）：关闭状态下 PY32 舵机电源轨
  **保持上电**、SCSCL 总线保持初始化，head 任务以 1 Hz 只读 `PRESENT_POSITION_L`
  刷新 `head_actual`（`GET /state` 返回真实角度，非 null）。
- 关闭状态下重新上电：`app_main` 在 settings 之后仍上轨电，`app_head_init()`
  以**只读**方式初始化 `bsp_servo_init()`（不使能力矩），随后 head 任务保持
  torque off + 1 Hz 只读；不发任何运动目标/anchor 帧。
- 运行中重新打开：任务先回读编码器 → 写回该位姿 → 再使能力矩
  （`bsp_servo_anchor_at_boot()`），然后才恢复正常控制——不会一使能就窜动。
- 关闭状态下 sleep/wake 不会重新使能力矩（`app_head_set_torque(true)` 被开关拦截）。
- fail-safe 保持不变：settings 不可读（SD 缺失 / init 失败）时仍保持轨电 OFF、
  总线不初始化、不发任何帧（此时 `head_actual` 为 null）。
