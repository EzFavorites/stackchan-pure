---
title: Behavior flags — operator reference
---

# Behavior flags

> 迁移自 [andymai/stackchan-kai](https://github.com/andymai/stackchan-kai)，在 stackchan-pure 独立维护。
> 本文描述的外部契约与行为语义在 C 固件中保持一致；C 实现与差异见 [ARCHITECTURE.md](ARCHITECTURE.md) 与 [GAP-VS-RUST.md](GAP-VS-RUST.md)。
> 文中出现的上游 Rust 路径/命令为来源参考。

`STACKCHAN.RON`'s `behavior:` block gathers the firmware's opt-in
surfaces: visual overlays, motor-saver timing, sidecar URLs,
wake-word knobs. The block is optional — leave it out entirely and
every flag falls back to the defaults below, all chosen so a stock
device boots into a quiet desk-toy posture (no chimes, no toasts,
no battery icon, no agent, motors held).

The source of truth is [`BehaviorConfig`](https://github.com/andymai/stackchan-kai/blob/main/crates/stackchan-net/src/config.rs)
in `stackchan-net`. New fields land there with their own doc comment;
this page is a thin operator reference, kept in sync via PR review
rather than as a separate process. When a field's behavior is rich
enough to warrant its own page (e.g. audio debug, sidecar), the
**Notes** column links to it.

## Reference

| Field | Type | Default | Reboot? | Notes |
|---|---|---|---|---|
| `soliloquy_enabled` | bool | `false` | live | Writes random soliloquy lines into `face.bubble`. Bubble TTL is fixed; no audio playback in this iteration. |
| `hourly_chime_enabled` | bool | `false` | live | Plays a short chirp at the top of every wall-clock hour. Waits for SNTP sync before scheduling. |
| `battery_icon_enabled` | bool | `false` | live | Small battery glyph top-left of the face. Quantised at the source so a 1 % change does not redraw. |
| `toast_overlay_enabled` | bool | `false` | live | Bottom-of-screen toast band for warn / error events (`POST /toast`, `crate::toast::push`, MCP `push_toast`). 3 s TTL. |
| `led_enabled` | bool | `true` | live | LED ring master switch. `false` extinguishes the ring immediately and stops every LED output (steady emotion ring, listen override, dance RGB keyframes); `true` restores it. |
| `led_brightness` | 0–100 | `40` | live | Peak LED ring brightness. `peak = round(pct * 255 / 100)` (default 40 → 102, the legacy hard-coded peak); the breath envelope keeps a 0.6× peak trough and `surprised` holds a flat peak. `0` = fully dark. Applies to all LED output (steady / listen / dance RGB). |
| `lcd_enabled` | bool | `true` | live | LCD master switch. `false` turns the backlight off and pauses every panel blit (avatar face + camera preview); servo / audio / network / HTTP keep running. `true` restores the backlight to `lcd_backlight` and forces a full redraw. |
| `lcd_backlight` | 0–100 | `60` | live | LCD backlight brightness percent (0–100). Applied immediately when `lcd_enabled` is on; stored when off and applied on re-enable. |
| `servo_enabled` | bool | `false` | live | Master servo switch (default OFF; owner: no default/auto path may enable the head — a fresh or field-less RON boots with the head disabled). `false` disables the head: control commands (motion targets) are ignored and torque is dropped (if the bus is up), **but the servo rail stays powered and the bus stays initialised** so the live encoder pose remains readable — `head_actual` on `GET /state` reports the real angle, and `GET /hardware/status` still shows `servo_power.enabled=true`. The head task polls `PRESENT_POSITION_L` at 1 Hz read-only and never writes a pose / anchor while disabled. If off at boot the bus is brought up read-only (no torque). `true` restores torque and re-anchors from feedback before any motion. Mirrored as `servo_power.enabled` on `GET /hardware/status`. |
| `camera_follow_enabled` | bool | `true` | live | Camera tracking / face-cascade drives the head and avatar gaze, but only while the bot is awake (WAKE/CAMERA 2选1, both share core 1): a preview stream (`camera_mode`) while asleep still blits the LCD but does not run the tracker or drive the head/gaze. `false` releases the tracking hold so the head returns to idle, forgets the latch + engagement hysteresis, publishes a neutral gaze perception, and stops calling `app_head_set_track_pose`; preview / capture still run. |
| `auto_torque_release_ms` | u32 | `0` | live | Idle window after which SCServo holding torque releases. `0` keeps torque on continuously (v0.1.0 behavior). Useful for units that sit idle for hours. |
| `audio_debug_udp_target` | `"host:port"` | empty | live | UDP tee of the microphone stream. Bench-only — see [audio-debug](audio-debug.md). |
| `agent_sidecar_url` | URL | empty | live | HTTP target for push-to-talk audio. Empty disables the agent task. See [sidecar](sidecar.md) for the wire protocol and [voice](voice.md) for the end-to-end loop. |
| `agent_sidecar_token` | string | empty | live | Bearer token for the sidecar. Wire-redacted in `GET /settings` exactly like `wifi.psk` and `auth.token`. |
| `follower_leader_hostname` | string | empty | live | Bare first label of another Stack-chan to mimic via mDNS (e.g. `"kitchen-cat"`, not `"kitchen-cat.local"`). Empty disables follower mode. |
| `wake_word_enabled` | bool | `false` | **reboot** | Runs on-device wake-word detection. Models ship in the firmware (ESP-SR `WakeNet`); no SD file needed. |
| `wake_word_model` | string | empty | **reboot** | Packed `wn9` model directory. Empty (default) selects `wn9_hiesp` ("Hi, ESP"); the other packed model is `wn9_xiaotexiaote_tts2`. ≤ 32 bytes of `[A-Za-z0-9_]`. |
| `persona_name` | string | empty | live | Persona slug advertised to the sidecar via `X-Persona-Name`. Empty leaves the header off (sidecar default persona). ≤ 64 bytes, no control chars / path separators. |

**LED ring hardware note**: the ring is driven by the PY32 co-processor's
on-chip WS2812 engine on expander **pin 13** (the WS2812 data line). The pin
must be configured output + pull-up + push-pull, the LED count fixed via
`setLedCount(12)` (`REG_LED_CFG` bits 0–5), then a 200 ms settle and a clear
to a known-dark start — without this the data line stays in its reset
input / high-impedance mode and the ring stays dark even though every I2C
write succeeds. Each refresh clears bit 6 (`REG_LED_CFG`) and re-sets it to
guarantee a clean 0→1 latch edge (`bsp_py32_set_leds`). `led_brightness`
is clamped to 0–100 and the percent→peak conversion saturates (no overflow).

Reboot semantics: every field marked **live** takes effect on the
next render frame (`PUT /settings` immediately signals the relevant
task). Fields marked **reboot** are read once at task spawn and need
a power-cycle or `POST /restart` to pick up the new value. `PUT /settings`
echoes `{"reboot_required": <bool>}` so operators don't have to
remember the table.

## Workflows

### Edit + apply via the dashboard

Open `http://<hostname>.local/` in a LAN browser; the embedded
dashboard surfaces the same `behavior:` block as form fields,
posts via `PUT /settings`, and shows `reboot_required: true` as a
banner when relevant.

### Edit + apply via the SD card

Power off the avatar, mount the SD card on the host, edit
`/STACKCHAN.RON` directly, eject, power on. RON is more permissive
about formatting than JSON — multi-line values, trailing commas,
comments are all fine. The firmware re-validates on boot; a malformed
file falls back to the offline defaults and logs the failure over
USB-Serial-JTAG.

### Edit + apply via curl

```sh
# Round-trip the current config (PSK + tokens redacted as "***")
curl -sS http://stackchan.local/settings > settings.json
$EDITOR settings.json
curl -sS -X PUT --data-binary @settings.json \
    -H 'Content-Type: application/json' \
    http://stackchan.local/settings
```

The redacted `"***"` sentinel echoes back unchanged on `PUT` and
the firmware substitutes the persisted value — leave `wifi.psk`,
`auth.token`, `behavior.agent_sidecar_token`, and the `esp_now.*_hex`
fields alone unless you actually want to rotate them.

### Confirm what the firmware actually has

```sh
curl -sS http://stackchan.local/settings | jq .behavior
```

`GET /settings` is authoritative for the persisted config. Live
task state (e.g. whether the wake-word task actually loaded the
model file) shows up in defmt logs over USB-Serial-JTAG; the HTTP
control plane doesn't currently mirror task health back as
structured data.

## Adding a new behavior field

Three files change in lockstep:

1. **`crates/stackchan-net/src/config.rs`** — add the field to
   `BehaviorConfig` with a doc comment, then update `Default` so
   omitting the block keeps the new field's default consistent
   with the in-parser fallback.
2. **`crates/stackchan-net/src/bare.rs` + `bare_json.rs`** — render
   + parse arms with a duplicate-key guard. Both backends have a
   `parse_behavior` test fixture; extend both.
3. **`crates/stackchan-firmware/src/net/http.rs`** — if the field
   is read once at boot (task spawn time), add it to `requires_reboot`.
   If the field has invalid values, extend `validate()` in
   `stackchan-net` with a typed `ConfigError` variant + a regression
   test for the rejection.

Greptile reliably flags missing `requires_reboot` entries and
missing `validate` guards — both have bitten this repo before
(see PRs around #354 for the latest combined audit). When in doubt,
add both gates.

## Related

- [HTTP control plane](http.md) — full route surface; `PUT /settings`
  semantics and the redacted-field round trip.
- [Sidecar agent](sidecar.md) — wire protocol for
  `agent_sidecar_url` / `agent_sidecar_token`.
- [Voice agent onboarding](voice.md) — end-to-end flow for wake word
  + sidecar.
- [UDP audio debug](audio-debug.md) — receive recipe for
  `audio_debug_udp_target`.
