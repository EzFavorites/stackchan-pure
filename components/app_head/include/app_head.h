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
/// takes priority over the held goal.
/// Tracker-pose override: while `active`, the camera-tracker target drives
/// the head, taking priority over the held goal but below the dance player.
/// Cleared automatically when tracking is released (see app_camera).
void app_head_set_track_pose(bool active, float pan_deg, float tilt_deg);

void app_head_set_dance_pose(bool active, float pan_deg, float tilt_deg);

/// Operator zero-point offsets (added after core clamping, before servo map).
void app_head_set_offsets(float yaw_offset_deg, float tilt_offset_deg);
void app_head_get_offsets(float *yaw_offset_deg, float *tilt_offset_deg);

/// Current commanded pose (pre-offset, clamped to the core safe range).
void app_head_get_target(float *pan_deg, float *tilt_deg);

/// Last measured encoder pose from the 1 Hz poll (valid=false until the
/// first successful feedback read). Polls run while the master switch is
/// on and while it is off (read-only), so a disabled head still reports its
/// real pose; valid stays false only while the bus is down.
void app_head_get_actual(bool *valid, float *pan_deg, float *tilt_deg);

/// Auto torque release after this many ms idle (0 = keep torque on).
void app_head_set_auto_torque_release_ms(uint32_t ms);

/// Enter/leave sleep: sleep disables holding torque (head goes limp).
void app_head_set_sleeping(bool sleeping);

/// Release holds/overrides and return to neutral.
void app_head_reset(void);

/// Enable/disable holding torque explicitly (also clears the auto-release latch).
esp_err_t app_head_set_torque(bool enabled);

/// Master servo switch. When disabled the head task never writes to the bus:
/// torque stays off, every commanded pose is ignored and the head cannot move,
/// but the servo rail stays powered and the bus stays initialised so the live
/// encoder pose stays readable — the task polls it at 1 Hz read-only. Enabling
/// restores torque by re-anchoring from that feedback before any motion.
void app_head_set_enabled(bool enabled);
bool app_head_enabled(void);

#ifdef __cplusplus
}
#endif
