/* Host tests for the pure head-motion planner (jerk-limited S-curve).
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

/* ---- S-curve: a small commanded step settles without overshoot ---- */
static void test_s_curve_small_step(void)
{
    head_axis_t a = {0.0f, 0.0f, 0.0f};
    float target = 1.5f;   /* a typical small look-at adjustment */
    const float dt = 0.02f;
    float max_v = 0.0f;
    int steps = 0;
    while (!head_axis_settled(&a, target) && steps < 10000) {
        head_axis_step(&a, target, dt, &HEAD_PROFILE_ACTIVE);
        if (fabsf(a.vel) > max_v) max_v = fabsf(a.vel);
        steps++;
    }
    check(head_axis_settled(&a, target), "small step reaches target");
    check(fabsf(a.pos - target) < 0.03f, "small step lands on target");
    check(max_v < HEAD_PROFILE_ACTIVE.max_v + 1e-3f, "small step speed bounded");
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
    test_s_curve_small_step();
    test_s_curve_edges();
    test_step_window();
    if (failures) {
        printf("head_planner: %d FAILURES\n", failures);
        return 1;
    }
    printf("head_planner: all assertions passed\n");
    return 0;
}
