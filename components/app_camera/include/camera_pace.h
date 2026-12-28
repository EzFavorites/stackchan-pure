#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* No schedule slot recorded yet (nothing has been processed). */
#define CAMERA_PACE_NO_SLOT UINT32_MAX

/* Owner-approved load cap (2026-12-27): the preview / tracker consumers of a
 * camera frame run at a long-run average of at most CAMERA_PACE_MAX_FPS
 * frames per second — a schedule, not a strict minimum-spacing filter: the
 * slot advances by one CAMERA_PACE_MIN_INTERVAL_MS window per processed
 * frame, so on the 20 FPS (50 ms) stream the gap between consecutive
 * processed frames alternates 50 ms and 100 ms with a mean of ~67.0 ms and a
 * steady-state rate of ~14.9 FPS. Enforcing a strict "now - last >= 67 ms"
 * spacing instead would drop every other arrival (10 FPS), which is why the
 * schedule form is used.
 *
 * The cap is software pacing, not a sensor setting: the GC0308 output format
 * is fixed at build time (CONFIG_CAMERA_GC0308_DVP_RGB565_BE_320X240_20FPS)
 * and the DVP keeps producing at 20 FPS regardless. */
#define CAMERA_PACE_MAX_FPS 15u
#define CAMERA_PACE_MIN_INTERVAL_MS 67u /* ceil(1000u / CAMERA_PACE_MAX_FPS) */

/* Pacing decision for one frame that arrived at `now_ms`. */
typedef struct {
    bool process;   /* this frame may drive the consumers */
    uint32_t slot;  /* new schedule slot, for the next call */
} camera_pace_t;

/* Pure, host-testable consumer pacing for the camera task.
 *
 * `min_interval_ms` is the schedule window: one slot is consumed per
 * processed frame; 0 disables pacing (every frame is processed). `slot_ms`
 * is the schedule slot recorded by the previous processed frame, or
 * CAMERA_PACE_NO_SLOT when none has been recorded yet. `force` means the
 * frame must be processed whatever the schedule says (a pending still
 * capture): it is never denied. A processed frame is due once at least
 * `min_interval_ms` has elapsed since the slot; the comparison is a
 * wrap-safe unsigned difference, so a uint32 millisecond clock rollover
 * (esp_timer_get_time()/1000 wraps at ~49.7 days) is handled.
 *
 * Because the slot is a schedule (not the last processed timestamp), the
 * gap between consecutive processed frames is not bounded below by
 * `min_interval_ms`: a frame that arrives late enough to be due also pulls
 * the next slot to exactly one window after the previous slot, so the
 * following arrival can be processed sooner. On the 20 FPS stream (50 ms
 * arrivals) gaps alternate 50 ms / 100 ms with a mean of ~67.0 ms.
 *
 * The schedule advances only when a frame is processed, and by exactly one
 * window — never more, otherwise every skipped frame would push the slot a
 * further window into the future and the effective rate would collapse to
 * one frame per two arrivals (10 FPS at 50 ms arrivals, not 15). When a
 * processed frame arrives more than two windows after the slot — the stream
 * was stopped, the camera was idle, or the loop was in backoff — the slot is
 * resynchronised to `now_ms` instead of chasing the old schedule, so a
 * restarted stream cannot burst to full sensor rate while it catches up.
 *
 * With the 50 ms arrivals of the 20 FPS GC0308 stream and a 67 ms window
 * this processes 746 out of 1000 simulated arrivals (15 per 1000 ms window)
 * with a mean interval of ~67.0 ms. */
camera_pace_t camera_frame_pace(uint32_t now_ms, uint32_t slot_ms,
                                uint32_t min_interval_ms, bool force);

#ifdef __cplusplus
}
#endif
