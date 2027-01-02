---
title: HTTP control plane
---

# HTTP control plane

> 迁移自 [andymai/stackchan-kai](https://github.com/andymai/stackchan-kai)，在 stackchan-pure 独立维护。
> 本文描述的外部契约与行为语义在 C 固件中保持一致；C 实现与差异见 [ARCHITECTURE.md](ARCHITECTURE.md) 与 [GAP-VS-RUST.md](GAP-VS-RUST.md)。
> 文中出现的上游 Rust 路径/命令为来源参考。

A LAN-scoped HTTP/1.1 server runs on port 80 once Wi-Fi connects.
It exposes a small, fixed set of routes for live state, manual
override, persistent config, and an embedded operator dashboard.
Most write routes (`PUT`, `POST`) are token-free on the LAN: the
empty default token leaves them open, matching the offline-first
stance for Wi-Fi. Only the four sensitive routes require a
configured non-empty bearer token: `POST /restart`,
`POST /factory-reset`, `POST /firmware/update`, and
`GET /settings/backup` (unredacted config). See [Auth](#auth).

The wire-format implementation is hand-rolled in
[`crates/stackchan-firmware/src/net/http.rs`](https://github.com/andymai/stackchan-kai/tree/main/crates/stackchan-firmware/src/net/http.rs)
— the surface is small enough that a hand-rolled request matcher
beats pulling a full HTTP framework into the firmware target.

## Routes

| Method | Path             | Description                                         |
|--------|------------------|-----------------------------------------------------|
| GET    | `/`              | Operator dashboard (HTML + JS, embedded in firmware) |
| GET    | `/health`        | Uptime, version, free heap, `internal_free_bytes`, `internal_min_free_bytes`, `crash_streak` (consecutive crash count of the previous boots, cleared after 180 s healthy), OTA slot + trial state, display blit stats |
| GET    | `/state`         | Snapshot JSON: emotion, mood, face geometry, head pose, head actual, battery, Wi-Fi, audio, camera mode, last sidecar reply |
| GET    | `/sensors`       | Live IMU / ambient / audio-RMS / body-touch sample   |
| GET    | `/sensor-history` | Rolling 60-second window of one-per-second sensor snapshots, oldest first |
| GET    | `/hardware/status` | Servo-power-rail health: `servo_power.enabled` is the physical rail (raised even with `servo_enabled=false`, so encoder reads stay live; `false` only when settings were unreadable / rail failed), `settled` = post-enable settle done |
| GET    | `/camera/snapshot` | Most recent `/sd/CAPTURE.565` frame as raw QVGA RGB565 BE |
| GET    | `/state/stream`  | Server-Sent Events stream of state changes          |
| GET    | `/state/ws`      | WebSocket stream of state changes (RFC 6455)        |
| GET    | `/head/offsets`  | Current yaw + tilt zero-point offsets               |
| POST   | `/head/offsets`  | Update yaw + tilt zero-point offsets; persisted to SD |
| GET    | `/crash`         | Most recent panic log (404 if none recorded)        |
| POST   | `/crash/clear`   | Delete `/sd/CRASH.LOG` (idempotent)                 |
| GET    | `/boot/mode`     | Current boot mode (`normal`/`recovery`), crash streak, uptime (open read) |
| POST   | `/boot/mode`     | Request next boot mode: `{"mode":"recovery"\|"normal"}`; pair with `POST /restart` |
| POST   | `/emotion`       | Set affect with hold timer                          |
| POST   | `/look-at`       | Aim head + eyes with hold timer                     |
| POST   | `/look-at-point` | Aim at a 3D screen point with hold timer            |
| POST   | `/face-target`   | Aim at the camera-tracker face target               |
| POST   | `/reset`         | Clear active emotion / look-at hold                 |
| POST   | `/speak`         | Play a baked phrase / chirp through the speaker      |
| POST   | `/listen`        | Open a 3-second listen window — Ear decorator + ack chirp |
| POST   | `/pair`          | Open ESP-NOW pairing window with hold timer         |
| POST   | `/mood`          | Set the operator-selected energy baseline (runtime-only) |
| POST   | `/palette`       | Pick the avatar's colour palette (skin / eye / mouth) |
| POST   | `/behavior`      | Toggle one boolean flag in `behavior` (soliloquy / hourly chime / battery icon / toast overlay / led / lcd / camera-follow / servo); persisted. `servo_enabled`, `led_enabled`, `lcd_enabled` and `camera_follow_enabled` apply immediately (`reboot_required:false`); the rest reboot to apply |
| POST   | `/dance`         | Play a JSON keyframe script (head + emotion + decorator + LED) |
| POST   | `/motion`        | Play a named one-shot motion preset (greet/nod/shake/laugh)   |
| POST   | `/face-geometry` | Pick a face-geometry preset (eye + mouth baseline silhouette) |
| POST   | `/mcp`           | JSON-RPC 2.0 / MCP endpoint (initialize, tools/list, tools/call) |
| POST   | `/volume`        | Set output volume (0–100); persisted to SD           |
| POST   | `/mute`          | Mute / un-mute output stage; persisted to SD         |
| GET    | `/audio/metrics` | Firmware diagnostic: samples_written, codec_write_failures, cancel_count, queue_depth_peak, last_play_ms, probe_tone_plays (not consumed by the web UI) |
| POST   | `/toast`         | Push a short toast band (warn / error); 3-second TTL |
| POST   | `/sleep`         | Enter operator sleep (head limp)                     |
| POST   | `/wake`          | Leave operator sleep                                  |
| GET    | `/settings`      | Persisted config (PSK + token redacted)             |
| PUT    | `/settings`      | Replace persisted config; atomic SD writeback        |
| GET    | `/settings/backup` | Unredacted config (PSK + token cleartext) — **always-auth** |
| POST   | `/restart`       | Reboot the device — **always-auth**                  |
| POST   | `/factory-reset` | Delete config / bonds / captures and reboot — **always-auth** |
| POST   | `/firmware/update` | Signed OTA image; flashes the idle slot and reboots — **always-auth** |

**Auth policy** (matches `web_authorize` in `app_web_http.c`): the
everyday interaction routes (`PUT /settings`, `POST /emotion`,
`/look-at`, `/speak`, `/volume`, `/behavior`, `/dance`, …) need **no
token** and stay open on the LAN even when `auth.token` is configured —
a token must not turn every playback or animation button into a `401`
prompt. Only the four sensitive routes are **always-auth**: they
require a configured non-empty token and a matching `Authorization:
Bearer <token>`, and answer `401` when no token is configured or the
header is missing / wrong. `POST /boot/mode` is token-free (it only
requests a mode; it does not reboot).

## Boot reliability & Recovery mode

The firmware keeps the device reachable after a crash instead of halting:

- On panic, the wrapped panic handler (`app_panic.c`) writes the crash
  latch, increments the RTC-backed `crash_streak`, and soft-resets.
  Resets that never reach the panic hook (RWDT / brownout / MWDT stage
  resets, or a panic that could not be latched) are counted at boot;
  a valid latch is not counted twice. `/crash` still reports the
  snapshot — its `reset_reason` field records the true hardware cause
  (e.g. `CoreSw`, `CoreMwdt0`) rather than a hardcoded `panic`.
- A stable 180 s uptime clears the streak (supervisor), so an isolated
  crash self-heals. **Three consecutive counted crashes** make the next
  boot come up in **Recovery mode**.
- Recovery mode parks the head (existing sleep gate, torque released),
  gates off WakeNet, and keeps the rescue HTTP server up (port 80 in
  Recovery, `CONFIG_APP_RESCUE_PORT` = 8081 in Normal) with Wi-Fi — so the
  device is reachable for diagnosis and OTA even if the crash source is
  a UI/sensor subsystem. Wi-Fi credentials are mirrored into RTC RAM on
  every successful SD read and reused if the SD card later fails, so a
  card fault cannot cut off network access.
- The independent RTC hardware watchdog (RWDT, 10 s) is armed at boot and
  fed every second by the supervisor (and the Recovery loop); a wedged
  executor hard-resets the chip. The IDF task watchdog is the first-level
  backstop.
- `GET /health` (main server and rescue server) reports `crash_streak`,
  and `GET /boot/mode` reports `{mode, crash_streak}`. The streak is kept
  on Recovery entry so both surfaces show why the device landed there,
  and cleared by the automatic Recovery exit before restarting into
  Normal mode. To force Recovery: `POST /boot/mode {"mode":"recovery"}`
  (auth required), then `POST /restart`. Recovery serves `/health`,
  `/boot/mode`, `/tasks`, `/crash` and `/restart` on port 80 and, when
  entered automatically, retries Normal mode after 60 s. Operator-
  requested Recovery stays there until reset/restart.
  `POST /boot/mode {"mode":"normal"}` must be issued while the device is
  still in Normal mode, before the restart.

## Live state

```
$ curl http://stackchan.local/state
{"emotion":"Neutral","mood":"neutral","face_geometry":"default",
 "decorator":null,
 "head_pose":{"pan_deg":0.00,"tilt_deg":0.00},
 "head_actual":{"pan_deg":0.10,"tilt_deg":-0.20},
 "battery":{"percent":78,"voltage_mv":3920},
 "wifi":{"connected":true,"ip":"192.168.1.42"},
 "audio":{"volume_pct":50,"muted":false},
 "camera_mode":false,
 "last_reply":{"ok":true,"seq":3,"text":"Sure! Let me check."}}
```

`head_actual` is the last encoder-measured pose from the 1 Hz
supervision poll (`null` until the first successful feedback read). It
is **still populated when the master switch (`behavior.servo_enabled`) is
off**: the head task then polls the encoders read-only (torque off, no
control frames) so the pose stays readable for the owner's disabled
semantics. It is `null` only while the bus is down (fail-safe: settings
unreadable at boot) or before the first successful read. `head_pose` is
the commanded pose. `battery.voltage_mv` is the sensor hub's live battery
voltage in millivolts from the AXP2101 VBAT ADC (14-bit, 1 mV/LSB,
REG 0x34/0x35; measured 4091–4204 mV) and is `null` only when the read fails, the PMIC is not
initialised, or the reading falls outside a plausible 2500-4400 mV
window (fail-safe: a dead bus or a missing cell never reports garbage).
`battery.percent` is the quantised percentage, `null` when the ADC has
not produced one yet. `camera_mode` mirrors the camera preview mode
(`app_avatar_camera_mode`).

`last_reply` is the outcome of the most recent agent-sidecar
listen round-trip (`null` before the first one): `ok` is `false`
on a failure, with the reason in `text`. Text is capped at 128
bytes, truncated at a char boundary. `seq` is a per-boot monotonic
exchange counter — it increments on every round-trip, so a repeated
byte-identical outcome still registers as a snapshot change (and an
SSE push) instead of being deduplicated away.

`GET /state/stream` opens a Server-Sent Events stream. The firmware
implementation is **one-shot**: it sends `retry: 1500` plus a single
`data: {state}` snapshot, then closes the response. Returning promptly
keeps `httpd_thread` free for the control routes while the dashboard is
open; the dashboard therefore polls `GET /state` rather than holding an
`EventSource` (a server-side close fires `EventSource.onerror` even on a
normal close, which the old UI misread as "link down").

```
$ curl -N http://stackchan.local/state/stream
retry: 1500

data: {"emotion":"Neutral", ...}

```

The one-shot SSE matches the single-task `httpd_thread` design: no
long-lived subscriber holds a worker, so the control routes are never
starved by a stream. `GET /state/ws` is the only long-lived stream and
is capped at `WS_MAX_TASKS` concurrent connections.

`GET /state/ws` opens an RFC 6455 WebSocket carrying the same
snapshot payload as `/state/stream`, framed as text frames
instead of `data:` lines. The firmware spawns one `ws_state` task per
connection (stack to PSRAM, capped at `WS_MAX_TASKS`) and pushes the
current snapshot every 500 ms; the fresh frame doubles as the keepalive,
so no separate ping frame is needed. Concurrent connections are capped.

```
$ wscat -c ws://stackchan.local/state/ws
< {"emotion":"Neutral", ...}
< {"emotion":"Happy", ...}
```

Only server→client traffic is implemented today — the firmware
accepts the handshake, sends the initial snapshot, then pushes a fresh
text frame every 500 ms regardless of change. Client-sent frames
are ignored; binary frames, fragmentation, and per-frame
masking are out of scope for this v1.

## Hardware status

`GET /hardware/status` reports the servo power rail and the master
servo switch. The firmware drives a PY32 co-processor pin to gate the
servo rail MOSFET: the BSP drives it LOW at init and the upper layer
raises it after settings are confirmed. With the master switch
(`behavior.servo_enabled`) off the rail **stays raised** (owner 2026-12-28:
disabled = no control / no torque, position readable), so the live encoder
pose is still readable via `GET /state` `head_actual`; it is `false` only
when settings were unreadable at boot (the servo fail-safe cuts the rail).
Reach for this route when a head won't move — it distinguishes
"rail never came up" from "servos present but stuck".

```
$ curl http://stackchan.local/hardware/status
{"servo_power":{"enabled":true,"attempts":1,"settled":true}}
```

| Field         | Type | Notes                                                        |
|---------------|------|--------------------------------------------------------------|
| `enabled`     | bool | Master servo switch state: rail currently raised (`true`) or cut (`false`). |
| `attempts`    | u8   | Enable attempts made (`0` before the rail was raised).       |
| `settled`     | bool | Whether the post-enable settle delay completed.              |

`enabled:false` now means the rail is cut only by the fail-safe
(settings unreadable at boot) — the bus is uninitialised, `head_actual`
is `null`, and commanded poses produce no motion. When the master switch
is off but settings were read, `enabled` is `true` (rail up for readable
encoders) even though torque is off and motion targets are ignored. A
boot-time rail failure is also recorded to the event ring
(`GET /events`, `warn` kind), but that ring is volatile and drains on
reset, so the status here is the durable-until-reset read-out. Scope is
servo-power only, not a full PMU / SD / sensor rollup.

## Manual control

`POST /emotion`, `POST /look-at`, and `POST /reset` write into the
modifier pipeline through the `RemoteCommandModifier` in
[`stackchan-core`](https://github.com/andymai/stackchan-kai/tree/main/crates/stackchan-core/src/modifiers/remote_command.rs).
Each command takes effect on the next render tick.

### `POST /emotion`

```
$ curl -X POST http://stackchan.local/emotion \
       -H 'Content-Type: application/json' \
       -d '{"emotion":"happy","hold_ms":30000}'
```

| Field    | Type   | Required | Notes                                             |
|----------|--------|----------|---------------------------------------------------|
| emotion  | string | yes      | One of the wire strings in [`Emotion::wire_str`](https://github.com/andymai/stackchan-kai/blob/main/crates/stackchan-core/src/emotion.rs) (e.g. `neutral`, `happy`, `sleepy`, …) |
| hold_ms  | u32    | no       | Default 30 000. `0` is fire-and-forget.            |

The hold blocks autonomous emotion drivers (touch, IR, ambient,
battery, EmotionCycle) for `hold_ms`. Source recorded as
`OverrideSource::Remote`.

### `POST /look-at`

```
$ curl -X POST http://stackchan.local/look-at \
       -H 'Content-Type: application/json' \
       -d '{"pan_deg":12.0,"tilt_deg":-3.0,"hold_ms":30000}'
```

| Field    | Type | Required | Notes                                       |
|----------|------|----------|---------------------------------------------|
| pan_deg  | f32  | yes      | Same coordinate system as `motor.head_pose` |
| tilt_deg | f32  | yes      | "                                           |
| hold_ms  | u32  | no       | Default 30 000.                             |

The handler writes `mind.attention = Attention::Tracking { target }`.
`HeadFromAttention` and `GazeFromAttention` translate that into
motor + eye motion. While the hold is active, fresh tracking
observations from the camera don't stomp the operator's target.

### `POST /reset`

```
$ curl -X POST http://stackchan.local/reset
```

Empty body. Clears any active emotion or look-at hold; autonomous
behaviours resume on the next render tick.

### `POST /speak`

```
$ curl -X POST http://stackchan.local/speak \
       -H 'Content-Type: application/json' \
       -d '{"phrase":"wake_chirp"}'
```

| Field   | Type   | Required | Notes                                                  |
|---------|--------|----------|--------------------------------------------------------|
| phrase  | string | yes      | Catalog entry — see vocabulary below                   |
| locale  | string | no       | `"en"` (default) / `"zh"` — only meaningful for verbal phrases |

**Phrase vocabulary** (matches [`stackchan_core::voice::PhraseId`]):

| Wire string                     | Kind           | Notes                                            |
|---------------------------------|----------------|--------------------------------------------------|
| `wake_chirp`                    | SFX            | 100 ms / 1 kHz                                   |
| `pickup_chirp`                  | SFX            | Two-tone upward sweep                            |
| `startle_chirp`                 | SFX            | Sharp 4 kHz tone                                 |
| `low_battery_chirp`             | SFX            | Two-pulse 2 kHz alert                            |
| `camera_mode_entered_chirp`     | SFX            | Upward "doot-DEE"                                |
| `camera_mode_exited_chirp`      | SFX            | Downward "DEE-doot"                              |
| `greeting`                      | Verbal phrase  | en + zh PCM assets                               |
| `acknowledge_name`              | Verbal phrase  | en + zh PCM assets                               |
| `battery_low`                   | Verbal phrase  | en + zh PCM assets                               |

Fire-and-forget — the request returns `204 No Content` once the
utterance is queued; playback completes asynchronously. Operator-
driven calls land at `Priority::Normal`. Modifier-internal call
sites (low-battery alert, etc.) use elevated priority via the
firmware's `audio::try_dispatch_utterance` directly and can preempt
or evict an in-flight operator request.

`POST /speak` is token-free on the LAN even when a token is configured (see [Auth](#auth)).

### `POST /pair`

```
$ curl -X POST http://stackchan.local/pair \
       -H 'Content-Type: application/json' \
       -d '{"duration_ms":30000}'
```

| Field        | Type    | Required | Notes                                                |
|--------------|---------|----------|------------------------------------------------------|
| duration_ms  | integer | no       | Pairing window length in ms; default 30 000          |

Opens an ESP-NOW pairing window for the given duration. While the
window is open, the avatar shows the `Decorator::Pairing` overlay
(concentric blue rings) and the firmware-side ESP-NOW receiver
accepts new peer registrations. The window times out automatically;
`POST /reset` closes it early.

`POST /pair` is token-free on the LAN even when a token is configured (see [Auth](#auth)).

### `POST /volume`

```
$ curl -X POST http://stackchan.local/volume \
       -H 'Content-Type: application/json' \
       -d '{"level":75}'
```

| Field | Type | Required | Notes                                      |
|-------|------|----------|--------------------------------------------|
| level | u8   | yes      | Output volume as a percentile, `0..=100`.  |

Persistent — the new value is written atomically to
`/sd/STACKCHAN.RON` (same writeback path as `PUT /settings`) and
mirrored into the live `audio.volume_pct` field surfaced on
`GET /state`. The firmware then signals the audio task, which calls
`Aw88298::set_volume_db` with the linear-in-dB mapping (`0% → -36
dB`, `100% → 0 dB`). Persist-then-apply ordering: a failed SD write
leaves the amp at its current level instead of partially applying.

### `POST /mute`

```
$ curl -X POST http://stackchan.local/mute \
       -H 'Content-Type: application/json' \
       -d '{"muted":true}'
```

| Field | Type | Required | Notes                                                      |
|-------|------|----------|------------------------------------------------------------|
| muted | bool | yes      | `true` = mute output stage, `false` = un-mute.             |

Persistent. Mute is independent of volume so unmuting restores the
prior level — `volume = 0` is "audible but very quiet"; `muted =
true` is the actual-silence path.

### `POST /camera/mode`

```
$ curl -X POST http://stackchan.local/camera/mode \
       -H 'Content-Type: application/json' \
       -d '{"enabled":true}'
```

| Field   | Type | Required | Notes                                                |
|---------|------|----------|------------------------------------------------------|
| enabled | bool | yes      | `true` = LCD shows camera preview, `false` = avatar. |

Display-only — camera tracking runs only while the bot is awake
**and** `behavior.camera_follow_enabled` is on (`tracking = follow &&
awake`), independent of preview mode; a preview while asleep blits the
LCD but does not run the tracker or drive the head/gaze. Ephemeral (no
SD writeback); a power-cycle returns to avatar. Mirrored on the
BLE view service (`8a1c0041-…`).

### `POST /camera/capture`

```
$ curl -X POST http://stackchan.local/camera/capture
```

Empty body. Signals the camera task to write the latest QVGA
RGB565 frame to `/sd/CAPTURE.565` (320 × 240 × 2 = 153 600 bytes,
big-endian); each capture overwrites the previous file. Returns
`202 Accepted` immediately — the SD write happens asynchronously
and stalls render for ~200 ms during the SPI burst. Mirrored on
the BLE view service (`8a1c0042-…`).

Capture is exempt from the preview/tracker consumer pacing: the
DVP stream keeps running at the sensor's fixed 20 FPS and a pending
capture takes the next completed frame immediately (`camera_pace`
`force`), so the SD write adds no extra latency beyond the frame
period.

Decode example (Python):

```python
import numpy as np
raw = np.fromfile('CAPTURE.565', dtype='>u2').reshape(240, 320)
r = ((raw >> 11) & 0x1F) * 255 // 31
g = ((raw >>  5) & 0x3F) * 255 // 63
b = ((raw      ) & 0x1F) * 255 // 31
img = np.dstack([r, g, b]).astype('u1')
```

## Persistent config

The boot config lives at `/sd/STACKCHAN.RON` in the schema described
by [`stackchan-net`](https://github.com/andymai/stackchan-kai/tree/main/crates/stackchan-net).
The HTTP control plane round-trips it as JSON.

### `GET /settings`

```
$ curl http://stackchan.local/settings
{"wifi":{"ssid":"my-net","psk":"***","country":"US"},
 "mdns":{"hostname":"stackchan"},
 "time":{"tz":"UTC","sntp_servers":["pool.ntp.org"]},
 "auth":{"token":"***"},
 "audio":{"volume_pct":50,"muted":false},
 "tracker":{"fov_h_deg":62.0,"fov_v_deg":49.0,"target_smoothing_alpha":1.0,
            "flip_x":false,"flip_y":false},
 "head":{"pan_trim_deg":0.0,"tilt_trim_deg":49.0},
 "appearance":{"palette":"","face_geometry":""}}
```

`appearance` pins a default look in the boot config: `palette`
(`default` / `dark` / `cute` / `dog`) and `face_geometry`
(`default` / `chibi` / `wide` / `sleepy`). Both default to an empty
string, meaning "not pinned" — the firmware falls back to the
neutral palette and default geometry. A non-empty value that isn't a
known wire name is rejected on load. The appearance block is a
**first-boot seed only**: it populates `/sd/RUNTIME.RON` when that
file is absent, but once an operator changes the look at runtime via
`POST /palette` / `POST /face-geometry`, `RUNTIME.RON` exists and wins
on subsequent boots.

`tracker` carries the operator-tunable subset of the firmware
tracker config: physical lens FOV (`fov_h_deg` / `fov_v_deg`),
EMA smoothing on the published target (`target_smoothing_alpha`,
`1.0` = pass-through, lower = more inertia), and centroid
orientation flips for non-standard mountings. Algorithm tuning
(P-gain, block thresholds, dead zones) stays compile-time. Changes
take effect on next boot — same as `mdns.hostname` / `time.*`.

`head` carries the per-unit zero-point trim seeded into the SCServo
driver at boot: `pan_trim_deg` / `tilt_trim_deg` are added to every
commanded pose at the driver edge to absorb the assembled module's
servo encoder offset (the tilt encoder zero sits well below physical
horizontal, ~49° on the reference unit). This is the durable per-unit
calibration; it is distinct from the per-session `POST /head/offsets`
correction, which is applied on top and persisted to `/sd/RUNTIME.RON`. Both default
to the firmware's compile-time `PAN_TRIM_DEG` / `TILT_TRIM_DEG` when the
`head` block is absent. Range: `[-90.0, 90.0]`. Changes take effect on
next boot — same as `tracker.*`.

`wifi.psk` and a non-empty `auth.token` are redacted to `***`.
On `PUT /settings`, the server treats either sentinel as **"keep
current value"** rather than overwriting with the literal
placeholder — so a `GET → mutate hostname → PUT` round trip
preserves the secrets. An empty `""` value still means "clear"
(open AP / auth disabled); only the literal `"***"` triggers the
preserve substitution.

### `PUT /settings`

```
$ curl -X PUT http://stackchan.local/settings \
       -H 'Content-Type: application/json' \
       -H 'Authorization: Bearer s3cret' \
       -d '{"wifi":{"ssid":"new-net","psk":"realkey","country":"US"},
            "mdns":{"hostname":"stackchan"},
            "time":{"tz":"UTC","sntp_servers":["pool.ntp.org"]},
            "auth":{"token":"s3cret"},
            "audio":{"volume_pct":50,"muted":false},
            "tracker":{"fov_h_deg":62.0,"fov_v_deg":49.0,"target_smoothing_alpha":1.0,
                       "flip_x":false,"flip_y":false},
            "head":{"pan_trim_deg":0.0,"tilt_trim_deg":49.0},
            "appearance":{"palette":"","face_geometry":""}}'
{"reboot_required":true}
```

To disable auth on a device that previously had it enabled, send
`auth.token = ""` (the explicit empty string, not the `***`
sentinel) and drop the `Authorization` header on the PUT itself.

Operators using curl who only want to update one field can echo
the rest of the body back from `GET /settings` unchanged — the
`***` sentinels for `wifi.psk` and `auth.token` will be merged
against the persisted values rather than clobbering them.

Block-level merge: the required `wifi` / `mdns` / `time` blocks must
always be present, but any optional block (`auth`, `audio`,
`tracker`, `esp_now`, `behavior`, `head`, `appearance`) omitted from
the body keeps its currently-persisted value — a trimmed curl body
that only carries the required blocks can't wipe tracker
calibration, ESP-NOW keys, or per-unit head trim. A block that *is*
present replaces the persisted one wholesale, so partial edits
within a block still need the other fields of that block echoed back
from `GET /settings`. The dashboard does this for every block it
binds fields from.

The server validates the merged config via
`stackchan_net::validate` (rejects empty SSID, invalid country code,
invalid hostname, empty SNTP list) and then writes back atomically:
the new config goes to `/sd/STACKCHAN.NEW`, gets copied onto
`/sd/STACKCHAN.RON`, and the staging file is removed. Mid-write
power loss leaves the old file intact.

The firmware does **not** tear down Wi-Fi on save — that would drop
the operator's HTTP session if the SSID changed. Reboot to apply.

### `behavior` block

`GET /settings` and `PUT /settings` carry the `behavior` block, and
`POST /behavior` toggles one boolean of it. The new runtime controls:

| Field | Type | Default | Apply | Meaning |
|---|---|---|---|---|
| `led_enabled` | bool | `true` | **immediate** (`reboot_required:false`) | LED ring master switch; `false` extinguishes the ring and stops every LED output (steady emotion ring, listen override, dance RGB keyframes) |
| `led_brightness` | 0–100 | `40` | immediate | Peak ring brightness: `peak = round(pct * 255 / 100)` (40 → 102, the legacy hard-coded peak). Breath keeps a 0.6× trough, `surprised` holds a flat peak, `0` = dark. Clamped to 0–100. |
| `lcd_enabled` | bool | `true` | **immediate** | LCD master switch; `false` kills the backlight and pauses every panel blit (avatar + camera preview). Servo / audio / network / HTTP keep running. `true` restores the backlight and forces a full redraw. |
| `lcd_backlight` | 0–100 | `60` | immediate | Backlight percent; applied while `lcd_enabled`, stored when off and applied on re-enable. Clamped to 0–100. |
| `camera_follow_enabled` | bool | `true` | **immediate** | Camera tracking / face-cascade drives head + gaze while awake (`follow && awake`; preview while asleep blits only, no tracker). `false` releases the tracking hold (head → idle), resets latch + engagement hysteresis and publishes a neutral gaze perception; preview and capture keep running. |

`POST /behavior` accepts `{"field":"<name>","value":<bool>}` and
answers `{"reboot_required":false}` for `servo_enabled`,
`led_enabled`, `lcd_enabled` and `camera_follow_enabled` (they are
applied by `app_core_apply_settings()` before the reply goes out);
the remaining flags (`soliloquy_enabled`,
`hourly_chime_enabled`, `battery_icon_enabled`,
`toast_overlay_enabled`) are read at task spawn, so they still
answer `{"reboot_required":true}`. The numeric fields
(`led_brightness`, `lcd_backlight`) are set through
`PUT /settings`, which echoes `{"reboot_required":false}` whenever
the diff is confined to the live-applied fields.

### Crafting a config offline

`just config` runs a host-only tool over the same
`stackchan-net::config` API the firmware validates with at boot, so a
file it accepts will load on device:

```
just config list                                         # accepted palette + face-geometry wire names
just config template --palette cute --face-geometry chibi > STACKCHAN.RON
just config validate STACKCHAN.RON                        # exits non-zero on a bad file
```

## Firmware update

### `POST /firmware/update`

The body is a signed SCFW image with at most 4 MiB of payload:

```
magic "SCFW" (4) | version u32 BE (4) | payload_len u32 BE (4)
payload[payload_len] | Ed25519 signature (64, over the payload only)
```

The device checks the signature against the Ed25519 public key baked
in at build time (`CONFIG_APP_OTA_PUBLIC_KEY` in `sdkconfig.defaults`,
64 hex chars; empty compiles OTA out and the route answers 503),
writes the payload to the OTA slot it isn't running, arms it as a
trial boot, answers `200`, and reboots about 200 ms later.

| Code | Meaning |
|------|---------|
| 200  | Image verified and flashed; the device reboots into it |
| 400  | Truncated body or bad SCFW framing |
| 401  | Missing or wrong bearer token, or no `auth.token` configured |
| 403  | Signature doesn't match the device's public key |
| 409  | Another update is already in flight |
| 413  | Body larger than 12 B framing + 4 MiB payload + 64 B signature |
| 500  | Flash write failed |
| 503  | Built with an empty `CONFIG_APP_OTA_PUBLIC_KEY` |

### Signing a firmware image

Signing happens on the host with `tools/ota_image.py` (Python 3 stdlib
+ the `openssl` CLI with Ed25519). The payload is the built application
image — `build/stackchan-pure.bin` in this tree (pass whatever
`./build.sh build` produced). The private key never enters the repo.

```sh
# One-time: dev keypair. Private key stays at ~/.config/stackchan/ota.key (0600).
python3 tools/ota_image.py keygen ~/.config/stackchan/ota.key

# 64-hex public key -> set in sdkconfig.defaults:
python3 tools/ota_image.py pubkey ~/.config/stackchan/ota.key
#   CONFIG_APP_OTA_PUBLIC_KEY="<hex>"   (then: rm sdkconfig && ./build.sh build)

# Sign the current app image and self-verify it end to end:
python3 tools/ota_image.py sign ~/.config/stackchan/ota.key build/stackchan-pure.bin ota.scfw
python3 tools/ota_image.py verify <pubkey_hex> ota.scfw
```

`sign` self-verifies the exact bytes it writes (openssl raw-Ed25519
check over the payload), and `tests/test_ota_image.sh` (wired into
`tests/run_host_tests.sh`, skipped when openssl/Ed25519 is unavailable)
cross-checks the signer against `sc_ed25519_verify`, the same TweetNaCl
verifier the firmware runs, plus two negatives (tampered signature,
wrong key).

`sdkconfig.defaults` currently carries a **dev/test key** (marked in a
comment); replace it with the production public key before a release
build and re-derive `sdkconfig`.

Pushing to a device (token route, always-auth):

```sh
curl -fsS -X POST -H "Authorization: Bearer $STACKCHAN_TOKEN" \
     -H 'Content-Type: application/octet-stream' \
     --data-binary @ota.scfw http://stackchan.local/firmware/update
```

After the reboot the new image runs as a trial. `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`
(`sdkconfig.defaults`) makes the bootloader mark the freshly written slot
`ESP_OTA_IMG_NEW` / `PENDING_VERIFY`; if the app panics within 60 seconds the
bootloader marks that slot `ABORTED` on the next reset and boots the previous
valid slot (the app also keeps an RTC trial record and asks the bootloader to
switch back explicitly). Once the window passes without a panic, the slot is
confirmed in otadata (`esp_ota_mark_app_valid_cancel_rollback`). `GET /health`
reports the running slot as `ota_slot` (`0` or `1`) and the trial state as
`ota_image` (`trial`, `confirmed`, or `unknown`). A hang that never panics
isn't rolled back; reflash over USB. Rollback is a bootloader option, so a
device must be flashed with a bootloader built with rollback enabled (a
`POST /firmware/update` only rewrites the app slot).

A device only accepts images signed by the key its running firmware
was built with, so the firmware you push must have been built with
the public key matching the one you sign with.

## Status codes

| Code | Where it shows up                                                  |
|------|---------------------------------------------------------------------|
| 200  | GET responses, dashboard, successful PUT                            |
| 202  | POST `/restart` / `/factory-reset` / `/camera/capture` accepted (async reboot / SD write) |
| 204  | POST `/emotion` / `/look-at` / `/reset` / `/volume` / `/mute` / `/crash/clear` on success |
| 400  | Malformed JSON, missing required fields, unknown field, invalid emotion / phrase / locale, `volume.level > 100`, validation failure on PUT `/settings`, truncated OTA body |
| 401  | **Always-auth route** (`/restart`, `/factory-reset`, `/firmware/update`, `/settings/backup`) called with no configured token, a missing / non-Bearer `Authorization` header, or a wrong token |
| 403  | POST `/firmware/update` signature mismatch                          |
| 404  | Path not in the matcher                                             |
| 405  | Method not allowed                                                  |
| 408  | POST `/firmware/update` upload stalled past the 120 s wall-clock cap |
| 409  | POST `/firmware/update` while another update is in flight           |
| 413  | Request body exceeds `MAX_BODY_BYTES` (1024), or the OTA cap on POST `/firmware/update` |
| 431  | Headers exceed `REQUEST_BUF_BYTES` before `\r\n\r\n` is reached     |
| 500  | SD write failed during PUT `/settings`; flash write failed during POST `/firmware/update` |
| 503  | PUT `/settings` with no SD; GET `/settings` before the config snapshot is loaded; no free SSE subscriber slot; POST `/firmware/update` on a build without OTA |

Error responses have `Content-Type: text/plain` with a single-line
reason — operators triage from `defmt` boot logs, the HTTP body is
just a hint.

## Dashboard

`GET /` returns a self-contained HTML page embedded in the firmware
binary via `include_bytes!` (built from `web/` — SolidJS + Vite
single-file bundle, not the Rust `dashboard.html`). Vanilla DOM +
`fetch`, no framework, no external CDN. The dashboard:

- Polls `GET /state` once per second for live state (one-shot SSE
  semantics; no held `EventSource`).
- Has a button per emotion (POST `/emotion` with a 30 s hold).
- Renders pan/tilt sliders that POST `/look-at` on release.
- Volume slider (POST `/volume` with a 250 ms client-side debounce
  so dragging doesn't burn an SD write per pointer move) and a mute
  toggle (POST `/mute`).
- Loads `/settings` into an editable form; submits PUT `/settings`
  on save and surfaces the `reboot_required` hint via toast.

To customise it, edit the HTML in
[`crates/stackchan-firmware/src/net/dashboard.html`](https://github.com/andymai/stackchan-kai/tree/main/crates/stackchan-firmware/src/net/dashboard.html)
and re-flash. Embedding via `include_bytes!` instead of serving from
SD is intentional: the dashboard works on a card-less device.

## Auth

Only the four sensitive routes are **always-auth**: `POST /restart`,
`POST /factory-reset`, `POST /firmware/update`, and
`GET /settings/backup` (unredacted config). They require a configured
non-empty `auth.token` and a matching `Authorization: Bearer <token>`;
missing header, wrong token, or no configured token all answer `401`.
Every other route — all GET reads, `PUT /settings`, `POST /emotion`,
`/look-at`, `/speak`, `/volume`, `/behavior`, `/dance`, `/boot/mode`,
… — is **token-free** on the LAN, both with and without a configured
token: a token must not turn every playback or animation button into a
`401` prompt. `POST /boot/mode` only requests a mode and does not
reboot, so it stays open; pair it with the gated `POST /restart`.

The token is stored in `auth.token` of the persisted config and read
on demand into a snapshot the HTTP handler consults on each request.
Empty token (default) leaves the everyday routes open and keeps the
four sensitive routes gated (`401`). The always-auth policy table lives
in `components/app_web/app_web_auth.c` (`WEB_ALWAYS_AUTH`); the route
table in `app_web.c` carries no auth fields. Compare is constant-time across
the byte length so a co-located attacker can't leak the token byte by
byte through timing — though on a LAN, network jitter dominates any
sub-microsecond difference.

```
$ curl -X POST http://stackchan.local/restart
HTTP/1.1 401 Unauthorized
unauthorized

$ curl -X POST http://stackchan.local/restart \
       -H 'Authorization: Bearer s3cret'
HTTP/1.1 202 Accepted
rebooting

$ curl -X POST http://stackchan.local/emotion \
       -H 'Content-Type: application/json' \
       -d '{"emotion":"happy"}'
HTTP/1.1 204 No Content
```

To enable auth on a fresh kit:

```
$ curl -X PUT http://stackchan.local/settings \
       -H 'Content-Type: application/json' \
       -d '{"wifi":{...},"mdns":{...},"time":{...},
            "auth":{"token":"s3cret"}}'
$ # reboot the device — Wi-Fi keeps the boot config until restart
```

The dashboard at `GET /` holds the token in `localStorage` and, on the
first `401` from an always-auth route, shows an in-app `AuthDialog`
(replacing the old `window.prompt`) that stores the typed token and
retries the request once. `ConnStatus` derives an auth-readiness row
(`off` / `ready` / `token needed`) from `GET /settings`'s `auth.token`
field plus the browser's stored token. A freshly configured browser
keeps writing without re-prompting until the device reboots.

## Security

What's covered:

- LAN scope (port 80 binds to `0.0.0.0`; reachable inside the
  network the device joined).
- Bearer-token gate on the four always-auth routes (`/restart`,
  `/factory-reset`, `/firmware/update`, `/settings/backup`); the
  everyday interaction routes are intentionally token-free on the LAN.
- PSK and auth-token redaction on `GET /settings`.
- Atomic SD writeback for `PUT /settings`.

What isn't:

- **No TLS.** Tokens cross the wire in cleartext. A network
  observer on the same broadcast domain can capture and replay.
- **No rate limiting.** A misconfigured client can hammer `401`s
  without throttling.
- **No replay protection.** A captured request can be re-sent.
- **No CSRF protection on the dashboard.** Any page on the same
  LAN that can fetch the dashboard can also drive writes through
  the operator's browser.

These are acceptable for a desktop toy on a trusted home LAN and
explicitly out of scope for v0.x. If you put Stack-chan on an
untrusted network, fence it off.

## Worker pool sizing

The HTTP layer spawns a fixed pool of worker tasks
(`HTTP_WORKER_COUNT` in
[`net/http.rs`](https://github.com/andymai/stackchan-kai/tree/main/crates/stackchan-firmware/src/net/http.rs)).
Each worker holds its own rx/tx buffers and accepts one connection
at a time. The C firmware serves `/state/stream` from the same
single-task `httpd_thread` and returns immediately, so no worker is
held by a stream; `/state/ws` is capped at `WS_MAX_TASKS` concurrent
connections (each its own task), and ordinary GET / POST / PUT requests
free the worker on response close.

## Related

- [Behavior flags](behavior.md) — operator-visible fields persisted
  through `PUT /settings`.
- [Signal channels](https://github.com/andymai/stackchan-kai/blob/main/docs/signals.md) — the typed `Signal<…, T>` plumbing
  the render task drains before each `/state` snapshot; SSE uses
  `PubSubChannel` for multi-subscriber `/state/stream` fan-out.
- [Sidecar agent](sidecar.md) — the agent that lives outside the
  firmware and talks to it over HTTP.
- [Dance choreography](dance.md) — wire format for the `POST /dance`
  keyframe stream.
