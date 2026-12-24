/*
 * Tracking attention latch — pure-C port of the attention-side state
 * machine in crates/stackchan-core/src/modifiers/attention_from_tracking.rs.
 *
 * The firmware-side tracker reports `Tracking` only on *change* frames
 * (frame-differencing), so a hand held still after a wave produces
 * `Holding` frames with the same target. This latch counts consecutive
 * lock-eligible ticks (Tracking, or Holding after a fresh Tracking) and
 * latches `locked` after `lock_ticks`; it releases after `release_ms`
 * since the last fresh `Tracking` tick.
 *
 * Holding is only lock-eligible after a fresh Tracking was seen, so a
 * still scene right after boot (tracker emits Holding for the first
 * idle_timeout_ms) never false-locks at the neutral pose.
 *
 * Host-testable: no ESP-IDF includes. Mirrors the Rust modifier field
 * for field so the C firmware and the Rust reference latch identically
 * on the same motion sequence.
 */

#ifndef TRACKER_LATCH_H
#define TRACKER_LATCH_H

#include "tracker_track.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Mirrors AttentionFromTracking tuning. */
typedef struct {
    uint8_t lock_ticks;      /* consecutive lock-eligible ticks to enter */
    uint32_t release_ms;     /* quiet window after last fresh Tracking */
    uint8_t consecutive;     /* running lock-eligible tick counter */
    bool have_last_tracking; /* a fresh Tracking was seen since release */
    uint32_t last_tracking_at_ms;
    bool locked;
    uint32_t locked_at_ms;
} tracker_latch_t;

/* Default tuning: TRACKING_LOCK_TICKS=3, TRACKING_RELEASE_MS=1500. */
void tracker_latch_init(tracker_latch_t *latch);

/*
 * Advance the latch by one observation. `motion` is the tracker's
 * classification for this frame; `now_ms` is wall-clock ms.
 * Returns the post-step `locked` state (also readable via the struct).
 */
bool tracker_latch_step(tracker_latch_t *latch, tracker_motion_t motion,
                        uint32_t now_ms);

/* Forget state (used on tracker reset / settings re-init). */
void tracker_latch_reset(tracker_latch_t *latch);

#ifdef __cplusplus
}
#endif

#endif /* TRACKER_LATCH_H */
