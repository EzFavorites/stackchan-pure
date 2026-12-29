#include "test_head_lock.h"
#include "esp_heap_caps.h"
#include <stdio.h>
#include <string.h>
#include <stdio.h>
void head_fakes_reset(void);
/* Test-controllable clock (ms). Declared here so head_fakes_reset() can
 * zero it; the definition + esp_timer_get_time are below. */
static int64_t s_test_now_us;
void test_advance_ms(uint32_t ms);

void head_fakes_reset(void)
{
    memset(&head_fakes, 0, sizeof(head_fakes));
    head_fakes.initialized = true;    /* bus up, torque live */
    head_fakes.torque_on = true;
    head_fakes.power_set = true;      /* rail raised at boot */
    head_fakes.rail_settled = true;
    head_fakes.rail_enabled = true;
    head_fakes.read_pan = 0.0f;
    head_fakes.read_tilt = 0.0f;
    s_test_now_us = 0;
    s_lock = NULL;
    s_task = NULL;
    s_enabled = true;
    s_rail_off = false;
    s_disabled_torque_dropped = false;
    s_sleep_torque_dropped = false;
    s_sleeping = false;
    s_actual_valid = false;
    s_actual_pan = 0.0f;
    s_actual_tilt = 0.0f;
    s_last_disabled_poll_ms = 0;
}


/* Host test: app_head_set_enabled() idempotent call must not retain s_lock.
 *
 * Regression for the P0 deadlock found on the real unit: app_core_init
 * calls app_head_set_enabled(false) when app_main already set it false at
 * boot. The old code took s_lock, skipped the state-change block (because
 * s_enabled == enabled) and returned WITHOUT xSemaphoreGive, leaving the
 * head task blocked on s_lock forever -> boot_complete never set -> 45 s
 * WDT reset. The fake mutex blocks (returns 0) while held, so a forgotten
 * Give is caught by an explicit assertion rather than a hang. */
#include "test_head_lock.h"
#include <stdio.h>

head_bsp_fakes_t head_fakes;

esp_err_t bsp_py32_set_servo_power(bool enable)
{
    head_fakes.power_set_calls++;
    head_fakes.power_set = enable;
    return ESP_OK;
}

void bsp_py32_get_servo_power_status(bsp_servo_power_status_t *out)
{
    out->enabled = head_fakes.rail_enabled;
    out->attempts = head_fakes.rail_enabled ? 1u : 0u;
    out->settled = head_fakes.rail_settled;
}

esp_err_t bsp_servo_init(void)
{
    head_fakes.initialized = true;
    return ESP_OK;
}

esp_err_t bsp_servo_set_torque(bool enabled)
{
    head_fakes.torque_calls++;
    head_fakes.torque_on = enabled;
    return ESP_OK;
}

bool bsp_servo_is_initialized(void)
{
    return head_fakes.initialized;
}

esp_err_t bsp_servo_set_pose(float pan_deg, float tilt_deg)
{
    (void)pan_deg;
    (void)tilt_deg;
    head_fakes.pose_calls++;
    return ESP_OK;
}

/* Boot/wake anchor: read encoders torque-off, write the position back, then
 * torque on. The fake records the call so the tests can prove the head task
 * and app_head_set_torque() both go through it. */
esp_err_t bsp_servo_anchor_at_boot(void)
{
    head_fakes.anchor_calls++;
    head_fakes.torque_on = true;
    head_fakes.initialized = true;
    /* The anchor's goal write must use time control (speed 0): a nonzero
     * moving_speed would override the move_time and could dash. The anchor is
     * modelled separately from the pose path (it does not increment
     * pose_calls) — the boot-hold test asserts pose_calls==0 during boot.
     * 20 ms is SCS_MOVE_TIME_MS (bsp_servo.c, not compiled here). */
    head_fakes.last_move_time_ms = 20;
    head_fakes.last_moving_speed = 0;
    return ESP_OK;
}

esp_err_t bsp_servo_set_pose_timed(float pan_deg, float tilt_deg,
                                   uint16_t move_time_ms, uint16_t moving_speed)
{
    head_fakes.pose_calls++;
    head_fakes.pose_sent = true;
    head_fakes.last_pan = pan_deg;
    head_fakes.last_tilt = tilt_deg;
    head_fakes.last_move_time_ms = move_time_ms;
    head_fakes.last_moving_speed = moving_speed;
    /* A real servo follows the commanded pose, so the encoders report it
     * back: keeps the 1 Hz stall supervision quiet once the move settles. */
    head_fakes.read_pan = pan_deg;
    head_fakes.read_tilt = tilt_deg;
    return ESP_OK;
}

esp_err_t bsp_servo_read_pose(float *pan_deg, float *tilt_deg)
{
    if (pan_deg) *pan_deg = head_fakes.read_pan;
    if (tilt_deg) *tilt_deg = head_fakes.read_tilt;
    return ESP_OK;
}

esp_err_t bsp_servo_read_status(bsp_servo_status_t *out)
{
    (void)out;
    return ESP_OK;
}

const char *esp_err_to_name(esp_err_t code)
{
    (void)code;
    return "ERR";
}


/* Test-controllable clock (ms): head_fakes_reset() zeroes it. */
void test_advance_ms(uint32_t ms) { s_test_now_us += (int64_t)ms * 1000; }
int64_t esp_timer_get_time(void) { return s_test_now_us; }

void app_health_beat(app_health_channel_t ch) { (void)ch; }

/* Mutex fake: 0 = free, 1 = held. Take blocks (returns 0) while held so a
 * path that returns without Give is caught, not hung. */
static int s_mutex_held;

SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    s_mutex_held = 0;
    return (SemaphoreHandle_t)1;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t mutex, uint32_t ticks)
{
    (void)mutex;
    (void)ticks;
    if (s_mutex_held) return 0;
    s_mutex_held = 1;
    return pdPASS;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t mutex)
{
    (void)mutex;
    if (!s_mutex_held) return 0;
    s_mutex_held = 0;
    return pdPASS;
}

static int failures;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                    \
        }                                                                  \
    } while (0)

static void test_idempotent_set_enabled(void)
{
    head_fakes_reset();
    CHECK(app_head_init() == ESP_OK);
    CHECK(s_lock != NULL);
    /* The head task stack lives in PSRAM (mem-ble): the caps/core passed to
     * the task-create API must be the SPIRAM preference on the intended
     * core/affinity (the stub records them so a regression is caught). */
    CHECK(s_test_task_caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    CHECK(s_test_task_core == tskNO_AFFINITY);

    /* Default enabled=true: idempotent re-enable must release the lock and
     * not touch the servo bus. */
    app_head_set_enabled(true);
    CHECK(s_mutex_held == 0);
    CHECK(head_fakes.torque_calls == 0);

    /* Disable: state change, torque dropped. The rail STAYS up and the bus
     * stays initialised so the encoder pose stays readable (owner: disabled
     * = no control / no torque, position readable). No power call here. */
    int pc0 = head_fakes.power_set_calls;
    app_head_set_enabled(false);
    CHECK(s_mutex_held == 0);
    CHECK(head_fakes.torque_calls == 1);
    CHECK(head_fakes.torque_on == false);
    CHECK(head_fakes.power_set_calls == pc0);   /* rail NOT cut */
    CHECK(head_fakes.power_set == true);        /* rail still up */

    /* Idempotent disable again: must release the lock and not repeat. */
    int tc = head_fakes.torque_calls;
    app_head_set_enabled(false);
    CHECK(s_mutex_held == 0);
    CHECK(head_fakes.torque_calls == tc);
    CHECK(head_fakes.power_set_calls == pc0);

    /* Re-enable: state change only. The head task owns the torque-on /
     * re-anchor ordering, so set_enabled must not touch the rail or torque
     * here — only the lock. */
    int tc2 = head_fakes.torque_calls;
    app_head_set_enabled(true);
    CHECK(s_mutex_held == 0);
    CHECK(head_fakes.torque_calls == tc2);
    CHECK(head_fakes.power_set_calls == pc0);

    /* Idempotent re-enable: no deadlock, no side effects. */
    app_head_set_enabled(true);
    CHECK(s_mutex_held == 0);
    CHECK(head_fakes.torque_calls == tc2);
    CHECK(head_fakes.power_set_calls == pc0);
}

/* Disabled semantics (owner): the head must drop torque and ignore control,
 * but keep the rail powered and the bus initialised so the live encoder
 * pose stays readable. The head task polls PRESENT_POSITION_L at 1 Hz and
 * never writes a pose / anchor while disabled. */
static void test_disabled_read_only_keeps_rail(void)
{
    head_fakes_reset();
    test_task_reset_capture();
    /* Boot disabled with the rail up and the bus not yet initialised
     * (app_main raises the rail before app_head_init even when off). */
    s_enabled = false;
    head_fakes.initialized = false;
    head_fakes.power_set = true;
    head_fakes.rail_enabled = true;
    head_fakes.rail_settled = true;
    head_fakes.read_pan = 20.0f;
    head_fakes.read_tilt = 10.0f;

    CHECK(app_head_init() == ESP_OK);
    /* Disabled boot must bring the bus up read-only (no torque). */
    CHECK(head_fakes.initialized == true);
    CHECK(head_fakes.torque_on == false);
    CHECK(head_fakes.anchor_calls == 0);
    CHECK(head_fakes.pose_calls == 0);

    /* Tick 1 at now=0: the 1 Hz poll is not yet due (last poll = 0). */
    CHECK(test_task_run_once() == 1);
    CHECK(head_fakes.torque_on == false);
    CHECK(head_fakes.anchor_calls == 0);
    CHECK(head_fakes.pose_calls == 0);
    CHECK(head_fakes.power_set == true);   /* rail still up */
    CHECK(head_fakes.power_set_calls == 0);

    /* Advance 1 s: the disabled poll reads the live encoder and publishes
     * the actual pose. No write, no torque. */
    test_advance_ms(1000);
    CHECK(test_task_run_once() == 1);
    CHECK(s_actual_valid == true);
    CHECK(fabsf(s_actual_pan - 20.0f) < 0.01f);
    CHECK(fabsf(s_actual_tilt - 10.0f) < 0.01f);
    CHECK(head_fakes.torque_on == false);
    CHECK(head_fakes.anchor_calls == 0);
    CHECK(head_fakes.pose_calls == 0);
    CHECK(head_fakes.power_set_calls == 0);

    /* A pose command while disabled must be ignored (no writes). */
    int pc = head_fakes.pose_calls;
    app_head_look_at(35.0f, 20.0f, 500);
    CHECK(s_mutex_held == 0);
    test_advance_ms(1000);
    CHECK(test_task_run_once() == 1);
    CHECK(head_fakes.pose_calls == pc);
    CHECK(head_fakes.anchor_calls == 0);
    CHECK(head_fakes.power_set_calls == 0);
}

/* Re-enable after a disabled boot with the bus up: the recovery predicate
 * must fire and the anchor (read → write back → torque on) must run before
 * any motion, so the head never dashes to a stale goal. */
static void test_disabled_re_enable_anchors_no_dash(void)
{
    head_fakes_reset();
    test_task_reset_capture();
    s_enabled = false;
    head_fakes.initialized = false;
    head_fakes.power_set = true;
    head_fakes.rail_enabled = true;
    head_fakes.rail_settled = true;
    head_fakes.read_pan = 12.0f;
    head_fakes.read_tilt = 6.0f;

    CHECK(app_head_init() == ESP_OK);
    CHECK(head_fakes.initialized == true);
    test_advance_ms(1000);
    CHECK(test_task_run_once() == 1);
    CHECK(s_actual_valid == true);
    CHECK(head_fakes.anchor_calls == 0);

    /* Re-enable: the head task must anchor at the live pose, not drive. */
    app_head_set_enabled(true);
    CHECK(s_mutex_held == 0);
    CHECK(test_task_run_once() == 1);
    CHECK(head_fakes.anchor_calls == 1);
    CHECK(head_fakes.torque_on == true);
    CHECK(head_fakes.pose_calls == 0);        /* no timed pose write */
    CHECK(head_fakes.last_moving_speed == 0);
    CHECK(fabsf(s_pan.pos - 12.0f) < 0.01f);
    CHECK(fabsf(s_tilt.pos - 6.0f) < 0.01f);
    CHECK(head_fakes.power_set == true);
}

/* Fail-safe: if the rail never came up (settings unreadable) the bus must
 * stay down — no reads, no torque, no writes, and the reported actual pose
 * stays invalid. */
static void test_disabled_fail_safe_rail_down(void)
{
    head_fakes_reset();
    test_task_reset_capture();
    s_enabled = false;
    head_fakes.initialized = false;
    head_fakes.power_set = false;
    head_fakes.rail_enabled = false;
    head_fakes.rail_settled = false;
    s_rail_off = true;   /* BSP boot truth: rail LOW until app_main raises it */
    /* Bus never up at all: torque was never enabled either. */
    head_fakes.torque_on = false;

    CHECK(app_head_init() == ESP_OK);
    CHECK(head_fakes.initialized == false);   /* bus never up */
    /* 1 s so any 1 Hz disabled poll window has elapsed: with the rail down
     * there is nothing to poll and no read can succeed. */
    test_advance_ms(1000);
    CHECK(test_task_run_once() == 1);
    CHECK(head_fakes.initialized == false);
    CHECK(head_fakes.torque_on == false);
    CHECK(head_fakes.anchor_calls == 0);
    CHECK(head_fakes.pose_calls == 0);
    CHECK(s_actual_valid == false);
}

/* Regression (TestDevice B4): re-enable when the head rests OUTSIDE the
 * commanded pose range (natural sag, e.g. tilt 56.6° > TILT_LIMIT_DEG=30).
 * The anchor must write the raw goal back verbatim (no clamp) so torque-on
 * holds the servo in place — the app_head task then keeps the planner
 * anchored to the real pose with no command, producing zero motion. */
static void test_re_enable_out_of_range_anchor_no_dash(void)
{
    head_fakes_reset();
    test_task_reset_capture();
    s_enabled = false;
    head_fakes.initialized = false;
    head_fakes.power_set = true;
    head_fakes.rail_enabled = true;
    head_fakes.rail_settled = true;
    /* Out-of-range natural rest: tilt 56.6° (raw ~872), pan 1.6° (raw ~530). */
    head_fakes.read_pan = 1.6f;
    head_fakes.read_tilt = 56.6f;

    CHECK(app_head_init() == ESP_OK);
    CHECK(head_fakes.initialized == true);
    test_advance_ms(1000);
    CHECK(test_task_run_once() == 1);
    CHECK(s_actual_valid == true);

    app_head_set_enabled(true);
    CHECK(s_mutex_held == 0);
    /* Tick 1: recovery anchor runs; the goal is the verbatim read pose (no
     * clamp) so torque-on does not dash. The planner is re-anchored from the
     * read actual on the sync path, not from a clamped goal. */
    CHECK(test_task_run_once() == 1);
    CHECK(head_fakes.anchor_calls == 1);
    CHECK(head_fakes.torque_on == true);
    CHECK(head_fakes.pose_calls == 0);
    CHECK(head_fakes.last_moving_speed == 0);
    CHECK(fabsf(s_pan.pos - 1.6f) < 0.01f);
    CHECK(fabsf(s_tilt.pos - 56.6f) < 0.01f);

    /* No command yet: the planner holds the real pose, no motion, no writes.
     * The 1 Hz disabled poll is no longer active (bus is live), so the
     * encoder read at the sync path pins the planner to the real pose.
     * s_goal_tilt is the COMMANDED goal and clamps to the safe range (30°)
     * by contract; the motion path uses the planner state (s_tilt.pos) which
     * stays at the actual out-of-range pose — no dash. */
    test_advance_ms(40);
    CHECK(test_task_run_once() == 1);
    CHECK(head_fakes.pose_calls == 0);
    CHECK(fabsf(s_pan.pos - 1.6f) < 0.01f);
    CHECK(fabsf(s_tilt.pos - 56.6f) < 0.01f);
    CHECK(fabsf(s_goal_pan - 1.6f) < 0.01f);
    CHECK(fabsf(s_goal_tilt - 30.0f) < 0.01f);   /* commanded goal clamped */
    CHECK(s_commanded == false);
}

/* Runtime disable (enabled -> disabled): the head must drop torque once,
 * keep the rail up, and keep polling the encoder — but never write a pose
 * while disabled, even when the bus was already live. */
static void test_runtime_disable_keeps_reads_no_writes(void)
{
    head_fakes_reset();
    test_task_reset_capture();
    head_fakes.read_pan = 5.0f;
    head_fakes.read_tilt = 3.0f;
    CHECK(app_head_init() == ESP_OK);
    CHECK(test_task_run_once() == 1);   /* enabled boot anchor */
    CHECK(head_fakes.anchor_calls == 1);
    CHECK(head_fakes.torque_on == true);

    /* Disable at runtime. */
    int pc0 = head_fakes.power_set_calls;
    app_head_set_enabled(false);
    CHECK(s_mutex_held == 0);
    CHECK(head_fakes.torque_on == false);
    CHECK(head_fakes.power_set_calls == pc0);   /* rail stays up */

    /* Two seconds of disabled ticks: encoder polled at 1 Hz, no writes,
     * no anchor. */
    for (int i = 0; i < 100; ++i) {
        test_advance_ms(20);
        CHECK(test_task_run_once() == 1);
    }
    CHECK(head_fakes.pose_calls == 0);
    CHECK(head_fakes.anchor_calls == 1);   /* unchanged from boot */
    CHECK(head_fakes.torque_on == false);
    CHECK(head_fakes.power_set_calls == pc0);
    CHECK(s_actual_valid == true);
    CHECK(fabsf(s_actual_pan - 5.0f) < 0.01f);

    /* Re-enable: anchor again, torque on, no dash. */
    int ac = head_fakes.anchor_calls;
    app_head_set_enabled(true);
    CHECK(s_mutex_held == 0);
    CHECK(test_task_run_once() == 1);
    CHECK(head_fakes.anchor_calls == ac + 1);
    CHECK(head_fakes.torque_on == true);
    CHECK(head_fakes.pose_calls == 0);
}

static void test_torque_anchor_path(void)
{
    head_fakes_reset();
    CHECK(app_head_init() == ESP_OK);

    /* Torque-on must go through the boot anchor (read encoders torque-off,
     * write back, torque on) and record the call. */
    int ac = head_fakes.anchor_calls;
    CHECK(app_head_set_torque(true) == ESP_OK);
    CHECK(head_fakes.anchor_calls == ac + 1);
    CHECK(head_fakes.torque_on == true);
    CHECK(s_mutex_held == 0);

    /* Torque-off must not anchor; it drops torque directly. */
    int ac2 = head_fakes.anchor_calls;
    int tc = head_fakes.torque_calls;
    CHECK(app_head_set_torque(false) == ESP_OK);
    CHECK(head_fakes.anchor_calls == ac2);
    CHECK(head_fakes.torque_calls == tc + 1);
    CHECK(head_fakes.torque_on == false);
    CHECK(s_mutex_held == 0);
}

/* Regression: at boot the head must read the live encoders, write
 * that pose back (anchor), enable torque and then HOLD the actual pose —
 * it must NOT drive anywhere before the first command. */
static void test_boot_hold_no_motion_before_command(void)
{
    head_fakes_reset();
    test_task_reset_capture();
    head_fakes.read_pan = 20.0f;   /* head is actually sitting at 20°/10° */
    head_fakes.read_tilt = 10.0f;
    CHECK(app_head_init() == ESP_OK);
    CHECK(test_task_run_once() == 1);

    /* Tick 1: recovery predicate is false (bus live, rail up) so the boot
     * must anchor (read+write back) rather than drive anywhere. */
    CHECK(head_fakes.anchor_calls == 1);
    CHECK(head_fakes.torque_on == true);
    CHECK(head_fakes.pose_calls == 0);   /* NO timed write to a random pose */
    /* The anchor's goal write uses time control (speed 0). */
    CHECK(head_fakes.last_moving_speed == 0);

    /* The planner must be anchored to the actual pose, not (0,0). */
    CHECK(fabsf(s_pan.pos - 20.0f) < 0.01f);
    CHECK(fabsf(s_tilt.pos - 10.0f) < 0.01f);

    /* Run for 30 ticks (600 ms) with no command: still no write. */
    for (int i = 0; i < 30; ++i) {
        test_advance_ms(20);
        CHECK(test_task_run_once() == 1);
    }
    CHECK(head_fakes.pose_calls == 0);   /* no write before command */
    CHECK(fabsf(s_pan.pos - 20.0f) < 0.01f);
    CHECK(fabsf(s_tilt.pos - 10.0f) < 0.01f);
    CHECK(head_fakes.anchor_calls == 1);   /* anchor ran exactly once */

    /* Advance far beyond any former drift interval with still no command:
     * with no active motion command the pose must stay pinned. */
    test_advance_ms(60000);
    for (int i = 0; i < 50; ++i) {
        test_advance_ms(20);
        CHECK(test_task_run_once() == 1);
    }
    CHECK(head_fakes.pose_calls == 0);   /* no write after a long idle */
    CHECK(fabsf(s_pan.pos - 20.0f) < 0.01f);
    CHECK(fabsf(s_tilt.pos - 10.0f) < 0.01f);

    /* Now the first operator command: the head must move toward it. */
    int pc = head_fakes.pose_calls;
    app_head_look_at(35.0f, 20.0f, 500);
    for (int i = 0; i < 20; ++i) {
        test_advance_ms(20);
        CHECK(test_task_run_once() == 1);
    }
    CHECK(head_fakes.pose_calls > pc);
    CHECK(head_fakes.last_pan > 20.0f);
    /* The commanded writes use time control: speed 0 and a move window that
     * covers the step (never a fixed small constant, never a nonzero speed). */
    CHECK(head_fakes.last_moving_speed == 0);
    CHECK(head_fakes.last_move_time_ms >= HEAD_CMD_MOVE_TIME_MS);
    CHECK(head_fakes.last_move_time_ms <= HEAD_MOVE_TIME_MAX_MS);
    CHECK(s_mutex_held == 0);
    /* Let the move finish, then run a long no-command hold. The head must
     * hold the commanded pose: no new motion, no drift, no writes. */
    int guard = 0;
    while (!head_axis_settled(&s_pan, 35.0f) && guard++ < 500) {
        test_advance_ms(20);
        CHECK(test_task_run_once() == 1);
    }
    test_advance_ms(60000);
    int pc2 = head_fakes.pose_calls;
    for (int i = 0; i < 50; ++i) {
        test_advance_ms(20);
        CHECK(test_task_run_once() == 1);
    }
    CHECK(head_fakes.pose_calls == pc2);   /* no write after settle */
    CHECK(fabsf(s_pan.pos - 35.0f) < 0.01f);
    CHECK(fabsf(s_tilt.pos - 20.0f) < 0.01f);
}

int main(void)
{
    test_idempotent_set_enabled();
    test_disabled_read_only_keeps_rail();
    test_disabled_re_enable_anchors_no_dash();
    test_disabled_fail_safe_rail_down();
    test_re_enable_out_of_range_anchor_no_dash();
    test_runtime_disable_keeps_reads_no_writes();
    test_torque_anchor_path();
    test_boot_hold_no_motion_before_command();
    if (failures == 0) {
        printf("head_lock: all assertions passed\n");
        return 0;
    }
    fprintf(stderr, "head_lock: %d assertion(s) failed\n", failures);
    return 1;
}

