/*
 * Face engagement state machine — pure-C port of `advance_engagement`
 * in crates/stackchan-core/src/modifiers/attention_from_tracking.rs.
 * See tracker_engage.h for the contract.
 */

#include "tracker_engage.h"

void tracker_engage_init(tracker_engage_t *e)
{
    e->state = TRACKER_ENGAGE_IDLE;
    e->hits = 0;
    e->misses = 0;
    e->face_nx = 0.0f;
    e->face_ny = 0.0f;
    e->has_centroid = false;
    e->locked_at_ms = 0;
}

void tracker_engage_reset(tracker_engage_t *e)
{
    tracker_engage_init(e);
}

void tracker_engage_step(tracker_engage_t *e, bool face_present,
                         float face_nx, float face_ny, uint32_t now_ms)
{
    const uint8_t lock_hits = 3;      /* FACE_LOCK_HITS */
    const uint8_t release_misses = 10; /* FACE_RELEASE_MISSES */

    if (!face_present) {
        switch (e->state) {
        case TRACKER_ENGAGE_IDLE:
        case TRACKER_ENGAGE_LOCKING:
            e->state = TRACKER_ENGAGE_IDLE;
            e->hits = 0;
            break;
        case TRACKER_ENGAGE_LOCKED: {
            e->state = TRACKER_ENGAGE_RELEASING;
            e->misses = 1;
            break;
        }
        case TRACKER_ENGAGE_RELEASING: {
            if (e->misses < 255) {
                e->misses += 1;
            }
            if (e->misses >= release_misses) {
                e->state = TRACKER_ENGAGE_IDLE;
                e->has_centroid = false;
            }
            break;
        }
        }
        return;
    }

    /* Face this frame WITHOUT a centroid: defensive — treat as "no
     * useful data" without resetting hits (Rust returns state). */
    /* (centroid is always provided by the caller; has_centroid tracks
     * whether the payload is valid for a Locked transition.) */

    switch (e->state) {
    case TRACKER_ENGAGE_IDLE:
        e->state = TRACKER_ENGAGE_LOCKING;
        e->hits = 1;
        e->face_nx = face_nx;
        e->face_ny = face_ny;
        e->has_centroid = true;
        break;
    case TRACKER_ENGAGE_LOCKING: {
        if (e->hits < 255) {
            e->hits += 1;
        }
        if (e->hits >= lock_hits) {
            e->state = TRACKER_ENGAGE_LOCKED;
            e->locked_at_ms = now_ms;
        }
        e->face_nx = face_nx;
        e->face_ny = face_ny;
        e->has_centroid = true;
        break;
    }
    case TRACKER_ENGAGE_LOCKED:
    case TRACKER_ENGAGE_RELEASING:
        e->state = TRACKER_ENGAGE_LOCKED;
        e->locked_at_ms = now_ms;
        e->face_nx = face_nx;
        e->face_ny = face_ny;
        e->has_centroid = true;
        e->misses = 0;
        break;
    }
}
