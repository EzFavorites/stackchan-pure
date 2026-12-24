/*
 * Tracking attention latch — pure-C port of the attention-side state
 * machine in crates/stackchan-core/src/modifiers/attention_from_tracking.rs.
 * See tracker_latch.h for the contract.
 */

#include "tracker_latch.h"

void tracker_latch_init(tracker_latch_t *latch)
{
    latch->lock_ticks = 3;
    latch->release_ms = 1500;
    latch->consecutive = 0;
    latch->have_last_tracking = false;
    latch->last_tracking_at_ms = 0;
    latch->locked = false;
    latch->locked_at_ms = 0;
}

void tracker_latch_reset(tracker_latch_t *latch)
{
    latch->consecutive = 0;
    latch->have_last_tracking = false;
    latch->last_tracking_at_ms = 0;
    latch->locked = false;
    latch->locked_at_ms = 0;
}

bool tracker_latch_step(tracker_latch_t *latch, tracker_motion_t motion,
                        uint32_t now_ms)
{
    /* Mirror the Rust lock_eligible gate: only Tracking, or Holding
     * after a fresh Tracking, advances the counter. */
    bool fresh = (motion == TRACKER_MOTION_TRACKING);
    bool lock_eligible = false;
    if (motion == TRACKER_MOTION_TRACKING) {
        lock_eligible = true;
    } else if (motion == TRACKER_MOTION_HOLDING) {
        lock_eligible = latch->have_last_tracking;
    }

    if (lock_eligible) {
        if (latch->consecutive < 255) {
            latch->consecutive += 1;
        }
        if (fresh) {
            latch->have_last_tracking = true;
            latch->last_tracking_at_ms = now_ms;
        }
    } else {
        latch->consecutive = 0;
    }

    if (latch->consecutive >= latch->lock_ticks) {
        if (!latch->locked) {
            latch->locked = true;
            latch->locked_at_ms = now_ms;
        }
        return true;
    }

    /* Not enough sustained motion to lock. If already locked, hold
     * until the release window since the last fresh Tracking expires. */
    if (latch->locked) {
        uint32_t elapsed = 0;
        if (latch->have_last_tracking) {
            elapsed = (now_ms >= latch->last_tracking_at_ms)
                          ? (now_ms - latch->last_tracking_at_ms)
                          : 0;
        } else {
            elapsed = UINT32_MAX;
        }
        if (elapsed >= latch->release_ms) {
            latch->locked = false;
            latch->have_last_tracking = false;
            latch->last_tracking_at_ms = 0;
        }
    }
    return latch->locked;
}
