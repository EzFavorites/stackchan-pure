#pragma once

#include <esp_err.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Callback for the sidecar reply outcome (wired by app_core to the
/// avatar snapshot's last_reply field).
typedef void (*app_sidecar_reply_cb_t)(bool ok, const char *text);

/// Start the sidecar task (capture + HTTP round-trip). Idempotent.
esp_err_t app_sidecar_init(void);

/// Register the last_reply sink before/after init (safe any time).
void app_sidecar_set_reply_cb(app_sidecar_reply_cb_t cb);

/// Trigger a listen capture of `duration_ms` (latest-wins). No-op when
/// behavior.agent_sidecar_url is empty or the task is not running.
void app_sidecar_trigger_listen(uint32_t duration_ms);

#ifdef __cplusplus
}
#endif
