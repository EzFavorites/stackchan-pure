#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Pure head-motion math (jerk-limited S-curve).
 *
 * Extracted from app_head.c so the trajectory/phasing maths is host-
 * testable (tests/test_head_planner.c): no ESP-IDF, no FreeRTOS, no
 * hardware. The head task supplies the axis state and the tick dt; the
 * planner only advances the state.
 *
 * Limits are per-move constants chosen to bound servo whine:
 *   active : vmax=80°/s  amax=300°/s²  jmax=1500°/s³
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

/* Move window for one timed pose write, derived from the step the planner
 * actually asked for. SCSCL addr 44 "Running time" is honoured only when addr
 * 46 "Running speed" is 0 (time control), so the servo must never be asked
 * to cover `delta_deg` faster than `max_v` deg/s when a target jump slips
 * through (a wrong trim, a stall re-anchor, an SD-less boot): a big step is
 * spread over a proportional `move_time_ms` (t = d / v), while the caller
 * sends moving_speed 0. Fills `*move_time_ms` (>= min_ms, <= HEAD_MOVE_TIME_MAX_MS). */
#define HEAD_MOVE_TIME_MAX_MS 2000u

void head_step_window(float delta_deg, float max_v, uint16_t min_ms,
                      uint16_t *move_time_ms);

#ifdef __cplusplus
}
#endif
