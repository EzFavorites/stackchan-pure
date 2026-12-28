# 内部 RAM 预算与分层规则

> 状态：**2026-12-24 首版**。基线 commit `b463363`。
> 本文件定义内部 DRAM 的分层规则、预算上限与构建期守卫，是新增/调整组件时必须遵守的内存契约。纯 C 固件，不引用 Rust 作为依据。

## 0. 为什么要有预算

ESP32-S3 只有 512 KiB 内部 SRAM（部分被 cache/外设/ROM 占用）。实测基线（b463363，boot 日志）中：

| 阶段 | internal free | spiram free |
|---|---|---|
| `mem[start]` | 189 KiB | 8007 KiB |
| `mem[avatar+camera]` | 140 KiB | 7851 KiB |
| `mem[ble]` | 79 KiB | 6960 KiB |
| `mem[boot complete]` | **2 KiB** | 6925 KiB |

`boot complete` 内部只剩 2 KiB：HTTP80 起不来（`ESP_ERR_HTTPD_TASK`，10 KiB 任务栈分配失败），级联到 MCP 路由注册失败、web-guard 不启动、mdns `announce send failed (12)`（ENOMEM）。设备虽能启动，但控制面失效，违反 `RELIABILITY.md` 的「设备不失联」基础约束。

**目标**：boot complete 后内部 free ≥ 32 KiB，且 GET `/health` 可达、mdns 能发包。

## 1. 地址与段划分

- 内部 DRAM：`.dram0.data`（0x3fca5200 起，当前 0x7f58 = 31.8 KiB）+ `.dram0.bss`（0x3fcad158 起，当前 0x54c8 = 21.2 KiB）→ 当前静态内部合计 **53.0 KiB**（6.2u 基线 55.5 KiB，见 §6 口径说明）。
- 注意 `.dram0` 内也含 `.rodata.*`（基线 ≈5.0 KiB）与 BT/WiFi 预编译库（map 中经 `EXCLUDE_FILE` 排除，named 行求和偏小，**必须以段头行求和为准**）。
- PSRAM：`.ext_ram.bss` 0x3c230000 起（基线 0x23798 = 145 KiB）；`.ext_ram.dummy` 0x3c000020（0x22ffe0，占位不实际占用）。
- 静态内部总量**以 link-map 段头行求和为唯一权威口径**（`.dram0.data` + `.dram0.bss`），nm 的 in-DRAM B/D 符号和仅作交叉参考（会漏 `.rodata` 与预编译库静态，当前 ≈42.9 KiB vs 段头 53.0 KiB）。

## 2. 分层规则（新增/修改组件必须遵守）

| 层级 | 允许存放 | 禁止 |
|---|---|---|
| 内部 DRAM | DMA/ISR 缓冲、spinlock/mutex/queue 句柄、任务 TCB+栈（默认）、WiFi/BT controller、关键控制面 | — |
| 内部（尽量小） | 热路径小缓冲（<2 KiB） | 大块只读/常量数据 |
| PSRAM（`EXT_RAM_BSS_ATTR`） | ≥2–4 KiB 非 DMA 缓冲、大静态表 | **绝不内嵌 `portMUX`/semaphore/queue/atomic**（wake ring_lock 事故，commit `ba21e83`） |
| PSRAM（`task_caps=MALLOC_CAP_SPIRAM\|MALLOC_CAP_8BIT`） | 仅确认无 flash cache-off 冲突的任务栈（见 §5 风险） | 会写 FATFS/SD 的任务（flash 写路径会 `spi_flash_disable_interrupts_caches_and_other_cpu()`） |

补充：
- 队列项只存指针 + 长度，不复制整块数据。
- ≥4 KiB 的静态符号必须位于 `.ext_ram.bss`，守卫强制检查。
- 任务栈默认在内部；合计 ≤80 KiB（按 `/tasks` high-water 裁剪，不靠猜测）。

## 3. 预算上限

| 指标 | 上限 | 违反动作 |
|---|---|---|
| 静态内部 `.data+.bss` | **≤56 KiB**（WARN ≥52 KiB；口径 = link-map 段头行求和，见 §6） | 超 56 KiB：`check_mem_budget.py` fail；≥52 KiB：守卫 WARN（构建守卫） |
| boot complete 内部 free | **≥32 KiB** | 启动日志 WARN + `app_health_record(APP_EVENT_WARN, …)` |
| 运行期内部 free | **<16 KiB** | WARN + event |
| 单静态符号 ≥4096 B | 必须 `.ext_ram.bss`；例外须登记进 `check_mem_budget.py` 的 `INTERNAL_BIG_ALLOWLIST` 并写明理由（当前：`band$0` = `esp_lcd_panel_draw_bitmap` 的 DMA 源；`sigmoid_table_5_8` = esp-sr 预编译库常量，本仓库不可重注解） | 守卫 fail |

## 4. 初始化顺序与门槛

顺序原则：`rescue > wifi/settings > 关键控制面（HTTP80/MCP/console/time/mdns）> 必需外设（audio/display/avatar/head/sensors）> 可选重组件（camera/wake/espnow/ble/desktop）`。

- 可选重组件各自按 `heap_caps_get_free_size(MALLOC_CAP_INTERNAL)` 门槛 gated：低于预留（默认 **24 KiB**，集中宏 `MEM_RESERVE_KIB`；BLE 例外为 **56 KiB**，宏 `MEM_RESERVE_KIB_BLE`——esp32 BT controller 的 `emi` 内部块在 39 KiB 空闲时实测 `BLE_INIT: Malloc failed` → assert emi.c 164 → WDT 复位，因此 BLE 用更高的专用门槛，避免低内存时拖垮整机；BLE 保持在 wake_word 之后，WakeNet 自身需要大块内部 RAM，先起 BLE 会饿死唤醒路径）则 skip，打 `ESP_LOGW` + `app_health_record(APP_EVENT_WARN, …)`。可选组件（camera/wake/espnow/ble/desktop）没有自己的 health beat 通道，skip 时**不** disable channel；只有带 beat 的组件（audio/head/input/avatar/mdns/time）init 失败才 `app_health_disable_channel(对应通道)`。
- 可选组件失败**绝不能**拖垮 HTTP 80；控制面必须先于它们启动。
- 每个可选组件前打印 `log_internal_heap("<name>")`。

## 5. 已知风险：PSRAM 栈与 flash cache-off

`httpd_config_t.task_caps`（IDF 5.5.4 原生字段，`httpd_main.c:531` → `xTaskCreatePinnedToCoreWithCaps`）可把 httpd 任务栈放 PSRAM。**但** `app_web` 的 `/settings`、`/crash`、`/restart` 等路由写 FATFS/SD，flash 写路径调用 `spi_flash_disable_interrupts_caches_and_other_cpu()`（`spi_flash_os_func_app.c:75`）——cache 关闭期间 PSRAM 不可访问。**因此：默认不把 httpd/控制面栈放 PSRAM；只有确认该任务不触发 flash cache-off 时才用 `task_caps`。** 本文件落地的方案是「顺序重排 + 门槛 gating」保证 HTTP80 起得来，不依赖 PSRAM 栈。

### 5.1 BT/MSYS 归属核实结论（map 实证，2026-12-24 build）

当前 `sdkconfig` 为 `CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y`。`build/stackchan-pure.map` 逐行统计 `esp-idf/bt/*`（`libbt.a` + `libbtdm_app.a`）最终落位：

- **PSRAM `.ext_ram`：≈19.8 KiB**（`0x3c18..`/`0x3c19..` = `.ext_ram.data`，`0x3c25..` = `.ext_ram.bss`，含 MSYS/HCI/ble_hs 池）。
- **内部 `.dram0`：仅 ≈180 B**（`0x3fcaa…` 的少量 host `.data` 常量）。

**结论：不必裁 BT 静态。** 调小 MSYS/池子只省 PSRAM，不省内部 DRAM。boot 日志里 `ble` 点内部 free 的大降量（6.2u 基线 140→79 KiB）不是 libbt 静态（只有 0.2 KiB），而是**运行期**：controller 创建的 TCB+栈（默认内部 DRAM）+ 队列 + 内部池分配。若设备实测内部 free 仍不足，裁的是**任务栈**（`/tasks` HWM）而不是 BT 静态符号。

### 5.2 WiFi TX 修复：sdkconfig 选项与 IDF 补丁必须成对

`CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y`（commit `2372aeb`）与 `patches/esp_wifi-5.5.4-wifi_netif-tx.patch`（commit `0f3d112`，强制 `esp_wifi_internal_tx` 走拷贝路径）**必须成对改动，禁止单独变更**：

- 只开前者：WiFi MAC DMA 被指到 PSRAM pbuf，相机流下掉线（reason 2/205）。
- 只去后者：mdns 流式发送回归 ENOMEM（`tx_by_ref` 路径不再拷贝）。
- 任何 sdkconfig.defaults / IDF base-image 变更必须同时重算 `tools/apply_idf_patches.sh` 的 `PRISTINE_MD5`/`PATCHED_MD5`，并保留此成对关系。


## 6. 构建期守卫
`tools/check_mem_budget.py`（host 端 python3，由 `build.sh` 在 `build` 成功后调用）：

1. 读 `build/stackchan-pure.map` 的 `.dram0.data`/`.dram0.bss`/`.ext_ram.bss` 段头行（读实际地址，勿硬编码）→ **静态内部总量以段头行求和为准**（`.dram0.data + .dram0.bss`；含 `.rodata` 与预编译库静态，nm 命名行会漏，故不作为口径）。当前值 53.0 KiB。
2. 该段头总和 `>56 KiB` fail；`≥52 KiB` 打 WARN（不 fail，提醒已近上限）。
3. 同时用 `nm --print-size` 列出窗口内 B/D 符号作为参考（当前符号和 ≈42.9 KiB）。
4. 窗口内 ≥4096 B 的符号，若不在 `INTERNAL_BIG_ALLOWLIST`（DMA 源缓冲白名单，默认仅 `band$0`）→ fail；白名单新增须写明理由。
5. 打印可读表格（段、符号、大小、类型、判定）。

## 7. 新增功能 checklist

新增任何组件/缓冲/任务时逐项确认：

- [ ] 静态缓冲：≥2–4 KiB 非 DMA → `EXT_RAM_BSS_ATTR`；≥4 KiB 必须 `.ext_ram.bss`。
- [ ] 结构体内嵌锁/队列/atomic → 禁止 `EXT_RAM_BSS_ATTR`。
- [ ] 任务栈：默认内部；合计 ≤80 KiB；先看 `/tasks` high-water 再裁。
- [ ] 可选组件：加 `log_internal_heap` + 内部堆门槛（`MEM_RESERVE_KIB`）+ skip 时 WARN/event（有 beat 通道的再 disable_channel）。
- [ ] 初始化顺序：不早于控制面；不拖垮 HTTP80。
- [ ] 跑 `./build.sh build`（守卫过）+ `./tests/run_host_tests.sh`。
