#include "app_head.h"
#include "head_rail.h"
#include "app_health.h"
#include "bsp_cores3.h"
#include "head_planner.h"
#include "hw_trace.h"


#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <math.h>
#include <string.h>

/*
 * Head motion task. Mirrors crates/stackchan-firmware/src/head.rs +
 * stackchan-core/src/trajectory.rs + the head task safety net in main.rs:
 *   - core safe range: pan ±45°, tilt [0, 30]°, clamped AFTER offsets
 *   - MotionPlanner: 120°/s speed cap, 600°/s² acceleration cap, exact
 *     braking so the head arrives without overshoot
 *   - feedback is NEVER in the motion path (servos close their own
 *     position loop); it is only read to re-anchor the planner when the
 *     live pose is unknown (boot, wake, torque re-enable, failed write)
 *     and at 1 Hz for stall / supply-rail supervision
 *   - the task refuses to write any goal until a sync read succeeds: a
 *     blind go-to-pose write at boot was the old full-speed power-up dash
 *     that sagged the servo rail and dropped the USB-Serial-JTAG link
 */

static const char *TAG = "app/head";

#define HEAD_TASK_HZ 50
#define HEAD_TICK_MS (1000 / HEAD_TASK_HZ)
#define HEAD_DT_S (1.0f / (float)HEAD_TASK_HZ)

#define MAX_PAN_DEG 45.0f
#define MIN_TILT_DEG 0.0f
#define MAX_TILT_DEG 30.0f

/* Command cadence: ~25 Hz timed SCSCL writes with move_time ≈ 2× the send
 * period so consecutive goals blend into a continuous move (no 50 Hz
 * max-speed twitch). Deadband suppresses sub-0.1° writes; the planner
 * holds still once settled. */
#define HEAD_CMD_PERIOD_MS 40u
#define HEAD_CMD_MOVE_TIME_MS (2u * HEAD_CMD_PERIOD_MS)
#define HEAD_CMD_DEADBAND_DEG 0.1f
/* Still-window after a boot/wake/re-enable anchor: the head holds its pose
 * (no idle drift) for this long so it settles before the first drift. */
#define HEAD_GRACE_MS 4000u

/* Safety net cadence / thresholds (same values as Rust main.rs). */
#define POSITION_POLL_EVERY 50      /* 1 Hz at 50 Hz ticks */
#define SYNC_RETRY_TICKS 25         /* 500 ms between sync retries */
#define STALL_ERROR_DEG 12.0f
#define STALL_SAMPLES 3             /* 3 consecutive 1 Hz polls */
#define STALL_HOLD_MS 5000u
#define SAG_HOLD_MS 3000u
#define LOW_VOLTAGE_DV 46           /* pause head motion below 4.6 V */

static head_axis_t s_pan;
static head_axis_t s_tilt;

static SemaphoreHandle_t s_lock;
static TaskHandle_t s_task;

static bool s_hold_active;
static uint32_t s_hold_until;
static float s_hold_pan;
static float s_hold_tilt;

static bool s_dance_active;
static float s_dance_pan;
static float s_dance_tilt;

static bool s_track_active;
static float s_track_pan;
static float s_track_tilt;

static float s_goal_pan;
static float s_goal_tilt;

static float s_off_yaw;
static float s_off_tilt;

static bool s_sleeping;
static uint32_t s_auto_release_ms;
static bool s_torque_off;
static bool s_sleep_torque_dropped;
/* Master servo switch (persisted as behavior.servo_enabled). When false the
 * task never touches the servo bus: torque is dropped once, commands are
 * ignored, and if it was false at boot bsp_servo_init() was never called
 * (no UART driver, no frames on the wire). */
static bool s_enabled = true;
static bool s_disabled_torque_dropped;
/* True once the servo power rail has been cut (master switch off at boot
 * or toggled off at runtime). Guards the single physical shutdown. The
 * BSP drives the rail LOW at init, so the boot truth is rail OFF; the
 * caller (app_main) raises it only after settings confirmed enabled. */
static bool s_rail_off = true;
static uint32_t s_last_cmd_ms;
static float s_last_goal_pan;
static float s_last_goal_tilt;
static bool s_last_sent_valid;
static float s_last_sent_pan;
static float s_last_sent_tilt;
static uint32_t s_last_sent_ms;

/* Feedback / safety-net state. */
static bool s_needs_sync;
static uint32_t s_sync_retry_ticks;
static uint32_t s_tick_count;
static uint32_t s_stall_streak;
static uint32_t s_safety_hold_until;
static bool s_actual_valid;
static float s_actual_pan;
static float s_actual_tilt;

static float s_idle_pan;
static float s_idle_tilt;
static int s_idle_dir;                 /* +1 drift out, -1 drift back (ping-pong) */
static uint32_t s_idle_next_ms;
/* End of the boot/wake/re-enable still-window; idle drift is suppressed
 * while head_in_grace(now, s_grace_until) is true. */
static uint32_t s_grace_until;
/* Contract: on power-on (and re-enable) the head reads the live encoders,
 * writes that pose back as the goal and enables torque — then HOLDS the
 * current position. It must not pick an idle drift target before the first
 * command is received. `s_boot_anchored` is true once that anchor ran on
 * the first tick the rail was up; `s_commanded` is true once the owner has
 * issued a pose command (look_at / dance / track). While !s_commanded the
 * goal is the actual pose (idle_move=false), so no drift and no write. */
static bool s_boot_anchored;
static bool s_commanded;

/* 1 Hz rate limiter for the [hw]head pose trace (the loop runs at 50 Hz). */
static uint32_t s_last_pose_log_ms;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static float clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void head_task(void *arg)
{
    (void)arg;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(HEAD_TICK_MS));
        uint32_t now = now_ms();
        app_health_beat(APP_CH_HEAD);

        xSemaphoreTake(s_lock, portMAX_DELAY);

        /* ---- master servo switch off: drop torque (if bus up), then
         * cut the servo power rail so the servos cannot hold/hum ---- */
        if (!s_enabled) {
            s_hold_active = false;
            s_dance_active = false;
            s_track_active = false;
            if (bsp_servo_is_initialized() && !s_disabled_torque_dropped) {
                esp_err_t te = bsp_servo_set_torque(false);
                if (te == ESP_OK) {
                    s_disabled_torque_dropped = true;
                    s_torque_off = true;
                    s_sleep_torque_dropped = false;
                    s_needs_sync = true;
                    s_sync_retry_ticks = 0;
                    s_last_sent_valid = false;
                    ESP_LOGI(TAG, "head: servo switch off — torque released");
                } else {
                    ESP_LOGW(TAG, "head: servo torque release failed: %s (retry next tick)",
                             esp_err_to_name(te));
                }
            }
            /* Cut the rail once. Idempotent; if the bus was never up
             * (off at boot) this is the only physical shutdown. Do NOT
             * hold s_lock across the 200 ms rail settle: camera/http/
             * avatar callers of app_head_* must not be blocked that long.
             * If the switch flipped back on while the rail dropped, the
             * enabled branch re-raises next tick. */
            if (!s_rail_off) {
                xSemaphoreGive(s_lock);
                esp_err_t pe = bsp_py32_set_servo_power(false);
                xSemaphoreTake(s_lock, portMAX_DELAY);
                if (s_enabled) {
                    xSemaphoreGive(s_lock);
                    continue;
                }
                if (pe == ESP_OK || pe == ESP_ERR_INVALID_STATE) {
                    s_rail_off = true;
                    ESP_LOGI(TAG, "head: servo switch off — power rail cut");
                } else {
                    ESP_LOGW(TAG, "head: servo power off failed: %s (retry next tick)",
                             esp_err_to_name(pe));
                }
            }
            xSemaphoreGive(s_lock);
            continue;
        }

        /* ---- switch back on: raise the rail, lazy bus init (if skipped
         * at boot) or torque re-enable, then force a feedback re-anchor ---- */
        if (head_enabled_needs_recovery(s_disabled_torque_dropped,
                                        bsp_servo_is_initialized(),
                                        s_rail_off)) {
            if (s_rail_off) {
                /* Raise the rail OUTSIDE s_lock: the settle is ~200 ms and
                 * must not block camera/http/avatar callers of
                 * app_head_set_* behind the head lock. Re-check the switch
                 * after re-taking the lock (it may have flipped back off
                 * while the rail was settling). */
                xSemaphoreGive(s_lock);
                esp_err_t pe = bsp_py32_set_servo_power(true);
                xSemaphoreTake(s_lock, portMAX_DELAY);
                if (!s_enabled) {
                    xSemaphoreGive(s_lock);
                    continue;
                }
                if (pe != ESP_OK) {
                    ESP_LOGW(TAG, "head: servo power on failed: %s (retry next tick)",
                             esp_err_to_name(pe));
                    xSemaphoreGive(s_lock);
                    continue;
                }
                s_rail_off = false;
                ESP_LOGI(TAG, "head: servo power rail on");
            }
            if (!bsp_servo_is_initialized()) {
                esp_err_t ie = bsp_servo_init();
                if (ie != ESP_OK) {
                    ESP_LOGW(TAG, "head: lazy servo init failed: %s (retry next tick)",
                             esp_err_to_name(ie));
                    xSemaphoreGive(s_lock);
                    continue;
                }
                ESP_LOGI(TAG, "head: servo switch on — bus initialised on demand");
            } else if (s_sleeping) {
                /* Stay limp while asleep; the sleeping branch below owns it. */
                s_disabled_torque_dropped = false;
                s_torque_off = true;
                s_sleep_torque_dropped = true;
                s_needs_sync = true;
                s_sync_retry_ticks = 0;
                xSemaphoreGive(s_lock);
                continue;
            } else {
                esp_err_t te = bsp_servo_anchor_at_boot();
                if (te != ESP_OK) {
                    ESP_LOGW(TAG, "head: servo anchor re-enable failed: %s (retry next tick)",
                             esp_err_to_name(te));
                    xSemaphoreGive(s_lock);
                    continue;
                }
                s_boot_anchored = true;   /* the anchor ran here */
            }
            s_disabled_torque_dropped = false;
            s_torque_off = false;
            s_sleep_torque_dropped = false;
            s_needs_sync = true;
            s_sync_retry_ticks = 0;
            s_last_sent_valid = false;
            s_idle_next_ms = 0;
            s_grace_until = now + HEAD_GRACE_MS;
            s_last_cmd_ms = now;
            /* Fresh power-on (boot or re-enable): apply the hold contract.
             * s_boot_anchored is set only where the anchor ran (else branch
             * above); a lazy init here leaves it false so the first-tick
             * anchor runs on the next tick. No operator command yet, so the
             * head must hold the actual pose. */
            s_commanded = false;
            ESP_LOGI(TAG, "head: servo switch on — re-anchoring from feedback");
        }



        /* ---- operator sleep: drop torque once, touch nothing else ---- */
        if (s_sleeping) {
            if (!s_sleep_torque_dropped) {
                esp_err_t te = bsp_servo_set_torque(false);
                if (te == ESP_OK) {
                    s_sleep_torque_dropped = true;
                    s_torque_off = true;
                    s_needs_sync = true;
                    s_sync_retry_ticks = 0;
                    s_last_sent_valid = false;
                    ESP_LOGI(TAG, "head: sleep — servo torque released");
                } else {
                    ESP_LOGW(TAG, "head: sleep torque release failed: %s (retry next tick)",
                             esp_err_to_name(te));
                }
            }
            xSemaphoreGive(s_lock);
            continue;
        }

        /* ---- wake: restore torque, then force a feedback re-anchor ---- */
        if (s_sleep_torque_dropped) {
            esp_err_t te = bsp_servo_anchor_at_boot();
            if (te != ESP_OK) {
                ESP_LOGW(TAG, "head: wake anchor re-enable failed: %s (retry next tick)",
                         esp_err_to_name(te));
                xSemaphoreGive(s_lock);
                continue;
            }
            s_sleep_torque_dropped = false;
            s_torque_off = false;
            s_needs_sync = true;
            s_sync_retry_ticks = 0;
            s_idle_next_ms = 0;
            s_grace_until = now + HEAD_GRACE_MS;
            ESP_LOGI(TAG, "head: wake — servo anchored + torque re-enabled");
        }

        /* ---- first-tick anchor: read encoders → write pose back → torque
         * on, exactly once. Without this the boot (recovery predicate false:
         * bus live + rail up) falls into idle target selection and drives to
         * a random pose before the encoders were read. The goal is pinned to
         * the actual pose, so the head HOLDS where it is until the first
         * command. */
        if (head_needs_first_tick_anchor(bsp_servo_is_initialized(),
                                         s_rail_off, s_sleeping,
                                         s_boot_anchored)) {
            esp_err_t te = bsp_servo_anchor_at_boot();
            if (te != ESP_OK) {
                ESP_LOGW(TAG, "head: boot anchor failed: %s (retry next tick)",
                         esp_err_to_name(te));
                xSemaphoreGive(s_lock);
                continue;
            }
            s_boot_anchored = true;
            s_torque_off = false;
            s_needs_sync = true;
            s_sync_retry_ticks = 0;
            s_idle_next_ms = 0;
            s_grace_until = now + HEAD_GRACE_MS;
            s_last_cmd_ms = now;
            ESP_LOGI(TAG, "head: boot anchor — holding actual pose until first command");
        }

        /* ---- pick the target pose ---- */
        if (s_hold_active && (int32_t)(now - s_hold_until) >= 0) {
            s_hold_active = false;
        }
        float goal_pan;
        float goal_tilt;
        bool idle_move = false;
        if (s_dance_active) {
            goal_pan = s_dance_pan;
            goal_tilt = s_dance_tilt;
        } else if (s_track_active) {
            goal_pan = s_track_pan;
            goal_tilt = s_track_tilt;
        } else if (s_hold_active) {
            goal_pan = s_hold_pan;
            goal_tilt = s_hold_tilt;
        } else if (!s_commanded) {
            /* Boot, no command yet: hold the actual pose. The anchor set
             * s_goal_* to the live encoders (via feedback sync below), so
             * target == actual → settled → no write, no drift. */
            idle_move = false;
            goal_pan = s_goal_pan;
            goal_tilt = s_goal_tilt;
        } else {
            /* Idle: hold the pose through the grace window, then drift in
             * small relative ping-pong steps (never an absolute random jump)
             * on an 8-15 s cadence. */
            idle_move = true;
            if (head_idle_drift_allowed(now, s_grace_until, s_commanded) &&
                (s_idle_next_ms == 0 || (int32_t)(now - s_idle_next_ms) >= 0)) {
                float np = s_idle_pan, nt = s_idle_tilt;
                head_idle_target(s_idle_pan, s_idle_tilt, s_idle_dir, esp_random,
                                 &np, &nt,
                                 -MAX_PAN_DEG, MAX_PAN_DEG,
                                 MIN_TILT_DEG, MAX_TILT_DEG);
                s_idle_pan = np;
                s_idle_tilt = nt;
                s_idle_dir = (s_idle_dir >= 0) ? -1 : 1; /* out, then back */
                s_idle_next_ms = now + head_idle_interval(
                    HEAD_IDLE_INTERVAL_MIN_MS, HEAD_IDLE_INTERVAL_MAX_MS,
                    esp_random);
            }
            goal_pan = s_idle_pan;
            goal_tilt = s_idle_tilt;
        }
        if (!isfinite(goal_pan)) goal_pan = 0.0f;
        if (!isfinite(goal_tilt)) goal_tilt = 0.0f;
        goal_pan = clampf(goal_pan, -MAX_PAN_DEG, MAX_PAN_DEG);
        goal_tilt = clampf(goal_tilt, MIN_TILT_DEG, MAX_TILT_DEG);
        s_goal_pan = goal_pan;
        s_goal_tilt = goal_tilt;

        bool goal_changed = fabsf(goal_pan - s_last_goal_pan) > 0.05f ||
                            fabsf(goal_tilt - s_last_goal_tilt) > 0.05f;
        if (goal_changed) {
            s_last_goal_pan = goal_pan;
            s_last_goal_tilt = goal_tilt;
            s_last_cmd_ms = now;
        }

        /* ---- idle torque release: re-anchor on a new goal, then sync ---- */
        if (s_torque_off && !s_sleep_torque_dropped && goal_changed) {
            esp_err_t te = bsp_servo_anchor_at_boot();
            if (te != ESP_OK) {
                ESP_LOGW(TAG, "head: torque re-enable (anchor) failed: %s; will retry next tick",
                         esp_err_to_name(te));
                xSemaphoreGive(s_lock);
                continue;
            }
            s_torque_off = false;
            s_needs_sync = true;
            s_sync_retry_ticks = 0;
            s_grace_until = now + HEAD_GRACE_MS;
            ESP_LOGI(TAG, "head: torque re-enabled (operator commanded new pose)");
        }

        /* ---- feedback anchor: only when the live pose is unknown ---- */
        if (s_needs_sync && !s_torque_off) {
            if (s_sync_retry_ticks > 0) {
                s_sync_retry_ticks--;
            } else {
                float ap = 0.0f, at = 0.0f;
                esp_err_t re = bsp_servo_read_pose(&ap, &at);
                if (re == ESP_OK) {
                    s_pan.pos = ap;
                    s_pan.vel = 0.0f;
                    s_pan.acc = 0.0f;
                    s_tilt.pos = at;
                    s_tilt.vel = 0.0f;
                    s_tilt.acc = 0.0f;
                    s_last_sent_pan = ap;
                    s_last_sent_tilt = at;
                    s_last_sent_valid = true;
                    s_last_sent_ms = now;
                    s_actual_pan = ap;
                    s_actual_tilt = at;
                    s_actual_valid = true;
                    s_needs_sync = false;
                    s_stall_streak = 0;
                    s_safety_hold_until = 0;
                    if (!s_commanded) {
                        /* Boot-hold: pin the goal to the pose we just read,
                         * so target == actual and the planner stays settled
                         * (no write, no drift) until a command arrives. */
                        s_goal_pan = ap;
                        s_goal_tilt = at;
                        s_last_goal_pan = ap;
                        s_last_goal_tilt = at;
                    }
                    ESP_LOGI(TAG, "head: synced actual=(%.1f, %.1f)", ap, at);
                } else {
                    s_sync_retry_ticks = SYNC_RETRY_TICKS;
                    ESP_LOGW(TAG, "head: sync read failed: %s (retry in %u ms)",
                             esp_err_to_name(re), (unsigned)(SYNC_RETRY_TICKS * HEAD_TICK_MS));
                }
            }
        }
        if (s_needs_sync) {
            /* Refuse to command until the planner is anchored to reality. */
            xSemaphoreGive(s_lock);
            continue;
        }

        /* ---- planner target: offsets applied first, clamped after ---- */
        float target_pan;
        float target_tilt;
        if ((int32_t)(now - s_safety_hold_until) < 0) {
            /* Stall / rail-sag hold: brake to a stop in place. */
            target_pan = s_pan.pos;
            target_tilt = s_tilt.pos;
        } else if (!s_commanded) {
            /* Boot-hold: target is the actual pose itself (no offset), so
             * the planner stays settled exactly where the encoders are. */
            target_pan = s_pan.pos;
            target_tilt = s_tilt.pos;
        } else {
            target_pan = clampf(goal_pan + s_off_yaw, -MAX_PAN_DEG, MAX_PAN_DEG);
            target_tilt = clampf(goal_tilt + s_off_tilt, MIN_TILT_DEG, MAX_TILT_DEG);
        }
        const head_motion_profile_t *prof =
            idle_move ? &HEAD_PROFILE_IDLE : &HEAD_PROFILE_ACTIVE;
        float pan = head_axis_step(&s_pan, target_pan, HEAD_DT_S, prof);
        float tilt = head_axis_step(&s_tilt, target_tilt, HEAD_DT_S, prof);

        bool settled = head_axis_settled(&s_pan, target_pan) &&
                       head_axis_settled(&s_tilt, target_tilt);
        /* Timed SCSCL writes at ~HEAD_CMD_PERIOD_MS cadence with a 0.1°
         * deadband: consecutive goals blend into a continuous move, and no
         * writes are issued once the pose is settled. */
        bool pose_moved = fabsf(pan - s_last_sent_pan) > HEAD_CMD_DEADBAND_DEG ||
                          fabsf(tilt - s_last_sent_tilt) > HEAD_CMD_DEADBAND_DEG;
        bool cadence_due = !s_last_sent_valid ||
                           (int32_t)(now - s_last_sent_ms) >= (int32_t)HEAD_CMD_PERIOD_MS;
        bool need_write = !settled && (pose_moved || !s_last_sent_valid) && cadence_due;
        if (need_write) {
            /* Time-control SCSCL write: send moving_speed 0 and let addr 44
             * "Running time" bound the goal-write rate to the planner's own
             * per-step velocity (t = d / v in head_step_window). The planner
             * already caps velocity per tick in head_axis_step. */
            uint16_t move_ms;
            float step_pan = pan - s_last_sent_pan;
            float step_tilt = tilt - s_last_sent_tilt;
            float step = fabsf(step_pan) > fabsf(step_tilt) ? fabsf(step_pan)
                                                             : fabsf(step_tilt);
            head_step_window(step, prof->max_v, HEAD_CMD_MOVE_TIME_MS, &move_ms);
            esp_err_t we = bsp_servo_set_pose_timed(pan, tilt, move_ms, 0);
            if (we == ESP_OK) {
                s_last_sent_valid = true;
                s_last_sent_pan = pan;
                s_last_sent_tilt = tilt;
                s_last_sent_ms = now;
                /* Rate-limited [hw]head pose trace for device-side motion check. */
                if ((int32_t)(now - s_last_pose_log_ms) >= 1000) {
                    s_last_pose_log_ms = now;
                    HW_LOGI("head", "pose=(%.1f, %.1f) goal=(%.1f, %.1f) idle=%d grace=%d settled=%d",
                            pan, tilt, target_pan, target_tilt,
                            idle_move ? 1 : 0, head_in_grace(now, s_grace_until) ? 1 : 0,
                            settled ? 1 : 0);
                }
            } else {
                /* Partial write may have moved one axis: re-anchor first. */
                s_needs_sync = true;
                s_sync_retry_ticks = 0;
                ESP_LOGW(TAG, "head: SCServo timed write failed: %s", esp_err_to_name(we));
            }
        }

        /* ---- auto torque release after idle ---- */
        if (s_auto_release_ms > 0 && !s_torque_off && settled && !s_needs_sync &&
            s_commanded &&
            (int32_t)(now - s_last_cmd_ms) >= (int32_t)s_auto_release_ms) {
            esp_err_t te = bsp_servo_set_torque(false);
            if (te == ESP_OK) {
                s_torque_off = true;
                s_needs_sync = true;
                s_sync_retry_ticks = 0;
                s_last_sent_valid = false;
                ESP_LOGI(TAG, "head: torque released after %u ms idle (saver: %u ms)",
                         (unsigned)(now - s_last_cmd_ms), (unsigned)s_auto_release_ms);
            } else {
                ESP_LOGW(TAG, "head: torque release failed: %s", esp_err_to_name(te));
            }
        }

        /* ---- 1 Hz supervision: stall + supply-rail sag ---- */
        s_tick_count++;
        if ((s_tick_count % POSITION_POLL_EVERY) == 0 &&
            !s_needs_sync && !s_torque_off) {
            float ap = 0.0f, at = 0.0f;
            esp_err_t pe = bsp_servo_read_pose(&ap, &at);
            bool pose_ok = (pe == ESP_OK);
            if (pose_ok) {
                s_actual_pan = ap;
                s_actual_tilt = at;
                s_actual_valid = true;
                ESP_LOGI(TAG, "head: cmd=(%.1f, %.1f) actual=(%.1f, %.1f)",
                         s_pan.pos, s_tilt.pos, ap, at);
                float err_pan = fabsf(ap - s_pan.pos);
                float err_tilt = fabsf(at - s_tilt.pos);
                float err = err_pan > err_tilt ? err_pan : err_tilt;
                if ((int32_t)(now - s_safety_hold_until) >= 0 && err > STALL_ERROR_DEG) {
                    s_stall_streak++;
                    if (s_stall_streak >= STALL_SAMPLES) {
                        ESP_LOGW(TAG,
                                 "head: stall — cmd=(%.1f, %.1f) actual=(%.1f, %.1f) "
                                 "err=%.1f° for %u polls; re-anchoring + holding %u ms",
                                 s_pan.pos, s_tilt.pos, ap, at, err,
                                 (unsigned)s_stall_streak, (unsigned)STALL_HOLD_MS);
                        s_pan.pos = ap;
                        s_pan.vel = 0.0f;
                        s_tilt.pos = at;
                        s_tilt.vel = 0.0f;
                        s_last_sent_pan = ap;
                        s_last_sent_tilt = at;
                        s_last_sent_valid = true;
                        s_safety_hold_until = now + STALL_HOLD_MS;
                        s_stall_streak = 0;
                    }
                } else {
                    s_stall_streak = 0;
                }
            } else {
                ESP_LOGW(TAG, "head: read_pose failed: %s", esp_err_to_name(pe));
            }

            bsp_servo_status_t st;
            esp_err_t se = bsp_servo_read_status(&st);
            if (se == ESP_OK) {
                ESP_LOGI(TAG,
                         "head: status yaw v=%u t=%u m=%d f=%u | pitch v=%u t=%u m=%d f=%u",
                         (unsigned)st.yaw.voltage_decivolt, (unsigned)st.yaw.temp_c,
                         (int)st.yaw.moving, (unsigned)st.yaw.fault,
                         (unsigned)st.pitch.voltage_decivolt, (unsigned)st.pitch.temp_c,
                         (int)st.pitch.moving, (unsigned)st.pitch.fault);
                uint8_t min_v = st.yaw.voltage_decivolt < st.pitch.voltage_decivolt
                                    ? st.yaw.voltage_decivolt
                                    : st.pitch.voltage_decivolt;
                if (min_v < LOW_VOLTAGE_DV && (int32_t)(now - s_safety_hold_until) >= 0) {
                    ESP_LOGW(TAG,
                             "head: servo rail sag — yaw v=%u pitch v=%u (< %u decivolt); "
                             "pausing head motion %u ms",
                             (unsigned)st.yaw.voltage_decivolt,
                             (unsigned)st.pitch.voltage_decivolt,
                             (unsigned)LOW_VOLTAGE_DV, (unsigned)SAG_HOLD_MS);
                    if (pose_ok) {
                        s_pan.pos = ap;
                        s_pan.vel = 0.0f;
                        s_tilt.pos = at;
                        s_tilt.vel = 0.0f;
                        s_last_sent_pan = ap;
                        s_last_sent_tilt = at;
                        s_last_sent_valid = true;
                    }
                    s_safety_hold_until = now + SAG_HOLD_MS;
                    s_stall_streak = 0;
                }
            } else {
                ESP_LOGW(TAG, "head: status read failed: %s", esp_err_to_name(se));
            }
        }

        xSemaphoreGive(s_lock);
    }
}

esp_err_t app_head_init(void)
{
    if (s_task != NULL) return ESP_OK;
    /* Master switch off at boot: do NOT initialise the servo UART and do
     * not send torque/pose frames. The task still starts so the health
     * channel keeps beating; it lazily initialises the bus if the switch
     * is turned back on at runtime. */
    if (s_enabled) {
        /* Boot enabled: the caller (app_main) must have raised the rail
         * and settled before app_head_init(). Adopt the BSP's live rail
         * state so a successful raise is not repeated (idempotent but a
         * redundant 200 ms settle), and only initialise the bus once the
         * rail is actually up — never call bsp_servo_init() on a bus the
         * PY32 has not energised. If the raise failed (or was never done,
         * e.g. settings read failed and the fail-safe dropped the rail)
         * the head task retries it on demand. */
        bsp_servo_power_status_t st;
        bsp_py32_get_servo_power_status(&st);
        if (st.enabled && st.settled) {
            s_rail_off = false;
        }
        if (s_rail_off) {
            esp_err_t pe = bsp_py32_set_servo_power(true);
            if (pe == ESP_OK) {
                s_rail_off = false;
                ESP_LOGI(TAG, "head: servo power rail on (boot)");
            } else {
                ESP_LOGW(TAG, "head: servo power on failed: %s (head task retries)",
                         esp_err_to_name(pe));
            }
        }
        if (!s_rail_off) {
            esp_err_t serr = bsp_servo_init();
            if (serr != ESP_OK) {
                ESP_LOGW(TAG, "servo init failed: %s", esp_err_to_name(serr));
            }
        }
    } else {
        /* Boot disabled: cut the rail as the only physical shutdown (no
         * bus was ever up, so torque-off would be INVALID_STATE). */
        esp_err_t pe = bsp_py32_set_servo_power(false);
        if (pe == ESP_OK || pe == ESP_ERR_INVALID_STATE) {
            s_rail_off = true;
        } else {
            ESP_LOGW(TAG, "head: servo power off failed: %s", esp_err_to_name(pe));
        }
        ESP_LOGI(TAG, "head: servo switch off at boot — power rail cut, servo init skipped (silent)");
    }
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) return ESP_ERR_NO_MEM;
    s_last_sent_valid = false;
    /* bsp_servo_init no longer energises the servos; the first head_task
     * tick anchors (read → write → torque-on), so start with torque off. */
    s_torque_off = true;
    s_sleep_torque_dropped = false;
    s_disabled_torque_dropped = false;
    s_needs_sync = true;
    s_sync_retry_ticks = 0;
    s_tick_count = 0;
    s_stall_streak = 0;
    s_safety_hold_until = 0;
    s_actual_valid = false;
    s_goal_pan = 0.0f;
    s_goal_tilt = 0.0f;
    s_last_goal_pan = 0.0f;
    s_last_goal_tilt = 0.0f;
    s_last_cmd_ms = now_ms();
    s_pan = (head_axis_t){0.0f, 0.0f, 0.0f};
    s_tilt = (head_axis_t){0.0f, 0.0f, 0.0f};
    s_idle_dir = 1;
    s_grace_until = 0;
    s_boot_anchored = false;
    s_commanded = false;
    s_last_pose_log_ms = 0;
    if (xTaskCreate(head_task, "app_head", 4096, NULL, 5, &s_task) != pdPASS) {
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "head task started (50 Hz planner, ±45°/0..30°, auto-release=%ums, sync-before-command)",
             (unsigned)s_auto_release_ms);
    return ESP_OK;
}

void app_head_look_at(float pan_deg, float tilt_deg, uint32_t hold_ms)
{
    if (s_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_enabled) {
        xSemaphoreGive(s_lock);
        return;
    }
    s_commanded = true;   /* a real operator pose: idle drift is now allowed */
    s_hold_active = hold_ms > 0;
    s_hold_pan = pan_deg;
    s_hold_tilt = tilt_deg;
    s_hold_until = now_ms() + hold_ms;
    xSemaphoreGive(s_lock);
}

void app_head_set_target(float pan_deg, float tilt_deg)
{
    app_head_look_at(pan_deg, tilt_deg, APP_HEAD_DEFAULT_HOLD_MS);
}

void app_head_set_dance_pose(bool active, float pan_deg, float tilt_deg)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_enabled) {
        if (!active) s_dance_active = false;
        xSemaphoreGive(s_lock);
        return;
    }
    s_dance_active = active;
    if (active) {
        s_commanded = true;
        s_dance_pan = pan_deg;
        s_dance_tilt = tilt_deg;
    }
    xSemaphoreGive(s_lock);
}

void app_head_set_track_pose(bool active, float pan_deg, float tilt_deg)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_enabled) {
        if (!active) s_track_active = false;
        xSemaphoreGive(s_lock);
        return;
    }
    s_track_active = active;
    if (active) {
        s_commanded = true;
        s_track_pan = pan_deg;
        s_track_tilt = tilt_deg;
    }
    xSemaphoreGive(s_lock);
}

void app_head_set_offsets(float yaw_offset_deg, float tilt_offset_deg)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_off_yaw = yaw_offset_deg;
    s_off_tilt = tilt_offset_deg;
    s_last_sent_valid = false;
    s_commanded = false;
    xSemaphoreGive(s_lock);
}

void app_head_get_offsets(float *yaw_offset_deg, float *tilt_offset_deg)
{
    if (s_lock == NULL) {
        if (yaw_offset_deg) *yaw_offset_deg = 0.0f;
        if (tilt_offset_deg) *tilt_offset_deg = 0.0f;
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (yaw_offset_deg) *yaw_offset_deg = s_off_yaw;
    if (tilt_offset_deg) *tilt_offset_deg = s_off_tilt;
    xSemaphoreGive(s_lock);
}

void app_head_get_target(float *pan_deg, float *tilt_deg)
{
    float p = 0.0f, t = 0.0f;
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        p = s_goal_pan;
        t = s_goal_tilt;
        xSemaphoreGive(s_lock);
    }
    if (pan_deg) *pan_deg = p;
    if (tilt_deg) *tilt_deg = t;
}

void app_head_get_actual(bool *valid, float *pan_deg, float *tilt_deg)
{
    bool v = false;
    float p = 0.0f, t = 0.0f;
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        v = s_actual_valid;
        p = s_actual_pan;
        t = s_actual_tilt;
        xSemaphoreGive(s_lock);
    }
    if (valid) *valid = v;
    if (pan_deg) *pan_deg = p;
    if (tilt_deg) *tilt_deg = t;
}

void app_head_set_auto_torque_release_ms(uint32_t ms)
{
    if (s_lock == NULL) {
        s_auto_release_ms = ms;
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_auto_release_ms = ms;
    xSemaphoreGive(s_lock);
}

void app_head_set_sleeping(bool sleeping)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_sleeping == sleeping) {
        xSemaphoreGive(s_lock);
        return;
    }
    s_sleeping = sleeping;
    s_needs_sync = true;
    s_sync_retry_ticks = 0;
    if (!sleeping) {
        s_idle_pan = 0.0f;
        s_idle_tilt = 0.0f;
        s_idle_next_ms = 0;
        s_last_cmd_ms = now_ms();
    }
    xSemaphoreGive(s_lock);
}

void app_head_reset(void)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_hold_active = false;
    s_dance_active = false;
    s_idle_pan = 0.0f;
    s_idle_tilt = 0.0f;
    s_idle_next_ms = 0;
    s_goal_pan = 0.0f;
    s_goal_tilt = 0.0f;
    s_pan.vel = 0.0f;
    s_tilt.vel = 0.0f;
    s_last_sent_valid = false;
    s_last_goal_pan = 0.0f;
    s_last_goal_tilt = 0.0f;
    s_last_cmd_ms = now_ms();
    /* The planner anchor is unknown after a reset: re-read the encoders
     * before writing neutral instead of assuming we are already there. Reset
     * is itself a command (return to neutral) so s_commanded stays true. */
    s_needs_sync = true;
    s_sync_retry_ticks = 0;
    xSemaphoreGive(s_lock);
}

esp_err_t app_head_set_torque(bool enabled)
{
    /* Never energise (or touch) the bus while the master switch is off or
     * the bus was never initialised (switch off at boot). */
    if (enabled && (!s_enabled || !bsp_servo_is_initialized())) {
        return ESP_OK;
    }
    esp_err_t err = enabled ? bsp_servo_anchor_at_boot() : bsp_servo_set_torque(false);
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (err == ESP_OK) {
            s_torque_off = !enabled;
            if (enabled) {
                s_sleep_torque_dropped = false;
                s_needs_sync = true;
                s_sync_retry_ticks = 0;
                s_grace_until = now_ms() + HEAD_GRACE_MS;
            } else {
                s_last_sent_valid = false;
                s_needs_sync = true;
            }
        } else if (enabled) {
            s_needs_sync = true;
            s_sync_retry_ticks = 0;
        }
        xSemaphoreGive(s_lock);
    }
    return err;
}

void app_head_set_enabled(bool enabled)
{
    if (s_lock == NULL) {
        s_enabled = enabled;
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_enabled == enabled) {
        /* Idempotent call: release the lock or the head task + boot main
         * task deadlock when app_core_init re-applies the same switch. */
        xSemaphoreGive(s_lock);
        return;
    }
    s_enabled = enabled;
    if (!enabled) {
        s_hold_active = false;
        s_dance_active = false;
        s_last_sent_valid = false;
        /* Drop torque if the bus is up so the servos cannot hold
         * (bounded UART timeouts, cheap under s_lock). The rail cut below
         * is the slow path: ~200 ms settle, so it runs OUTSIDE s_lock —
         * camera/http/avatar callers of app_head_* must not be blocked
         * that long. */
        if (bsp_servo_is_initialized() && !s_disabled_torque_dropped) {
            (void)bsp_servo_set_torque(false);
            s_disabled_torque_dropped = true;
            s_torque_off = true;
        }
    }
    xSemaphoreGive(s_lock);

    /* Slow rail cut / fast flag clearing run outside s_lock (see above).
     * The head task owns the retry on its next tick if these fail or the
     * switch flips again mid-settle. */
    if (!enabled && !s_rail_off) {
        esp_err_t pe = bsp_py32_set_servo_power(false);
        if (pe == ESP_OK || pe == ESP_ERR_INVALID_STATE) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_rail_off = true;
            xSemaphoreGive(s_lock);
        } else {
            ESP_LOGW(TAG, "head: servo power off failed: %s (task retries)",
                     esp_err_to_name(pe));
        }
    } else if (enabled) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_idle_next_ms = 0;
        s_last_cmd_ms = now_ms();
        /* The head task raises the rail + lazy-inits + torque-on when it
         * next runs; nothing to do synchronously here beyond flag clearing
         * (the task owns the power-on ordering). */
        xSemaphoreGive(s_lock);
    }
}

bool app_head_enabled(void)
{
    return s_enabled;
}
