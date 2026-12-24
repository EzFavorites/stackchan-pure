#pragma once

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Start the touch/button poller (16 ms touch, 50 ms AXP2101 power key) and
/// the IR NEC decode task. Mirrors Rust touch.rs / button.rs / ir.rs.
esp_err_t app_input_init(void);

/// Trigger the same tap path as a touchscreen tap / power-key short press
/// (wake from sleep, camera-mode capture request, or emotion cycle).
void app_input_tap(void);

#ifdef __cplusplus
}
#endif
