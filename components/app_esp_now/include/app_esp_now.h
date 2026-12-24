#pragma once

#include <esp_err.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Start the ESP-NOW task from the `esp_now` block in STACKCHAN.RON
/// (`enabled` / `pmk_hex` / `peer_mac` / `lmk_hex` / `channel`).
///
/// Mirrors Rust `crates/stackchan-firmware/src/net/esp_now.rs`:
///   - RX: validate STKC frames, allowlist by static peer MAC or an open
///     pairing window (app_avatar_pairing_active), dispatch RemoteCommand
///     kinds through app_core / app_audio.
///   - TX: broadcast PoseMirror (200 ms tick, >0.5 deg delta) plus a 1 Hz
///     Heartbeat; broadcast MAC ff:ff:ff:ff:ff:ff, unencrypted.
///
/// Boots inert (no task, no radio calls) when `esp_now.enabled` is false.
/// Safe to call before/without Wi-Fi connected; the task waits for frames.
esp_err_t app_esp_now_init(void);

/// True once the ESP-NOW task is running (for diagnostics / /state).
bool app_esp_now_active(void);

#ifdef __cplusplus
}
#endif
