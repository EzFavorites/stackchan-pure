#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Pure head-motion math (jerk-limited S-curve + idle drift selection).
 *
 * Extracted from app_head.c so the trajectory/phasing maths is host-
 * testable (tests/test_head_planner.c): no ESP-IDF, no FreeRTOS, no
 * hardware. The head task supplies the axis state and the tick dt; the
 * planner only advances the state and selects goals.
 *
 * Limits are per-move constants chosen to bound servo whine:
 *   active : vmax=80°/s  amax=300°/s²  jmax=1500°/s³
 *   idle   : vmax=20°/s  amax=120°/s²  jmax=500°/s³
 * Start/stop acceleration is continuous (jerk-limited); endpoints settle
 * at zero velocity AND zero acceleration (no step in the commanded pose).
 */

/* Axis motion state (degrees, deg/s, deg/s²). */
typedef struct {
    float pos;
    float vel;
    float acc;
} head_axis_t;

/* S-curve motion profile params. */
typedef struct {
    float max_v;   /* deg/s  */
    float max_a;   /* deg/s² */
    float max_j;   /* deg/s³ */
} head_motion_profile_t;

extern const head_motion_profile_t HEAD_PROFILE_ACTIVE;
extern const head_motion_profile_t HEAD_PROFILE_IDLE;

/* Settle window: snap to target when within these bounds and at rest. */
#define HEAD_SETTLE_POS_DEG 0.02f
#define HEAD_SETTLE_VEL_DEGS 0.05f

/* Advance one axis one dt toward `target` under the given limits.
 * Returns the new position. The axis state is updated in place. Guarantees
 * |jerk| <= max_j, |acc| <= max_a, |vel| <= max_v (within the step
 * integration) and a smooth stop at `target` (pos==target, vel=0, acc=0).
 * `dt` must be > 0. A non-finite target holds the current position. */
float head_axis_step(head_axis_t *a, float target, float dt,
                     const head_motion_profile_t *profile);

/* True once the axis has settled at `target` (within position/velocity
 * tolerance and zero acceleration). */
bool head_axis_settled(const head_axis_t *a, float target);

/* ---- Idle drift ----------------------------------------------------
 * Post-grace idle: every IDLE_MIN..IDLE_MAX ms pick a SMALL RELATIVE drift
 * from the current pose (pan ±IDLE_PAN_DEG, tilt 0..IDLE_TILT_DEG) and
 * then return smoothly (ping-pong), never an absolute random jump. */

#define HEAD_IDLE_PAN_MAX_DEG 4.0f
#define HEAD_IDLE_TILT_MAX_DEG 4.0f
#define HEAD_IDLE_INTERVAL_MIN_MS 8000u
#define HEAD_IDLE_INTERVAL_MAX_MS 15000u

/* Pick the next idle target. `out_pan`/`out_tilt` are absolute and clamped
 * to [pan_min,pan_max] / [tilt_min,tilt_max]. The drift is at most
 * IDLE_PAN_MAX_DEG / IDLE_TILT_MAX_DEG from `cur_*`; `dir` >= 0 drifts out
 * (+), < 0 drifts back (−), so the head ping-pongs instead of jumping.
 * `rand` supplies a uniform unsigned source (esp_random on device). */
void head_idle_target(float cur_pan, float cur_tilt, int dir,
                      uint32_t (*rand)(void),
                      float *out_pan, float *out_tilt,
                      float pan_min, float pan_max,
                      float tilt_min, float tilt_max);

/* Pick the next idle interval (ms) uniformly in [min_ms, max_ms]. */
uint32_t head_idle_interval(uint32_t min_ms, uint32_t max_ms,
                            uint32_t (*rand)(void));
/* SCSCL move window for one timed pose write, derived from the step the
 * planner actually asked for. The servo must not be asked to cover
 * `delta_deg` faster than `max_v` deg/s even when a target jump slips
 * through (a wrong trim, a stall re-anchor, an SD-less boot): a big step
 * is spread over a proportional `move_time_ms` and capped by a nonzero
 * `moving_speed` (0 in SCSCL means MAXIMUM speed — that is the full-speed
 * dash that sags the rail and drops the USB-Serial link). Fills
 * `*move_time_ms` (>= min_ms, <= HEAD_MOVE_TIME_MAX_MS) and
 * `*moving_speed` (counts per 20 ms, >= 1). */
#define HEAD_MOVE_TIME_MAX_MS 2000u
#define HEAD_MOVE_SPEED_MIN_COUNTS 1u

void head_step_window(float delta_deg, float max_v, uint16_t min_ms,
                      float counts_per_degree,
                      uint16_t *move_time_ms, uint16_t *moving_speed);

/* True while `now` is inside the boot/wake grace window. */
static inline bool head_in_grace(uint32_t now, uint32_t grace_until)
{
    return (int32_t)(now - grace_until) < 0;
}

#ifdef __cplusplus
}
#endif
