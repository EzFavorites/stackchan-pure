#pragma once

#include <esp_err.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "stackchan_desktop_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * BLE peripheral (NimBLE) for the P3d block. Ported from
 * `crates/stackchan-firmware/src/ble/server.rs`.
 *
 * Services exposed beyond the auto-built GAP:
 *   1. Device Information 0x180A — manufacturer / model / fw revision.
 *   2. Battery 0x180F — level 0x2A19, read + notify (1 Hz).
 *   3. Stack-chan 8a1c0001-... — emotion byte, read + notify.
 *   4. Audio 8a1c0020-... — volume + mute, read + write + notify.
 *   5. Avatar control 8a1c0030-... — write-only emotion/look/reset/speak.
 *   6. View 8a1c0040-... — camera_mode (rw+notify) + camera_capture (w).
 *   7. Provisioning 8a1c0010-... — SSID (rw) + PSK (w); PSK write commits.
 *   8. BluFi 0xFFFF — write 0xFF01 + notify 0xFF02 (ESP provisioning).
 *   9. Nordic UART 6e400001-... — NUS RX (w) + TX (notify) carrying the
 *      newline-delimited desktop protocol (see app_desktop protocol).
 *
 * Control writes (audio + avatar) require an encrypted-and-authenticated
 * link (passkey bond); unauthenticated writes are rejected with
 * INSUFFICIENT_AUTHENTICATION. Provisioning/BluFi writes follow the
 * accept-then-commit posture of the Rust reference.
 *
 * Passkey events latch into the avatar so the render task can overlay
 * the 6-digit code (mirrors ble::PASSKEY_DISPLAY).
 */

/// Start the NimBLE host + GATT server + advertise/connect/serve loop.
/// Non-blocking: spawns the NimBLE host task. Returns ESP_OK when the
/// host is up; the loop runs to device lifetime.
esp_err_t app_ble_init(void);

/// True once the BLE host is initialised and advertising.
bool app_ble_active(void);

/// Current link security: true when encrypted + authenticated (bonded).
bool app_ble_authenticated(void);

/// Set the 6-digit passkey to display on the LCD (from the passkey
/// notification event). `passkey` is 0 when pairing fails / completes.
void app_ble_set_passkey(uint32_t passkey);

/// Current 6-digit passkey (0 = none). Used by the avatar render task
/// to overlay the pairing code on the LCD.
uint32_t app_ble_passkey(void);

/// BLE local device name (advertise + DIS). Defaults to "Stack-chan".
const char *app_ble_device_name(void);

/// Set the device name (persists to /sd/DEVICE.NAM + resets on the
/// desktop `cmd:"name"` path).
esp_err_t app_ble_set_device_name(const char *name);

/// Send a raw outbound NUS notification (newline-delimited JSON built by
/// the desktop control task). No-op when no desktop is connected.
void app_ble_desktop_send(const uint8_t *data, size_t len);

/// Current BLE connection state for the desktop StatusAck.
bool app_ble_desktop_connected(void);

/// Register a handler invoked with each complete, parsed inbound desktop
/// message. The handler runs in the NimBLE host task context (BLE RX);
/// keep it short — queue or copy, don't block. NULL disables.
typedef void (*app_ble_desktop_inbound_cb_t)(
    const stackchan_desktop_inbound_t *in);
void app_ble_set_desktop_inbound_cb(app_ble_desktop_inbound_cb_t cb);

/// Wipe all persisted bonds (NimBLE store). Mirrors the Rust
/// `bonds::save_all(&[])` path on `cmd:"unpair"`.
esp_err_t app_ble_clear_bonds(void);

/// Register a handler invoked with each raw BluFi provisioning frame
/// (one ATT write). Runs in the GATT access callback context; keep it
/// short. NULL disables. The app_blufi component registers its parser.
typedef void (*app_ble_blufi_rx_cb_t)(const uint8_t *data, size_t len);
void app_ble_set_blufi_rx_cb(app_ble_blufi_rx_cb_t cb);

/// Send a pre-built BluFi frame on the BluFi notify characteristic.
/// Called by the `app_blufi` handler; no-op when unconnected.
void app_ble_notify_blufi(const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif
