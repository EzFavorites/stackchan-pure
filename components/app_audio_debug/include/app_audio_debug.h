#pragma once

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Start the UDP audio debug tee if behavior.audio_debug_udp_target is set.
/// Empty/invalid target logs and leaves the task idle.
esp_err_t app_audio_debug_init(void);

#ifdef __cplusplus
}
#endif
