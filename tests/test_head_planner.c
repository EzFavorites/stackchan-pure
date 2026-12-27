/* Host tests for the pure head-motion planner (S-curve + idle drift).
 * Compiled without ESP-IDF: only <stdbool.h> / <stdint.h> / <math.h>. */
#include "head_planner.h"

#include <math.h>
#include <stdio.h>

static int failures = 0;

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

/* Deterministic pseudo-random for idle tests (fixed seed, no libc rand). */
static uint32_t s_rng = 12345u;
static uint32_t fake_rand(void)
{
    s_rng = s_rng * 1103515245u + 12345u;
    return s_rng;
}

/* ---- S-curve profile: bounds + smooth endpoint ---------------- */
static void test_s_curve_limits(void)
{
    /* Simulate a full 45° pan sweep at 50 Hz. */
    head_axis_t a = {0.0f, 0.0f, 0.0f};
    float target = 45.0f;
    const float dt = 0.02f;
    float max_v = 0.0f, max_a = 0.0f, max_j = 0.0f;
    float prev_vel = 0.0f, prev_acc = 0.0f;
    int steps = 0;
    float last_pos = a.pos;
    while (!head_axis_settled(&a, target) && steps < 10000) {
        head_axis_step(&a, target, dt, &HEAD_PROFILE_ACTIVE);
        float v = fabsf(a.vel);
        float acc = fabsf(a.acc);
        if (v > max_v) max_v = v;
        if (acc > max_a) max_a = acc;
        float j = fabsf(a.acc - prev_acc) / dt;
        if (j > max_j) max_j = j;
        /* Never crosses the target. */
        check(a.pos <= target + 1e-3f, "s-curve pan never overshoots");
        /* Position always advances (monotonic toward target). */
        check(a.pos >= last_pos - 1e-6f, "s-curve pan monotonic");
        last_pos = a.pos;
        prev_vel = a.vel;
        prev_acc = a.acc;
        steps++;
    }
    check(head_axis_settled(&a, target), "s-curve pan reaches target");
    check(fabsf(a.vel) < 1e-3f, "s-curve pan ends at zero velocity");
    check(fabsf(a.acc) < 1e-3f, "s-curve pan ends at zero acceleration");
    check(max_v <= HEAD_PROFILE_ACTIVE.max_v + 1e-3f,
          "s-curve pan speed <= vmax");
    check(max_a <= HEAD_PROFILE_ACTIVE.max_a + 1e-3f,
          "s-curve pan accel <= amax");
    check(max_j <= HEAD_PROFILE_ACTIVE.max_j + 1e-3f,
          "s-curve pan jerk <= jmax");
    /* 80°/s max over ~45° should take well under 1 s. */
    check(steps < 100, "s-curve pan completes promptly");
    (void)prev_vel;
}

/* ---- S-curve: idle profile is gentler and ends smoothly ------- */
static void test_s_curve_idle_limits(void)
{
    head_axis_t a = {2.0f, 0.0f, 0.0f};
    float target = 4.0f;
    const float dt = 0.02f;
    float max_v = 0.0f, max_a = 0.0f;
    int steps = 0;
    while (!head_axis_settled(&a, target) && steps < 10000) {
        head_axis_step(&a, target, dt, &HEAD_PROFILE_IDLE);
        if (fabsf(a.vel) > max_v) max_v = fabsf(a.vel);
        if (fabsf(a.acc) > max_a) max_a = fabsf(a.acc);
        check(a.pos <= target + 1e-3f, "idle never overshoots");
        steps++;
    }
    check(head_axis_settled(&a, target), "idle reaches target");
    check(max_v <= HEAD_PROFILE_IDLE.max_v + 1e-3f, "idle speed <= vmax");
    check(max_a <= HEAD_PROFILE_IDLE.max_a + 1e-3f, "idle accel <= amax");
    check(fabsf(a.vel) < 1e-3f, "idle ends at zero velocity");
    check(fabsf(a.acc) < 1e-3f, "idle ends at zero acceleration");
}

/* ---- Small idle step stays tiny and smooth --------------------- */
static void test_s_curve_small_step(void)
{
    head_axis_t a = {0.0f, 0.0f, 0.0f};
    float target = 1.5f;   /* a typical idle drift magnitude */
    const float dt = 0.02f;
    float max_v = 0.0f;
    int steps = 0;
    while (!head_axis_settled(&a, target) && steps < 10000) {
        head_axis_step(&a, target, dt, &HEAD_PROFILE_IDLE);
        if (fabsf(a.vel) > max_v) max_v = fabsf(a.vel);
        steps++;
    }
    check(head_axis_settled(&a, target), "small idle step reaches target");
    check(fabsf(a.pos - target) < 0.03f, "small idle step lands on target");
    check(max_v < HEAD_PROFILE_IDLE.max_v + 1e-3f, "small step speed bounded");
}

/* ---- Non-finite / degenerate inputs ---------------------------- */
static void test_s_curve_edges(void)
{
    head_axis_t a = {0.0f, 0.0f, 0.0f};
    /* Non-finite target holds position. */
    head_axis_step(&a, NAN, 0.02f, &HEAD_PROFILE_ACTIVE);
    check(a.pos == 0.0f && a.vel == 0.0f, "nan target holds position");
    /* dt <= 0 holds position. */
    head_axis_step(&a, 10.0f, 0.0f, &HEAD_PROFILE_ACTIVE);
    check(a.pos == 0.0f, "zero dt holds position");
}

/* ---- Idle target: relative drift + clamps ---------------------- */
static void test_idle_target(void)
{
    s_rng = 1u;
    float pan = 0.0f, tilt = 0.0f;
    head_idle_target(0.0f, 0.0f, 1, fake_rand, &pan, &tilt,
                     -45.0f, 45.0f, 0.0f, 30.0f);
    check(pan >= 0.0f && pan <= HEAD_IDLE_PAN_MAX_DEG + 1e-4f,
          "idle drift pan stays within +4°");
    check(tilt >= 0.0f && tilt <= HEAD_IDLE_TILT_MAX_DEG + 1e-4f,
          "idle drift tilt stays within +4°");
    /* Returning phase (dir < 0) goes negative relative. */
    head_idle_target(0.0f, 0.0f, -1, fake_rand, &pan, &tilt,
                     -45.0f, 45.0f, 0.0f, 30.0f);
    check(pan <= 0.0f && pan >= -HEAD_IDLE_PAN_MAX_DEG - 1e-4f,
          "idle drift pan stays within -4°");
    /* Clamp: drift from +44° cannot exceed the pan max. */
    head_idle_target(44.0f, 30.0f, 1, fake_rand, &pan, &tilt,
                     -45.0f, 45.0f, 0.0f, 30.0f);
    check(pan <= 45.0f + 1e-4f, "idle drift pan clamped to +45");
    check(tilt <= 30.0f + 1e-4f, "idle drift tilt clamped to +30");
}

/* ---- Idle interval: stays within [min,max] --------------------- */
static void test_idle_interval(void)
{
    s_rng = 7u;
    for (int i = 0; i < 200; ++i) {
        uint32_t iv = head_idle_interval(HEAD_IDLE_INTERVAL_MIN_MS,
                                         HEAD_IDLE_INTERVAL_MAX_MS, fake_rand);
        check(iv >= HEAD_IDLE_INTERVAL_MIN_MS &&
              iv <= HEAD_IDLE_INTERVAL_MAX_MS, "idle interval in range");
    }
}

/* ---- Grace gate ------------------------------------------------ */
static void test_grace(void)
{
    check(head_in_grace(1000u, 5000u), "grace active before deadline");
    check(!head_in_grace(5000u, 5000u), "grace ends at deadline");
    check(!head_in_grace(6000u, 5000u), "grace inactive after deadline");
    /* Wraparound: grace_until=0xFFF0 with now=1 is 65519ms in the future
     * -> active; grace_until=5 with now=0xFFF5 means the timer already
     * passed the deadline (wrapped) -> inactive. */
    check(head_in_grace(1u, 0xFFF0u), "grace wrap active before deadline");
    check(!head_in_grace(0xFFF5u, 5u), "grace wrap inactive after deadline");
}

/* ---- Step window: proportional move time (time control) ---------- */
static void test_step_window(void)
{
    uint16_t t_ms;

    /* Small step: min time (the window is bounded by min_ms). */
    head_step_window(0.5f, 80.0f, 40u, &t_ms);
    check(t_ms == 40u, "step window small step uses min move time");

    /* Big 45° jump: spread over t = d/v, capped at HEAD_MOVE_TIME_MAX_MS. */
    head_step_window(45.0f, 80.0f, 40u, &t_ms);
    check(t_ms > 40u, "step window big step spreads over move time");
    check(t_ms <= HEAD_MOVE_TIME_MAX_MS, "step window move time capped");
    check((float)t_ms >= 45.0f / 80.0f * 1000.0f - 1.0f,
          "step window move time >= d/v");

    /* The move time must track the step so the rate is max_v deg/s: a
     * 10° step at 80 °/s is 125 ms (the old ÷50 speed path would not
     * produce this). */
    head_step_window(10.0f, 80.0f, 40u, &t_ms);
    check((float)t_ms >= 10.0f / 80.0f * 1000.0f - 1.0f,
          "step window 10deg move time ~= d/v");
    check((float)t_ms <= 10.0f / 80.0f * 1000.0f + 1.0f,
          "step window 10deg move time bounded above");

    /* Zero delta: minimum safe window. */
    head_step_window(0.0f, 80.0f, 40u, &t_ms);
    check(t_ms == 40u, "step window zero delta min time");

    /* Non-finite inputs fall back to the minimum (safe) window. */
    head_step_window(NAN, 80.0f, 40u, &t_ms);
    check(t_ms == 40u, "step window nan delta safe");
}
int main(void)
{
    test_s_curve_limits();
    test_s_curve_idle_limits();
    test_s_curve_small_step();
    test_s_curve_edges();
    test_idle_target();
    test_idle_interval();
    test_grace();
    test_step_window();
    if (failures) {
        printf("head_planner: %d FAILURES\n", failures);
        return 1;
    }
    printf("head_planner: all assertions passed\n");
    return 0;
}
