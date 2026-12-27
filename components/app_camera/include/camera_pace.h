#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* No schedule slot recorded yet (nothing has been processed). */
#define CAMERA_PACE_NO_SLOT UINT32_MAX

/* Owner-approved load cap (2026-12-27): the preview / tracker consumers of a
 * camera frame may run at most CAMERA_PACE_MAX_FPS times per second, and
 * never closer than CAMERA_PACE_MIN_INTERVAL_MS apart.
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
 * `min_interval_ms` is the minimum spacing between two processed frames; 0
 * disables pacing (every frame is processed). `slot_ms` is the slot recorded
 * by the previous processed frame, or CAMERA_PACE_NO_SLOT when none has been
 * recorded yet. `force` means the frame must be processed whatever the
 * schedule says (a pending still capture): it is never denied.
 *
 * A frame is due once at least `min_interval_ms` has elapsed since the slot;
 * the comparison is a wrap-safe unsigned difference, so a uint32 millisecond
 * clock rollover (esp_timer_get_time()/1000 wraps at ~49.7 days) is handled.
 *
 * The schedule is advanced only when a frame is processed, and by exactly one
 * interval — never more, otherwise every skipped frame would push the slot a
 * further interval into the future and the effective rate would collapse to
 * one frame per two arrivals (10 FPS at 50 ms arrivals, not 15). When a
 * processed frame arrives more than two intervals after the slot — the stream
 * was stopped, the camera was idle, or the loop was in backoff — the slot is
 * resynchronised to `now_ms` instead of chasing the old schedule, so a
 * restarted stream cannot burst to full sensor rate while it catches up.
 *
 * With the 50 ms arrivals of the 20 FPS GC0308 stream and a 67 ms interval
 * this processes 15 frames per second (746 out of 1000 simulated arrivals,
 * mean interval 67.05 ms; gaps alternate 50 ms and 100 ms). */
camera_pace_t camera_frame_pace(uint32_t now_ms, uint32_t slot_ms,
                                uint32_t min_interval_ms, bool force);

#ifdef __cplusplus
}
#endif
