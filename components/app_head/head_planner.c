#include "head_planner.h"

#include <math.h>

/*
 * Pure jerk-limited (S-curve) axis planner + idle drift selection for the
 * head task. No ESP-IDF / FreeRTOS: host-testable (tests/test_head_planner.c).
 *
 * Why a jerk limit: the old trapezoid (vmax=120, amax=600) changed
 * acceleration instantaneously, so every boot / wake / idle goal made the
 * servo start at full command rate while the firmware re-anchored — the
 * audible "呲呲" whine. Jerk limiting keeps d(acc)/dt bounded so velocity
 * and acceleration are continuous at start and stop, and the pose
 * endpoint is reached at zero velocity AND zero acceleration.
 *
 * Steering law (per axis, per dt):
 *   v_allow = min(vmax, v_brake(remaining))  -- never faster than can stop
 *   a_des   = clamp((v_allow - vel)/dt, -amax, amax)
 *   acc    += clamp(a_des - acc, -jmax*dt, +jmax*dt)
 *   vel    += acc*dt;  pos += vel*dt + 0.5*acc*dt²
 */

const head_motion_profile_t HEAD_PROFILE_ACTIVE = {
    .max_v = 80.0f,
    .max_a = 300.0f,
    .max_j = 1500.0f,
};

const head_motion_profile_t HEAD_PROFILE_IDLE = {
    .max_v = 20.0f,
    .max_a = 120.0f,
    .max_j = 500.0f,
};

static float clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* Exact inverse of the jerk-limited S-curve stop distance: the fastest
 * speed from which a move can still stop within `dist`.
 *
 * For dist <= amax³/jmax² the whole profile is a pure jerk ramp (peak
 * acceleration never reaches the plateau): v = (j·d²)^(1/3). Above that
 * there is an acceleration plateau and d = v²/(2a) + v·a/(2j) gives
 * v = (-(a²/j) + sqrt((a²/j)² + 8·a·d)) / 2. */
static float v_brake_for(float dist, float amax, float jmax)
{
    if (dist <= 0.0f) return 0.0f;
    if (jmax <= 0.0f) return sqrtf(2.0f * amax * dist);
    float q = amax * amax / jmax;
    if (dist <= q * q) {
        return cbrtf(jmax * dist * dist);
    }
    return (sqrtf(q * q + 8.0f * amax * dist) - q) * 0.5f;
}

float head_axis_step(head_axis_t *a, float target, float dt,
                     const head_motion_profile_t *p)
{
    if (a == NULL || p == NULL) return 0.0f;
    if (!isfinite(target) || !isfinite(dt) || !(dt > 0.0f)) return a->pos;
    if (!isfinite(a->pos)) {
        a->pos = target;
        a->vel = 0.0f;
        a->acc = 0.0f;
        return a->pos;
    }
    if (!isfinite(a->vel) || !isfinite(a->acc)) {
        a->vel = 0.0f;
        a->acc = 0.0f;
    }

    float err = target - a->pos;
    float dist = fabsf(err);
    float dir = (err >= 0.0f) ? 1.0f : -1.0f;
    float jstep = p->max_j * dt;

    /* Hold: on the target with a small residual velocity. Freeze position
     * at the target and bleed acceleration off at the jerk limit, so the
     * final stop is smooth (never an instantaneous jerk spike). */
    if (dist <= HEAD_SETTLE_POS_DEG && fabsf(a->vel) <= HEAD_SETTLE_VEL_DEGS) {
        float acc = a->acc;
        if (acc > jstep) acc -= jstep;
        else if (acc < -jstep) acc += jstep;
        else acc = 0.0f;
        a->pos = target;
        a->vel = 0.0f;
        a->acc = acc;
        return a->pos;
    }

    /* Speed cap that still allows a jerk-limited stop at the target. */
    float v_cap = v_brake_for(dist, p->max_a, p->max_j);
    if (v_cap > p->max_v) v_cap = p->max_v;
    float v_des = dir * v_cap;

    /* Desired acceleration toward v_des, bounded by amax, then by the
     * jerk limit (never more than jmax*dt change per step). */
    float a_des = clampf((v_des - a->vel) / dt, -p->max_a, p->max_a);
    float da = a_des - a->acc;
    if (da > jstep) da = jstep;
    if (da < -jstep) da = -jstep;
    float acc = a->acc + da;

    float vel = a->vel + acc * dt;
    float pos = a->pos + a->vel * dt + 0.5f * acc * dt * dt;

    /* Overshoot guard: never cross the target. Land on it with zero
     * velocity but keep the current acceleration so the hold phase bleeds
     * it off smoothly (setting acc=0 here would be a jerk spike). */
    float moved = pos - a->pos;
    if ((moved > 0.0f && moved >= err) || (moved < 0.0f && moved <= err)) {
        pos = target;
        vel = 0.0f;
    }
    /* Hard cap: an integration glitch can never exceed the speed limit. */
    if (fabsf(vel) > p->max_v && vel * dir > 0.0f) {
        vel = dir * p->max_v;
    }
    a->pos = pos;
    a->vel = vel;
    a->acc = acc;
    return a->pos;
}

bool head_axis_settled(const head_axis_t *a, float target)
{
    if (a == NULL) return false;
    return fabsf(a->pos - target) <= HEAD_SETTLE_POS_DEG &&
           fabsf(a->vel) <= HEAD_SETTLE_VEL_DEGS &&
           fabsf(a->acc) <= HEAD_SETTLE_VEL_DEGS;
}

void head_idle_target(float cur_pan, float cur_tilt, int dir,
                      uint32_t (*rand)(void),
                      float *out_pan, float *out_tilt,
                      float pan_min, float pan_max,
                      float tilt_min, float tilt_max)
{
    float sign = (dir >= 0) ? 1.0f : -1.0f;
    float f1 = rand ? (float)(rand() % 1001u) / 1000.0f : 0.0f;
    float f2 = rand ? (float)(rand() % 1001u) / 1000.0f : 0.0f;
    float pan = cur_pan + sign * f1 * HEAD_IDLE_PAN_MAX_DEG;
    float tilt = cur_tilt + sign * f2 * HEAD_IDLE_TILT_MAX_DEG;
    if (out_pan) *out_pan = clampf(pan, pan_min, pan_max);
    if (out_tilt) *out_tilt = clampf(tilt, tilt_min, tilt_max);
}

uint32_t head_idle_interval(uint32_t min_ms, uint32_t max_ms,
                            uint32_t (*rand)(void))
{
    if (max_ms < min_ms) max_ms = min_ms;
    uint32_t r = rand ? rand() : 0u;
    return min_ms + (r % (max_ms - min_ms + 1u));
}
void head_step_window(float delta_deg, float max_v, uint16_t min_ms,
                      float counts_per_degree,
                      uint16_t *move_time_ms, uint16_t *moving_speed)
{
    uint16_t t_ms = min_ms;
    uint16_t speed = (uint16_t)HEAD_MOVE_SPEED_MIN_COUNTS;
    if (delta_deg < 0.0f) delta_deg = -delta_deg;

    /* Cap the servo speed by the profile: counts per 20 ms window.
     * 1000 ms / 20 ms = 50 windows per second, so deg/s -> counts/20 ms
     * divides by 50. */
    if (isfinite(max_v) && max_v > 0.0f && isfinite(counts_per_degree) &&
        counts_per_degree > 0.0f) {
        float c = max_v * counts_per_degree / 50.0f;
        if (c > (float)1000u) c = (float)1000u;
        if (c < (float)HEAD_MOVE_SPEED_MIN_COUNTS) c = (float)HEAD_MOVE_SPEED_MIN_COUNTS;
        speed = (uint16_t)c;
    }

    /* Spread a big step over a proportional window (t = d / v). */
    if (isfinite(delta_deg) && delta_deg > 0.0f &&
        isfinite(max_v) && max_v > 0.0f) {
        float t = delta_deg / max_v * 1000.0f;
        if (t < (float)min_ms) t = (float)min_ms;
        if (t > (float)HEAD_MOVE_TIME_MAX_MS) t = (float)HEAD_MOVE_TIME_MAX_MS;
        t_ms = (uint16_t)t;
    }

    if (move_time_ms) *move_time_ms = t_ms;
    if (moving_speed) *moving_speed = speed;
}

