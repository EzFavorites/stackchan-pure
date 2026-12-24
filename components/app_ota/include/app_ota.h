#pragma once

#include <esp_err.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Mirrors crates/stackchan-firmware/src/ota.rs + crates/stackchan-net/src/ota.rs.
 *
 * SCFW image layout (big-endian header):
 *   magic "SCFW" (4) | version u32 BE (4) | payload_len u32 BE (4)
 *   payload[payload_len] | Ed25519 signature (64)
 * The signature covers the payload only. OTA is compiled in only when a
 * 64-hex-char Ed25519 public key is configured via CONFIG_APP_OTA_PUBLIC_KEY;
 * otherwise POST /firmware/update answers 503 like Rust's ota_enabled()==false.
 */

#define APP_OTA_HEADER_LEN        12u
#define APP_OTA_SIGNATURE_LEN     64u
#define APP_OTA_MAX_PAYLOAD_BYTES (4u * 1024u * 1024u)
#define APP_OTA_MAX_REQUEST_BYTES (APP_OTA_HEADER_LEN + APP_OTA_MAX_PAYLOAD_BYTES + APP_OTA_SIGNATURE_LEN)
#define APP_OTA_TRIAL_WINDOW_MS   60000u

typedef enum {
    APP_OTA_OK = 0,
    APP_OTA_DISABLED,
    APP_OTA_FLASH_UNAVAILABLE,
    APP_OTA_BAD_IMAGE,
    APP_OTA_BAD_SIGNATURE,
    APP_OTA_FLASH_ERROR,
} app_ota_result_t;

typedef enum {
    APP_OTA_IMG_CONFIRMED = 0,
    APP_OTA_IMG_TRIAL = 1,
    APP_OTA_IMG_UNKNOWN = 2,
} app_ota_image_t;

/// True iff CONFIG_APP_OTA_PUBLIC_KEY is a valid 64-char hex key.
bool app_ota_enabled(void);

/// Image state of the running slot for GET /health's `ota_image`.
app_ota_image_t app_ota_boot_image(void);

/// Running OTA slot index (0 = ota_0, 1 = ota_1) or -1 when unknown.
int app_ota_running_slot(void);

/// Snapshot running slot + trial state at boot. When `crashed_last_boot`
/// and the running slot was still in its post-OTA trial window, switch the
/// boot partition back to the previous slot and restart (never returns in
/// that case). Call after the crash log has been persisted.
void app_ota_check_boot_image(bool crashed_last_boot);

/// Spawn the 60 s trial-confirmation task when the running image is in
/// trial. No-op otherwise.
void app_ota_confirm_after_trial(void);

/// Parse + verify an SCFW image and stream the payload into the inactive
/// OTA slot, arming it for a trial boot. The caller is responsible for
/// sending the HTTP response and restarting.
app_ota_result_t app_ota_perform_update(const uint8_t *body, size_t len);

#ifdef __cplusplus
}
#endif
