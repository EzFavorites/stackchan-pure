#pragma once

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/// ESP-SR WakeNet wake word, enabled by `behavior.wake_word_enabled`.
///
/// Registers a raw mic frame listener on the audio RX path and detects the
/// configured WakeNet model. A detection converges with the operator path:
/// it fires `app_core_listen(WAKE_POST_CAPTURE_MS)`, so `POST /listen` and
/// the wake word share one capture + sidecar pipeline.
///
/// When `wake_word_enabled` is false (the default) the task is not started
/// and no mic frames are consumed.
esp_err_t app_wake_word_init(void);

#ifdef __cplusplus
}
#endif
