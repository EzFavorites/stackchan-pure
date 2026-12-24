# 架构评审汇总 — 三方独立评审

- **评审对象**：`firmware-c/docs/ARCHITECTURE.md`、`REVIEW-REQUEST.md`
- **评审方式**：三个独立子 agent，分别负责嵌入式技术 / 上游移植与构建 / Web 契约与验收
- **汇总日期**：2026-12-22
- **汇总人**：吴八哥（实现方）

---

## 0. 三方结论

| 评审方 | 结论 | 核心理由 |
|---|---|---|
| 嵌入式技术评审 | **不通过** | AW88298 复位链遗漏、IDF 版本不一致、单调度任务与阻塞播放冲突 |
| 移植与构建评审 | **阻塞**（构建部分经复核为误判，见 F5） | Docker「不可用」判断有误、草稿骨架编不过、Web 嵌入方案缺失 |
| Web 契约与验收评审 | **有条件通过** | SSE 全字段、204 空实现误导、音频判据需量化 |

**实现方裁决**：架构方向（复用 `esp_codec_dev` + 分层 + 契约冻结）**成立**，但现稿在**硬件初始化链、任务模型、构建脚本**三处有结构性缺陷，须先修正再开工。综合结论：**有条件通过**，条件见第 4 节。

> **构建环境复核更正（2026-12-22 21:18）**：Docker 实际可用。本机是 **Kiri.app**（不是已卸载的 OrbStack）提供引擎，路径
> `/Applications/Kiri.app/Contents/Resources/bin/docker`，Engine 28.0.0 / Client 29.9.2，`espressif/idf:v5.5.4` 镜像已在本地
> （8.56 GB），`docker run --rm espressif/idf:v5.5.4 idf.py --version` 实测输出 **ESP-IDF v5.5.4**，aarch64 正常。
> 原评审只查了失效的 OrbStack 软链，漏查 Kiri，故「Docker 不可用」为**误判**。决策点 4 不再需要「改用本机 IDF」的豁免。

---

## 1. 三方一致的关键发现（必须修正）

### F1. AW88298 硬件复位链遗漏 —— P0 必然无声

已核对源码（`m5stack_core_s3.cc:68-74`）：xiaozhi 中 `aw88298_cfg.reset_pin = GPIO_NUM_NC`，功放复位完全依赖 **AW9523 P0_2**：

```
WriteReg(0x02, 0b00000011);  // 拉低
vTaskDelay(10 ms);
WriteReg(0x02, 0b00000111);  // 拉高
vTaskDelay(50 ms);
```

架构稿把 AW9523 放在 P1，自查 #3 的初始化顺序也无此步。**P0 必须纳入**：AW9523 初始化（`m5stack_core_s3.cc:58-66`）+ `ResetAw88298()`，且必须在 `esp_codec_dev_open()` 之前。

### F2. 自查 #1 找错文件 —— 电源初始化依据不成立

已核对：`axp2101.cc` 只有温度 ADC / 电量 / PowerOff，**没有 rail 使能**。真正的电源与 IO 初始化在 `m5stack_core_s3.cc:23-34`（Pmic 写 0x90/0x99/0x97/0x69/0x30/0x94/0x95）和 `:58-66`（AW9523 配置 0x02–0x13）。修正为：照抄这两段的最小可用版本，而非 `axp2101.cc`。

### F3. 单调度任务与阻塞式播放冲突 —— 分层铁律需细化

`esp_codec_dev_write` 底层走 `i2s_channel_write`，**阻塞**。若播放跑在 `app_core` 单一调度任务，整段播放期间任务被独占，`/mute`、`/volume` 全部排队，与「新请求取消旧请求」矛盾。

**修正**：`app_core` 保留为命令串行化入口；**播放移到独立音频任务**，取消用块边界退出标志 + 5–10 ms 淡出，不打断 DMA、不动 channel enable。

### F4. 音频判据不可操作 —— 需量化并防过度试播

「10 次清晰」改为四层判据，不依赖电脑外录：
- 固定探针音：24 kHz/16-bit PCM16 1 kHz 正弦 0.5 s（峰值 -6 dBFS），与 `greeting/en` 各播 10 次，音量 50%、mute=false，间隔 ≥ 素材时长 +200 ms；
- 设备端指标：`samples_written` 严格等于 PCM 字节数/2、`codec_write_failures=0`、`cancel_count` 与实际一致、`last_play_ms≈素材时长(±10%)`；
- 连点测试：3 次 100 ms 间隔连发 `/speak`，验证仅最后一次完整播放、无残留；
- 用户听感：固定音量/距离，10+10 次无咔哒/爆音/金属撕裂/音调漂移。任一异常立即停止并留日志。

### F5. 构建脚本与骨架错误（Docker 环境本身已可用）

- ~~本机 `docker` 软链失效~~ **已更正**：Docker 由 Kiri.app 提供且 `espressif/idf:v5.5.4` 镜像实测可运行（见开头复核说明）。但 **PATH 里没有 `docker` 命令**，只有 `/Applications/Kiri.app/Contents/Resources/bin/docker`；`build.sh` 需写死或探测该路径，否则直接调用会 `command not found`。
- 草稿骨架确定性错误：`main/CMakeLists.txt` 引用不存在的 `app_main.c`、`REQUIRES app_audio app_web app_head app_face`；`bsp_cores3/CMakeLists.txt` 引用不存在的 `bsp_power.c`/`bsp_audio.c`。
- `build.sh` 用 `-i -t` 强制 TTY；未挂载 `../web/dist`；无 `gen_web_asset.py`；无串口透传。
- `partitions.csv` 首行带 BOM；`Dockerfile` 无 COPY 且不 `set-target`，`docker build` 通过 ≠ 固件编过。
- 组件缓存为空，首次构建需联网拉 `esp_codec_dev ~1.6.2` 与 `espressif/cjson ^1.7.19`。

---

## 2. 分歧项与裁决

| 争议 | 技术评审 | 移植评审 | 裁决 |
|---|---|---|---|
| **IDF 版本** | 致命：xiaozhi 要求 `>=6.0.1`，草稿锁 5.5.4 | 可裁切：仅摘 4 个音频文件时 API 兼容 5.5.4 | **采纳移植评审**。不整体引入上游 manifest；锁定 IDF 5.5.4 + 裁切拷贝 + `esp_codec_dev ~1.6.2`。IDF6 专属分支（`audio_codec.h:21-25`）在裁切时剔除。P0 首日编译实测确认。 |
| **AXP2101 定位** | 高：必须纳入 P0（但引错文件） | 高：必须搬 `m5stack_core_s3.cc` 两段 | 一致，按 F1/F2 修正后纳入 P0。 |
| **P0 是否可开工** | 不通过 | 阻塞 | 与验收评审的「有条件通过」合并为**有条件通过**：先满足第 4 节条件。 |
| **204 空实现** | 未评 | 未评 | 验收评审：改 **501 + 纯文本**，`auth.ts:43-46` 对非 2xx 抛错，前端零改动即得到明确失败提示。采纳。 |

---

## 3. Web 契约补充（P0 必须满足）

- **SSE 必须输出完整 `AvatarSnapshot`**：`store.ts:96-100` 无校验直接 `JSON.parse`，`pushSample` 无条件解引用 `battery.percent`、`audio.volume_pct`、`head_pose.pan_deg/tilt_deg`；缺字段会静默吞错、历史曲线永久空白。P0 合法默认值见验收评审 S0-1。
- `GET /settings` 返回 **503**（`Settings.tsx:22` 有专门提示；返 200 空 JSON 会抛未捕获异常）。
- `GET /crash` 返回 **404/503**（200 会渲染空红框）。
- `/sensors` 若实现则 `audio_rms` 必填（`.toFixed(4)`）；`/tasks`、`/events` 可 404。
- 鉴权：写路由 `Bearer`，SSE/读路由无鉴权（`EventSource` 不能带自定义头）；`GET /settings/backup` 例外需鉴权。
- 素材缺口：前端 9 phrase × 2 locale，本地仅 6 个 PCM；其余组合返 400/404 并列可用项。

---

## 4. 修正后的 P0 签核条件

1. **硬件链**：AW9523 初始化 + `ResetAw88298()` + Pmic 音频 rail 初始化纳入 P0，按 `m5stack_core_s3.cc` 正确文件搬，顺序在 codec open 之前。
2. **任务模型**：播放改独立音频任务；取消用块边界标志 + 淡出，不打断 DMA。
3. **构建**：Docker 已可用（Kiri 引擎，无需额外批准）；修正 CMakeLists、`build.sh`（探测 Kiri docker 路径、去 `-i -t`、挂 `web/dist`、串口透传）、`partitions.csv` BOM；新增 `tools/gen_web_asset.py`。
4. **判据**：F5 四层量化判据 + Web 契约第 3 节。
5. **决策点 3 修正**：204 → 501。
6. **codec 顺序写死**：`i2s_new_channel → std TX init → tdm RX init → channel enable → codec_if new → esp_codec_dev_new → open → set_vol`，并锁定 `I2S_MCLK_MULTIPLE_256`。

---

## 5. 六个决策点 — 三方独立建议汇总

| # | 实现方建议 | 三方独立建议 | 裁决 |
|---|---|---|---|
| 1 | 接受 | 技术评审未反对；验收评审同意 | **同意** |
| 2 | 接受 | 技术评审同意并写死；验收评审同意 | **同意并写死** |
| 3 | 接受 | 验收评审：**修改**（204→501） | **修改** |
| 4 | 接受 | 验收评审：有条件同意（锁版本+commit，Docker 作最终回归） | **同意（Docker 已可用，豁免取消）**：统一用镜像 `espressif/idf:v5.5.4` 构建，不再依赖本机 IDF |
| 5 | 接受 | 验收评审同意（防 Rust/C 混刷） | **同意** |
| 6 | 接受 | 三方同意并补充（F1/F2/F4 + SSE 全字段） | **同意并补充** |

---

## 6. 签核

- [ ] 按第 4 节条件修正后进入 P0 窄开工
- [ ] 需进一步修改，修改项：______________________
- [ ] 暂不开工

签核人：____________　日期：____________
