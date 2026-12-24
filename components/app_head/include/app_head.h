#pragma once

#include <esp_err.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Default remote hold window (mirrors stackchan_net::http_command::DEFAULT_HOLD_MS).
#define APP_HEAD_DEFAULT_HOLD_MS 30000u

/// Init UART SCSCL bus, enable torque, start the 50 Hz motion-planner task.
/// No goal pose is written at init: the task first reads the live encoder
/// and anchors the planner there before any motion is commanded.
esp_err_t app_head_init(void);

/// Aim at pan/tilt degrees and hold for `hold_ms` (0 = release immediately).
void app_head_look_at(float pan_deg, float tilt_deg, uint32_t hold_ms);

/// Immediate target without touching the hold timer (legacy call sites).
void app_head_set_target(float pan_deg, float tilt_deg);

/// Dance-player override: while `active`, the dance pose drives the head and
/// takes priority over the hold/idle target.
/// Tracker-pose override: while `active`, the camera-tracker target drives
/// the head, taking priority over hold/idle but below the dance player.
/// Cleared automatically when tracking is released (see app_camera).
void app_head_set_track_pose(bool active, float pan_deg, float tilt_deg);

void app_head_set_dance_pose(bool active, float pan_deg, float tilt_deg);

/// Operator zero-point offsets (added after core clamping, before servo map).
void app_head_set_offsets(float yaw_offset_deg, float tilt_offset_deg);
void app_head_get_offsets(float *yaw_offset_deg, float *tilt_offset_deg);

/// Current commanded pose (pre-offset, clamped to the core safe range).
void app_head_get_target(float *pan_deg, float *tilt_deg);

/// Last measured encoder pose from the 1 Hz supervision poll (valid=false
/// until the first successful feedback read).
void app_head_get_actual(bool *valid, float *pan_deg, float *tilt_deg);

/// Auto torque release after this many ms idle (0 = keep torque on).
void app_head_set_auto_torque_release_ms(uint32_t ms);

/// Enter/leave sleep: sleep disables holding torque (head goes limp).
void app_head_set_sleeping(bool sleeping);

/// Release holds/overrides and return to neutral.
void app_head_reset(void);

/// Enable/disable holding torque explicitly (also clears the auto-release latch).
esp_err_t app_head_set_torque(bool enabled);

/// Master servo switch. When disabled the head task never touches the bus:
/// if the switch is off at boot the servo UART is not even initialised, and
/// any commanded pose is ignored (the head stays limp and silent). Enabling
/// lazily initialises the bus, restores torque and re-anchors from feedback.
void app_head_set_enabled(bool enabled);
bool app_head_enabled(void);

#ifdef __cplusplus
}
#endif
