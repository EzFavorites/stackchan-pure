# 设备操作手册（唯一入口）

本手册是**对设备动手**的唯一入口说明：烧录、抓日志、监视、串口访问、失联恢复。
仓库内一切设备操作必须走 `./tools/device.sh`，**禁止**任何临时手写串口命令。

> 为什么必须这样：2026-12-25 一次排查**绕过了** `tools/device.sh`，直接在
> `docker run ... espressif/idf ...` 里用 **pyserial 默认 `dtr=True/rts=True`** 打开
> `/dev/ttyACM0` 抓串口。打开瞬间 DTR/RTS 断言触发 ESP32-S3 USB-Serial-JTAG 的
> USB 复位 → 设备 `reset_reason=UsbReset`，之后 `ioreg -p IOUSB` 只剩两个根 XHCI
> 控制器、0 个子设备，`kiri usb list` 为空，SD 卡未挂载。`kiri engine restart`
> 无效（device 不在 Mac 总线上）。教训：**任何串口访问必须走 device.sh，且绝不能
> 以会断言 DTR/RTS 的方式打开 ESP32-S3 的 USB-Serial-JTAG 端口。**

## 1. 唯一入口

```bash
./tools/device.sh preflight [--strict]   # 动手前体检（只读）
./tools/device.sh ports                  # 列出候选串口
./tools/device.sh guard [PORT]           # 拒绝被占用的串口（ONE READER）
./tools/device.sh flash [PORT]           # 分区分块写 + 版本核对
./tools/device.sh log [SEC] [MODE] [PORT]  # 抓串口日志（MODE: boot/live）
./tools/device.sh monitor [PORT]         # 交互式控制台
```

环境变量：`DEVICE_IP`（默认 `192.168.1.11`）、`ESPFLASH`、`LOG_DIR`、`KIRI`。

### 禁止事项（硬规则）

- ❌ **不要**临时 `docker run ... idf.py flash` 或容器内 `esptool.py -p /dev/ttyACM0`。
- ❌ **不要** `cat /dev/cu.usbmodem*`、`python -c "serial.Serial(...)"`、`screen`。
- ❌ **不要**手动切 DTR/RTS（`dtr=True/rts=True` 会把芯片拽进下载模式 / USB 复位）。
- ❌ **不要**在 `espflash` 附着时再开第二个 reader（第二个 open 会断言 DTR 复位芯片）。
- ✅ 仓库内唯一允许的串口打开路径：`tools/serial_guard.py`（**不用 pyserial**：
  `O_NOCTTY|O_NONBLOCK` 打开 `/dev/cu.*`、只设数据路径（8N1），**从不触碰
  DTR/RTS**——2026-12-27 实测连 pyserial 的"benign" `TIOCMBIC` 也会复位
  USB-Serial-JTAG（uptime 221663→13070、首行 `rst:0x15`），这是旧 `log live`
  复位根因。端口被占用直接退出；`capture` 扫到 ROM 复位标记
  （`rst:0x…`/`abort()` 等）退出码 6，`device.sh log live` 随之报错而非假 PASS）。

## 2. 每次动手前：preflight

```bash
./tools/device.sh preflight        # 只报告，不阻断
./tools/device.sh preflight --strict  # 任一关键项缺失即退出码非零
```

`preflight` 一次性只读体检，打印：

1. **候选串口**（`/dev/cu.usbmodem*` / `/dev/cu.usbserial*` / `/dev/ttyUSB*`）与
   `lsof` 占用者。
2. **`ioreg -p IOUSB`**：是否发现设备（按 name 关键字 USB JTAG / serial debug
   unit，或 vendor `0x303a`），及 XHCI 下的子设备数。
3. **`kiri usb list`**（Kiri 透传状态；路径自动探测 PATH / `~/.kiri/bin/kiri` /
   `/Applications/Kiri.app`，找不到则跳过并提示）。
4. **设备 HTTP 是否在线**（`:80/health`、`:8081/health`），打印
   version / uptime_ms / reset_reason。只接受带 `uptime_ms` 的 JSON——Kiri 的
   HTML 或任何别的 200 不算在线。
5. **SD 是否挂载**（`GET /crash` 文本含 `no SD card mounted` 即未挂载）。

任一关键项缺失时打印明确的"**下一步人工动作**"（重插 USB / 断电重插），
`--strict` 要求全部通过（退出码非零），默认只报告。

## 3. 烧录后版本核对

`flash` **逐分区分块写**：每个分区一次独立的 `espflash write-bin` 连接
（`0x0` bootloader、`0x8000` partition-table、`0xD000` ota_data、`0x20000` app，
有 `build/srmodels/srmodels.bin` 再写 `0xE00000`），每块失败重试 3 次、间隔 2 s。
**不要**合成 `build/merged.bin` 一次写 15 MB：USB-Serial-JTAG 上单次大连接在
deflate 中途稳定超时（2026-12-28 实测 3 次自动重试 + 手动 + 不同 baud 全挂），
失败后设备可能停在 download 模式（HTTP 不可达、无 app）。分块写每块秒级成功、
每块独立 reset/连接，最后一块 `--after hard-reset` 启动 app。

写完后**必须**核对 `GET /health.version` 与当前 `git rev-parse --short HEAD`
一致；不一致就报错退出（并提示可能是烧了旧固件）。ESP-IDF 把 `PROJECT_VER` 设为
`git describe --tags --always --dirty`（本仓库无 tag），所以同时接受短 SHA 与
带 `-dirty` 的 describe 串，保证干净/脏工作树都正确核对。

```bash
./tools/device.sh flash   # 分区分块写 + 自动等 /health + 版本核对
```

若某块失败后设备停在 download 模式（HTTP 不可达）：先硬复位
`./tools/device.sh log 10 boot`，再重跑 `./tools/device.sh flash`；不要手动切
DTR/RTS（会 USB 复位芯片）。

## 4. 设备失联：判定与恢复

**判定**（设备不在 Mac 总线上 / USB 复位后）：

- `ioreg -p IOUSB` 显示 0 个子设备（只剩两个根 XHCI 控制器）；
- `kiri usb list` 为空；
- `/dev/cu.usbmodem*` 不存在；`SD 卡未挂载`；
- `kiri engine restart` 无效（device 不在 Mac 总线上）。

**恢复顺序**（严格按此执行，不要跳过）：

1. **先断电重插设备**：拔掉 USB 线，等 5 秒，重插（必要时换一根线 / 换一个口）。
   这**不是** Kiri 问题，不要先折腾 `kiri engine restart`。
2. 重跑 `./tools/device.sh preflight`。
3. 若 ioreg 出现设备但 HTTP 不可达：可能是下载模式（`reset_reason=UsbReset`
   后 app 未启动，或大镜像单次写失败后停在 download 模式）。先
   `./tools/device.sh log 10 boot` 硬复位，再重跑 `./tools/device.sh flash`。
4. 若 HTTP 在线但版本核对失败：重新 `flash`（确保 build/ 是当前 HEAD 的产物）。

> 千万不要用 pyserial 默认参数去"抓一下串口看有没有输出"——那正是失联的根因。

## 5. SD 未挂载的影响与处理

SD 卡负责持久化设置（`/sd/STACKCHAN.RON`）。未挂载时：

| 操作 | 表现 |
|---|---|
| `GET /settings` | 返回**默认值**（SSID 空、token 空、volume_pct 默认等） |
| token | 为空 → `POST /restart`、`PUT /settings` 等鉴权接口返回 **401** |
| `PUT /settings` | 失败（503 no SD card mounted） |
| `POST /restart` | 401（token 空无法鉴权） |
| `GET /crash` | 503 no SD card mounted |

处理：检查 SD 卡是否插好（断电重插 SD 卡），重启设备后重跑 preflight；
`preflight` 会直接报告 SD 未挂载。

## 6. 设备操作顺序（防抖 / 防误动）

对设备做任何会动舵机/相机/音频的验证前，**先停用会引发动作的开关**：

```bash
# 1. 先关舵机（头/表情不会突然动）
curl -s -X POST http://$DEVICE_IP/behavior \
     -H 'Content-Type: application/json' \
     -d '{"servo_enabled": false}'

# 2. 音频验证期关掉相机跟随（镜头不会追人脸）
curl -s -X POST http://$DEVICE_IP/behavior \
     -H 'Content-Type: application/json' \
     -d '{"camera_follow_enabled": false}'
```

顺序：**先 `servo_enabled=false`，音频验证期再 `camera_follow_enabled=false`**。
`servo_enabled` / `camera_follow_enabled` 立即生效（`reboot_required:false`）；
其余行为开关需重启生效（`reboot_required:true`）。

## 7. OTA 升级（真机测试流程）

工具：`tools/ota_image.py`（Python3 + 本机 openssl CLI，Ed25519）。详细签名/验签说明见
`docs/http.md` 的 "Firmware update / Signing a firmware image"。

密钥约定：

- 私钥：`~/.config/stackchan/ota.key`（0600，不进仓库）
- 公钥：`CONFIG_APP_OTA_PUBLIC_KEY`（`sdkconfig.defaults`，64 hex）。当前是
  **dev/test key**（注释已标注）；发布前替换生产公钥并
  `rm -f sdkconfig && ./build.sh build` 重新派生。

测试步骤要点：

1. 构建：`./build.sh build`（确认 `build/config/sdkconfig.h` 里
   `CONFIG_APP_OTA_PUBLIC_KEY` 非空，否则设备 503）。
2. 签名当前镜像：`python3 tools/ota_image.py sign ~/.config/stackchan/ota.key build/stackchan-pure.bin /tmp/ota-test.scfw`
   （payload 是当前工程产物 `build/stackchan-pure.bin`）。
3. 推送：`curl -X POST -H "Authorization: Bearer $TOKEN" -H 'Content-Type: application/octet-stream' --data-binary @/tmp/ota-test.scfw http://$DEVICE_IP/firmware/update` →
   200，设备 ~200 ms 后重启进 trial；`GET /health` 的 `ota_slot`/`ota_image` 应显示 trial 槽位，
   60 s 窗口无 panic 后变 `confirmed`。
4. 负例：坏签名 → 403（`APP_OTA_BAD_SIGNATURE`）；坏 magic/长度 → 400（`APP_OTA_BAD_IMAGE`）；
   body > 12 + 4MiB + 64 → 413；OTA 未开启的 build → 503。
5. 回滚验证：新镜像在 60 s 内 panic 的话，下次启动回退旧槽（`ota_image=confirmed` 且槽位不变）。
   依赖 `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`（`sdkconfig.defaults`，同时编进
   bootloader）：设备需先用 `./tools/device.sh flash` 刷入带该选项的 bootloader + app，
   仅 `POST /firmware/update` 只替换 app 槽。会 panic 的测试镜像见
   `/tmp/testharness/CRASH-IMAGE-TEST.md`。

`GET /health` 的 `ota_image` / `ota_slot` 字段：`confirmed` / `trial` / `unknown`，槽位 `0` 或 `1`。

## 8. 自测

```bash
./tests/run_host_tests.sh      # 含 test_device_ops：bash -n、guard 拒绝、preflight 非零；含 test_ota_image（需 openssl Ed25519，缺则跳过）
bash -n tools/device.sh
```
