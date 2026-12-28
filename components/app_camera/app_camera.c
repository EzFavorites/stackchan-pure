/*
 * Camera task — GC0308 capture via esp_video (BSP wrapper in bsp_cores3).
 *
 * Mirrors crates/stackchan-firmware/src/camera.rs behaviour for the
 * HTTP camera routes:
 *   - POST /camera/capture queues a still; the next completed frame is
 *     written raw RGB565 big-endian to /sd/CAPTURE.565 (153600 bytes).
 *   - GET /camera/snapshot reads that file (app_web).
 *   - camera_mode is display-only: while on, each frame's big-endian bytes
 *     are blitted to the LCD as-is (the avatar task skips its own face
 *     blit in camera mode). Tracking/preview never gate capture.
 *
 * The DVP stream runs continuously at the sensor's fixed 20 FPS so captures
 * are prompt, matching upstream xiaozhi/StackChan and the Rust task, but the
 * per-frame consumers (preview blit / luma stats / tracker / cascade /
 * perception publish) are paced to 15 FPS by camera_pace.h: a frame that
 * arrives before its slot is still fetched and released, so the driver queue
 * keeps cycling at sensor rate while only ~15 frames per second are read out
 * of PSRAM and pushed to the panel.
 */

#include "app_camera.h"

#include "app_avatar.h"
#include "app_settings.h"
#include "app_head.h"
#include "app_health.h"
#include "bsp_cores3.h"
#include "bsp_sd.h"
#include "camera_follow.h"
#include "camera_frame.h"
#include "camera_pace.h"
#include "tracker_cascade.h"
#include "tracker_engage.h"
#include "tracker_latch.h"
#include "tracker_track.h"
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "hw_trace.h"
#include <string.h>


static const char *TAG = "app/camera";

static TaskHandle_t s_task;

static volatile bool s_available;
static volatile bool s_capture_pending;

static bool s_latch_was_locked;
/* Camera-follow edge detection: when the switch drops, the tracking hold
 * and engagement latch are cleared once so the head returns to idle. */
static bool s_follow_prev = true;
static tracker_latch_t s_latch;
static tracker_t s_tracker;
static bool s_tracker_ready;
static uint32_t s_last_step_ms;

/* Face cascade (Viola–Jones) overlay state. The cascade's ~80–120 ms
 * cost is amortised across camera frames: it only starts on the
 * CASCADE_PERIOD-th frame and then yields per slice. `s_last_face` is
 * replayed on intervening frames so engagement hysteresis sees a stable
 * signal across the full cadence. Mirrors camera.rs. */
static tracker_engage_t s_engage;
static bool s_have_pending;
static tracker_centroid_scan_t s_pending_cascade;
static bool s_last_face_present;
static float s_last_face_nx;
static float s_last_face_ny;
static uint8_t s_cascade_phase;
/* 96x96 ROI integral images (~122 KiB), PSRAM-resident. NULL when the
 * allocation fails — the cascade is then skipped (tracking-only). */
static tracker_cascade_scratch_t *s_cascade_scratch;
/* tracker_step working set (~3.25 KiB: current luma grid, temporal mask,
 * blob list, flood-fill stacks). Moved off the 4096 B camera-task stack
 * into PSRAM — mirrors s_cascade_scratch. NULL when allocation fails
 * (tracking is then skipped rather than overflowing the stack). */
static tracker_scratch_t *s_tracker_scratch;

/* HW trace: per-segment frame-loop timings (esp_timer µs, sums+maxes,
 * one [hw]camera line every 32 PROCESSED frames). Segments: fetch (incl. the
 * DQBUF wait, taken on every arrival at sensor rate and averaged over
 * `arrivals` so it stays comparable with the pre-pacing baseline), blit,
 * track (tracker+cascade+head pose), pub (engage+perception publish),
 * interval (start-to-start of consecutive frames that passed the 15 FPS pace
 * gate, so its mean is ~67 ms, not the ~50 ms arrival period). `skips` counts
 * the arrivals released without consumer work. ~100 B internal .bss. */
static struct {
    int64_t fetch_sum, fetch_max;
    int64_t blit_sum, blit_max;
    int64_t track_sum, track_max;
    int64_t pub_sum, pub_max;
    int64_t int_sum, int_max;
    uint32_t n, fails, skips, arrivals;
} s_perf;
static int64_t s_prev_frame_us;
/* Consumer pacing schedule slot (see camera_pace.h): the earliest
 * esp_timer-ms at which the next frame may drive the consumers. */
static uint32_t s_pace_slot_ms = CAMERA_PACE_NO_SLOT;

/* Luma stats cadence: log the first frame and then every N frames, to
 * separate a dark/grey sensor-AEC defect (tight, low luma) from a blit
 * luma bug (normal spread). One [hw]camera stats line per N frames. */
#define CAM_STATS_EVERY 32u
static uint32_t s_stats_frame;

/* Drag-dead hardening: when the GC0308 DVP stream is persistently broken
 * (truncated frames -> every DQBUF times out) or no consumer wants frames,
 * stop the DVP stream so its 20 FPS `RX:` error events + 1 s DQBUF blocks +
 * shared-I2C load stop dragging the sensor (IMU) task into a watchdog
 * reset loop. Re-arm when a consumer appears or the backoff expires. */
#define CAM_STOP_ON_FAIL 2          /* consecutive fetch fails before we stop */
#define CAM_STOP_BACKOFF_MS 3000u   /* how long to keep a fail-stopped stream off */
#define CAM_IDLE_POLL_MS 250u       /* poll period while the stream is stopped */
/* Start-fail hardening: when bsp_camera_start_streaming() fails (e.g.
 * DVP internal-DMA memory allocation fail under heavy fragmentation),
 * do not spin every 250 ms forever. After CAM_START_FAIL_MAX attempts,
 * back off for CAM_START_BACKOFF_MS before trying again. */
#define CAM_START_FAIL_MAX 3u       /* consecutive start attempts before backoff */
#define CAM_START_BACKOFF_MS 8000u  /* park window when start keeps failing */
static uint32_t s_consec_fails;
static uint32_t s_start_fails;      /* consecutive bsp_camera_start_streaming() fails */
static bool s_want_prev;            /* previous loop iteration's consumer gate */
static uint32_t s_stream_stopped_until;  /* esp_timer ms; 0 = no backoff pending */

static void save_capture(const uint8_t *data, size_t len)
{
    if (!bsp_sd_mounted()) {
        ESP_LOGW(TAG, "capture skipped — no SD mounted");
        return;
    }
    bsp_sd_bus_begin();
    FILE *fp = fopen(BSP_SD_CAPTURE_PATH, "wb");
    if (fp == NULL) {
        bsp_sd_bus_end();
        ESP_LOGW(TAG, "capture open %s failed", BSP_SD_CAPTURE_PATH);
        return;
    }
    size_t written = fwrite(data, 1, len, fp);
    int ferr = fclose(fp);
    bsp_sd_bus_end();
    if (written != len || ferr != 0) {
        ESP_LOGW(TAG, "capture write failed (%u/%u bytes)",
                 (unsigned)written, (unsigned)len);
        return;
    }
    ESP_LOGI(TAG, "capture saved to %s (%u bytes raw RGB565 BE)",
             BSP_SD_CAPTURE_PATH, (unsigned)len);
}

static uint32_t now_ms_cam(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* Re-checked inside the display lock: the camera task decided to blit
 * this frame after reading camera_mode/lcd_enabled, but the avatar may
 * have exited camera mode (and rendered a face) in the meantime. Withdraw
 * the stale preview instead of overwriting the display. */
static bool camera_should_blit(void)
{
    return app_avatar_camera_mode() && app_avatar_lcd_enabled();
}


/* Compose the runtime tracker config: defaults plus the operator-tunable
 * overlay from STACKCHAN.RON (lens FOV, EMA smoothing, orientation flips).
 * Falls back to the bare default when no SD config is loaded yet. */
static void build_tracker_config(tracker_config_t *out)
{
    *out = *tracker_default_config();
    app_settings_t cfg;
    if (app_settings_get(&cfg) == ESP_OK) {
        out->fov_h_deg = cfg.fov_h_deg;
        out->fov_v_deg = cfg.fov_v_deg;
        out->target_smoothing_alpha = cfg.target_smoothing_alpha;
        out->flip_x = cfg.flip_x;
        out->flip_y = cfg.flip_y;
        ESP_LOGI(TAG, "tracker overlay applied (fov_h=%.2f fov_v=%.2f alpha=%.3f flip_x=%d flip_y=%d)",
                 (double)cfg.fov_h_deg, (double)cfg.fov_v_deg,
                 (double)cfg.target_smoothing_alpha, (int)cfg.flip_x,
                 (int)cfg.flip_y);
    } else {
        ESP_LOGI(TAG, "tracker overlay skipped — no SD config snapshot");
    }
}

static void camera_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "camera task running");

    /* Initialise the block-grid tracker with the settings overlay. */
    tracker_config_t tcfg;
    build_tracker_config(&tcfg);
    tracker_init(&s_tracker, &tcfg);
    tracker_latch_init(&s_latch);
    tracker_engage_init(&s_engage);
    s_last_step_ms = now_ms_cam();
    s_tracker_ready = true;
    s_have_pending = false;
    s_last_face_present = false;
    s_cascade_phase = 0;
    s_cascade_scratch = (tracker_cascade_scratch_t *)heap_caps_malloc(
        sizeof(tracker_cascade_scratch_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_cascade_scratch == NULL) {
        ESP_LOGW(TAG, "cascade scratch alloc failed; tracking-only");
    }
    s_tracker_scratch = (tracker_scratch_t *)heap_caps_malloc(
        sizeof(tracker_scratch_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_tracker_scratch == NULL) {
        ESP_LOGW(TAG, "tracker scratch alloc failed; tracking skipped");
    }



    for (;;) {
        const uint8_t *data = NULL;
        size_t len = 0;
        uint16_t w = 0, h = 0;
        uint32_t fmt = 0;
        int64_t t_frame = esp_timer_get_time();  /* frame-start */
        int64_t t_blit0, t_blit1;
        int64_t t_fetch0;
        int64_t t_track0 = t_frame, t_track1;
        int64_t t_pub0, t_pub1;
        bool released = false;
        /* Drag-dead gating: only run the DVP while a consumer wants frames
         * (preview blit, follow/tracking, or a pending capture). With no
         * consumer, stop the stream and poll lightly — a truncated sensor
         * then can't spam 20 FPS `RX:` errors + 1 s DQBUF blocks + shared
         * I2C load into the sensor (IMU) task. Re-arm on the next consumer
         * or after a fail-stopped backoff window. */
        /* WAKE/CAMERA 2选1 (owner): the wake-word detector and the
         * camera-follow pipeline are mutually exclusive, both on core 1.
         * The camera may only stream while the bot is awake (a wake word
         * opened a listen window); at idle the wake detector owns core 1 and
         * the camera stays stopped. Preview (`camera_mode`) and a pending
         * capture keep their original priority and are NOT gated. */
        bool woken = app_avatar_is_awake();
        bool follow = app_avatar_camera_follow();
        /* WAKE gate (owner) continued: `tracking` (follow && woken) and its
         * enable/disable bookkeeping are computed HERE, at the top of the
         * loop, NOT after the frame fetch below. The `!want` idle poll
         * (camera_mode off + follow on + bot asleep) would `continue`
         * before a post-fetch release block could run, leaving
         * s_follow_prev latched true, the head's s_track_active latched on,
         * latch / engage / last_face stale and no neutral perception
         * published -- so `look_at` (HTTP/BLE/ESP-NOW/MCP) was silently
         * dropped while the bot slept. No frame is held at this point (the
         * previous iteration released it at the bottom of the loop), so the
         * bookkeeping below needs no bsp_camera_release(). */
        bool tracking = follow && woken;
        /* Edge detection lives in camera_follow_edge() (host-tested): the
         * release side effects below are gated on its action, so the idle
         * poll still releases the hold even with servo_enabled=false (the
         * servo gating is deeper, in app_head). */
        camera_follow_action_t fa = camera_follow_edge(tracking, &s_follow_prev);
        if (fa == CAMERA_FOLLOW_RESYNC) {
            /* Tracking just re-enabled: restart the tracker cadence so the
             * first step doesn't see a giant dt from the disabled gap. */
            s_last_step_ms = now_ms_cam();
        }
        if (fa == CAMERA_FOLLOW_RELEASE) {
            /* Tracking just stopped (follow disabled or bot asleep):
             * release the tracking hold so the head returns to idle, forget
             * the latch + engagement hysteresis and publish a neutral
             * perception (gaze stops tracking). */
            app_head_set_track_pose(false, 0.0f, 0.0f);
            tracker_latch_reset(&s_latch);
            tracker_engage_reset(&s_engage);
            s_latch_was_locked = false;
            s_have_pending = false;
            s_last_face_present = false;
            s_last_face_nx = s_last_face_ny = 0.0f;
            app_avatar_perception_t p;
            memset(&p, 0, sizeof(p));
            app_avatar_set_perception(&p);
        }
        bool want = (app_avatar_camera_mode() && app_avatar_lcd_enabled())
                 || tracking
                 || s_capture_pending;
        if (!want) {
            if (bsp_camera_streaming()) {
                bsp_camera_stop_streaming();
            }
            s_consec_fails = 0;
            s_start_fails = 0;
            s_want_prev = false;
            s_prev_frame_us = 0; /* the idle poll gap is not a frame interval */
            vTaskDelay(pdMS_TO_TICKS(CAM_IDLE_POLL_MS));
            continue;
        }
        /* Reset start backoff when a consumer JUST appeared (user pressed
         * button to switch to preview, or bot woke up and wants follow). */
        if (!s_want_prev) {
            s_want_prev = true;
            s_start_fails = 0;
            s_stream_stopped_until = 0;
        }
        if (!bsp_camera_streaming()) {
            uint32_t now = now_ms_cam();
            if (s_stream_stopped_until != 0 && now < s_stream_stopped_until) {
                /* still inside a fail-stopped / start-failed backoff window */
                s_prev_frame_us = 0;
                vTaskDelay(pdMS_TO_TICKS(CAM_IDLE_POLL_MS));
                continue;
            }
            if (bsp_camera_start_streaming() != ESP_OK) {
                s_start_fails++;
                if (s_start_fails >= CAM_START_FAIL_MAX) {
                    s_start_fails = 0;
                    s_stream_stopped_until = now + CAM_START_BACKOFF_MS;
                    int start_errno = bsp_camera_last_errno();
                    HW_LOGW("camera", "start stream failed x%u (errno=%d) -> backoff %u ms",
                            (unsigned)CAM_START_FAIL_MAX, start_errno,
                            (unsigned)CAM_START_BACKOFF_MS);
                }
                s_prev_frame_us = 0;
                vTaskDelay(pdMS_TO_TICKS(CAM_IDLE_POLL_MS));
                continue;
            }
            s_consec_fails = 0;
            s_start_fails = 0;
            s_stream_stopped_until = 0;
        }
        t_fetch0 = esp_timer_get_time();
        esp_err_t err = bsp_camera_fetch(&data, &len, &w, &h, &fmt);
        {
            int64_t us = esp_timer_get_time() - t_fetch0;
            s_perf.arrivals++;
            s_perf.fetch_sum += us;
            if (us > s_perf.fetch_max) s_perf.fetch_max = us;
        }
        /* A short frame (len < CAMERA_FRAME_BYTES) is a broken-stream
         * signal too. bsp_camera_fetch returns ESP_OK for a truncated
         * DVP buffer (it never inspects bytesused), so without this
         * check the camera task would process the short frame at full
         * speed (busy loop) while the DVP worker also spins -> the IDLE
         * task starves and TaskWdt resets the system. Count it on the
         * same s_consec_fails / CAM_STOP_ON_FAIL path so the stream is
         * stopped and backed off instead of spinning forever.
         * The rule lives in camera_frame_classify() so the truncation
         * semantics are host-testable (tests/test_camera_frame.c). */
        camera_frame_verdict_t verdict =
            camera_frame_classify(err, len, CAMERA_FRAME_BYTES);
        if (verdict != CAMERA_FRAME_GOOD) {
            bool short_frame = (verdict == CAMERA_FRAME_TRUNCATED);
            if (short_frame) {
                /* Truncated frame: fetch held the buffer; return it to
                 * the DVP before stopping or delaying. */
                bsp_camera_release();
            }
            s_perf.fails++;
            s_consec_fails++;
            if (s_consec_fails >= CAM_STOP_ON_FAIL) {
                /* Persistent failure: stop the DVP stream for a backoff
                 * window so the truncated sensor's 20 FPS `RX:` spam +
                 * DQBUF blocks + I2C contention stop dragging the sensor
                 * task (IMU) into a watchdog reset loop. */
                s_consec_fails = 0;
                s_stream_stopped_until = now_ms_cam() + CAM_STOP_BACKOFF_MS;
                if (bsp_camera_streaming()) {
                    bsp_camera_stop_streaming();
                }
                HW_LOGW("camera", "%s x%u -> stop DVP %lu ms",
                        short_frame ? "short frame" : "fetch fail",
                        (unsigned)CAM_STOP_ON_FAIL,
                        (unsigned long)CAM_STOP_BACKOFF_MS);
            } else if (s_perf.fails == 1 || (s_perf.fails % 64u) == 0) {
                HW_LOGW("camera", "%s #%u%s",
                        short_frame ? "short frame" : "fetch fail",
                        (unsigned)s_perf.fails,
                        short_frame ? " (truncated)" : "");
            }
            s_prev_frame_us = 0;
            vTaskDelay(pdMS_TO_TICKS(CAM_IDLE_POLL_MS));
            continue;
        }
        s_consec_fails = 0;
        /* Consumer pacing (owner-approved 15 FPS cap): the DVP keeps
         * producing at the sensor's fixed 20 FPS format; only the frame's
         * consumers (luma stats / preview blit / tracker / cascade /
         * perception publish) are throttled. An early frame is still fetched
         * and released above/below so the driver queue keeps cycling and the
         * fetch timing stays representative. A pending capture is never
         * denied: it passes `force` and takes the next fetched frame
         * immediately, while still consuming its slot so the cap holds.
         * The gate sits after the fetch-verdict reset so a bad frame never
         * burns a slot. */
        camera_pace_t pace = camera_frame_pace(now_ms_cam(), s_pace_slot_ms,
                                               CAMERA_PACE_MIN_INTERVAL_MS,
                                               s_capture_pending);
        s_pace_slot_ms = pace.slot;
        if (!pace.process) {
            s_perf.skips++;
            bsp_camera_release();
            continue;
        }
        if (s_prev_frame_us != 0) {
            int64_t dt = t_frame - s_prev_frame_us;
            s_perf.int_sum += dt;
            if (dt > s_perf.int_max) s_perf.int_max = dt;
        }
        s_prev_frame_us = t_frame;
        /* Luma stats: first frame + every CAM_STATS_EVERY frames. Splits a
         * sensor-AEC dark/grey preview (low, tight luma) from a blit bug. */
        if (++s_stats_frame == 1 || (s_stats_frame % CAM_STATS_EVERY) == 0) {
            camera_frame_stats_t st;
            camera_frame_stats(data, (len >= CAMERA_FRAME_BYTES) ? CAMERA_FRAME_PIXELS : 0, &st);
            if (st.valid) {
                HW_LOGI("camera", "stats f=%u lum avg=%lu min=%lu max=%lu (of %u px)",
                        (unsigned)s_stats_frame,
                        (unsigned long)(st.lum_sum / (st.pixels ? st.pixels : 1u)),
                        (unsigned long)st.lum_min, (unsigned long)st.lum_max,
                        (unsigned)st.pixels);
            }
        }
        if (s_capture_pending) {
            s_capture_pending = false;
            if (len >= CAMERA_FRAME_BYTES) {
                ESP_LOGI(TAG, "capture frame %ux%u pixfmt=0x%08x bytes=%u",
                         (unsigned)w, (unsigned)h, (unsigned)fmt,
                         (unsigned)len);
                int64_t t_save0 = esp_timer_get_time();
                save_capture(data, CAMERA_FRAME_BYTES);
                {
                    int64_t us = esp_timer_get_time() - t_save0;
                    if (us > 100000) { /* > 100 ms on the SD SPI3 bus */
                        HW_LOGW("camera", "capture save %lus (SD)",
                                (unsigned long)us);
                    }
                }
            } else {
                ESP_LOGW(TAG, "capture frame short (%u < %u bytes)",
                         (unsigned)len, (unsigned)CAMERA_FRAME_BYTES);
            }
        }
        if (app_avatar_camera_mode() && app_avatar_lcd_enabled() &&
            len >= CAMERA_FRAME_BYTES) {
            /* Push the frame straight from the mmap buffer: its bytes are
             * already wire (big-endian) order, so the panel blit copies
             * them as-is -- no swap, no intermediate buffer.
             * lcd_enabled=false pauses every panel write (backlight off).
             * `camera_should_blit` is re-checked inside the display lock
             * so a frame whose preview mode flipped off in the meantime
             * (the avatar may have rendered a face) is withdrawn instead
             * of overwriting the display with a stale preview. */
            t_blit0 = esp_timer_get_time();
            esp_err_t berr = bsp_display_blit_be(data, camera_should_blit);
            t_blit1 = esp_timer_get_time();
            if (berr != ESP_OK) {
                /* Failed (or withdrawn) preview: force the avatar to
                 * repaint the face on its next render cycle so the LCD is
                 * never left holding a partial/stale camera frame. */
                HW_LOGW("camera", "preview blit skipped/failed: %s",
                        esp_err_to_name(berr));
                app_avatar_force_redraw();
                app_health_record(APP_EVENT_WARN,
                                  "camera preview blit failed");
            }
            {
                int64_t us = t_blit1 - t_blit0;
                s_perf.blit_sum += us;
                if (us > s_perf.blit_max) s_perf.blit_max = us;
            }
        }
        if (s_tracker_ready && s_tracker_scratch != NULL &&
            len >= CAMERA_FRAME_BYTES && tracking) {
            uint32_t now = now_ms_cam();
            uint32_t dt_ms = now - s_last_step_ms;
            s_last_step_ms = now;
            tracker_outcome_t o = tracker_step(&s_tracker, data, len, dt_ms,
                                              s_tracker_scratch);
            bool locked = tracker_latch_step(&s_latch, o.motion, now);

            /* ---- Face cascade gating (mirrors camera.rs) ----
             * Scan ROI centroid: motion candidate -> largest blob;
             * none -> skip (engagement releases via miss path).
             * Run only every CASCADE_PERIOD-th frame; replay
             * last_face on intervening frames so engagement sees a
             * stable signal. */
            bool scoring_frame = (s_cascade_phase == 0);
            s_cascade_phase = (uint8_t)((s_cascade_phase + 1) % 16);
            bool has_scan_centroid = (o.candidate_count > 0);
            float scan_nx = has_scan_centroid ? o.candidates[0].nx : 0.0f;
            float scan_ny = has_scan_centroid ? o.candidates[0].ny : 0.0f;

            if (has_scan_centroid && scoring_frame && !s_have_pending &&
                s_cascade_scratch != NULL) {
                if (tracker_cascade_scan_begin(
                        &tracker_frontal_face, data, len, w, h, scan_nx,
                        scan_ny, 96, s_cascade_scratch,
                        &s_pending_cascade)) {
                    s_have_pending = true;
                } else {
                    s_last_face_present = false;
                }
            } else if (!has_scan_centroid) {
                s_have_pending = false;
                s_last_face_present = false;
            }

            /* Advance a pending sweep cooperatively. */
            if (s_have_pending) {
                tracker_scan_result_t r =
                    tracker_cascade_scan_slice(&s_pending_cascade, 32);
                if (r.status == TRACKER_SCAN_DONE) {
                    s_have_pending = false;
                    if (r.found) {
                        s_last_face_nx = r.detection.centroid_nx;
                        s_last_face_ny = r.detection.centroid_ny;
                    } else {
                        s_last_face_present = false;
                    }
                }
            }

            t_track1 = esp_timer_get_time();
            {
                int64_t us = t_track1 - t_track0;
                s_perf.track_sum += us;
                if (us > s_perf.track_max) s_perf.track_max = us;
            }

            /* The camera frame is fully consumed here (tracker_step +
             * cascade scan_begin copied its ROI into scratch; the slice
             * reads only scratch). Release the mmap buffer before the
             * possibly lock-blocked head + engage + perception publish,
             * so the DVP can refill it while we wait on avatar / head
             * locks. */
            bsp_camera_release();
            released = true;

            /* Head pose is commanded after the release: set_track_pose
             * can block on the head lock, and the DVP needs this buffer
             * back to keep the pipeline full. */
            if (locked) {
                app_head_set_track_pose(true, o.target.pan_deg, o.target.tilt_deg);
            } else if (s_latch_was_locked) {
                app_head_set_track_pose(false, 0.0f, 0.0f);
            }
            s_latch_was_locked = locked;

            t_pub0 = esp_timer_get_time();

            /* Advance engagement hysteresis with this frame's face. */
            tracker_engage_step(&s_engage, s_last_face_present,
                                s_last_face_nx, s_last_face_ny, now);

            /* Publish the tracking observation to the avatar's gaze /
             * expression path (mirrors camera.rs CAMERA_TRACKING_SIGNAL
             * -> render task -> entity.perception.tracking). */
            app_avatar_perception_t p;
            memset(&p, 0, sizeof(p));
            p.attention = locked ? APP_AVATAR_ATTENTION_TRACKING
                                 : APP_AVATAR_ATTENTION_NONE;
            p.track_pan_deg = o.target.pan_deg;
            p.track_tilt_deg = o.target.tilt_deg;
            p.engaged = (s_engage.state == TRACKER_ENGAGE_LOCKED);
            p.has_face_centroid = s_last_face_present;
            p.face_nx = s_last_face_nx;
            p.face_ny = s_last_face_ny;
            app_avatar_set_perception(&p);
            t_pub1 = esp_timer_get_time();
            {
                int64_t us = t_pub1 - t_pub0;
                s_perf.pub_sum += us;
                if (us > s_perf.pub_max) s_perf.pub_max = us;
            }
        }

        /* Not released above when the tracker is disabled or the frame is
         * short (no `data` consumer): re-queue it for the DVP. */
        if (!released) {
            bsp_camera_release();
        }

        /* Perf log lives outside the tracker block so preview-only streams
         * (tracker gated off while asleep) still emit the f32 streaming
         * proof; track/pub then read 0. */
        if (++s_perf.n >= 32) {
            HW_LOGI("camera",
                    "f32 int=%lu/%lu fetch=%lu/%lu blit=%lu/%lu"
                    " track=%lu/%lu pub=%lu/%lu fails=%lu skip=%lu hwm=%u",
                    (unsigned long)(s_perf.int_sum / s_perf.n),
                    (unsigned long)s_perf.int_max,
                    (unsigned long)(s_perf.fetch_sum / s_perf.arrivals),
                    (unsigned long)s_perf.fetch_max,
                    (unsigned long)(s_perf.blit_sum / s_perf.n),
                    (unsigned long)s_perf.blit_max,
                    (unsigned long)(s_perf.track_sum / s_perf.n),
                    (unsigned long)s_perf.track_max,
                    (unsigned long)(s_perf.pub_sum / s_perf.n),
                    (unsigned long)s_perf.pub_max,
                    (unsigned long)s_perf.fails,
                    (unsigned long)s_perf.skips,
                    (unsigned)uxTaskGetStackHighWaterMark(s_task));
            s_perf.n = 0;
            s_perf.skips = 0;
            s_perf.arrivals = 0;
            s_perf.fetch_sum = s_perf.fetch_max = 0;
            s_perf.blit_sum = s_perf.blit_max = 0;
            s_perf.track_sum = s_perf.track_max = 0;
            s_perf.pub_sum = s_perf.pub_max = 0;
            s_perf.int_sum = s_perf.int_max = 0;
        }
    }
}
esp_err_t app_camera_init(void)
{
    if (s_task != NULL) {
        return ESP_OK;
    }
    esp_err_t err = bsp_camera_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "camera unavailable (%s); capture/preview disabled",
                 esp_err_to_name(err));
        return ESP_OK; /* non-fatal, mirrors audio/display init */
    }
    /* 4096 B was too small: camera_task's frame alone is 1712 B (measured
     * with -fstack-usage; heavy inlining of blit/classify/tracker paths),
     * and the runtime peak adds the non-inlined callee chains (esp_log
     * printf, cascade slice 144+96+80 B, the ESP-LCD
     * draw_bitmap path) that run the DVP pipeline + display blit on one task.
     * A 4096 B stack overflows under follow+blit load. */
    /* STAGED core split: camera and dvp_task stay on core 1 together (the
     * DVP pipeline must not straddle cores). This differs from the original,
     * which put wake_word + camera on one core under a cooperative executor
     * where they could not starve each other; FreeRTOS is preemptive, so the
     * split is by measured load. Re-evaluate when detect() returns to the
     * original's ~9.25 ms/chunk. */
    if (xTaskCreatePinnedToCore(camera_task, "camera", 8192, NULL, 5,
                                &s_task, 1) != pdPASS) {
        s_task = NULL;
        ESP_LOGW(TAG, "camera task create failed");
        /* Camera is streaming but has no consumer: tear it down so the
         * fd + PSRAM mmap buffers are not leaked for the rest of boot. */
        bsp_camera_deinit();
        return ESP_FAIL;
    }
    s_available = true;
    return ESP_OK;
}

bool app_camera_available(void)
{
    return s_available;
}

void app_camera_request_capture(void)
{
    s_capture_pending = true;
}
