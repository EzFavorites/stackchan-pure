/*
 * Face engagement state machine — pure-C port of `advance_engagement`
 * in crates/stackchan-core/src/modifiers/attention_from_tracking.rs.
 *
 * A Mealy machine over `(state, face_present, face_centroid)`:
 *   - Idle  --face+centroid--> Locking{1}
 *   - Locking{hits} --face+centroid--> Locked once hits >= lock_hits
 *   - Locked --no face--> Releasing{misses:1}
 *   - Releasing{misses} --no face--> Idle once misses >= release_misses,
 *     else Releasing{misses+1}
 *   - Locked/Releasing --face+centroid--> Locked (re-confirm)
 *   - face without centroid: state unchanged (defensive; camera task
 *     always pairs them).
 *
 * `face_present` reflects whether the firmware-side cascade fired on
 * any motion candidate this frame. Host-testable, no ESP-IDF includes.
 */

#ifndef TRACKER_ENGAGE_H
#define TRACKER_ENGAGE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TRACKER_ENGAGE_IDLE = 0,
    TRACKER_ENGAGE_LOCKING,
    TRACKER_ENGAGE_LOCKED,
    TRACKER_ENGAGE_RELEASING,
} tracker_engage_state_t;

typedef struct {
    tracker_engage_state_t state;
    uint8_t hits;        /* Locking: consecutive face hits */
    uint8_t misses;      /* Releasing: consecutive face misses */
    float face_nx;       /* Locked/Releasing: latest face centroid */
    float face_ny;
    bool has_centroid;   /* centroid payload valid */
    uint32_t locked_at_ms;
} tracker_engage_t;

/* Default tuning: FACE_LOCK_HITS=3, FACE_RELEASE_MISSES=10. */
void tracker_engage_init(tracker_engage_t *e);

/*
 * Advance by one observation. `face_present` = cascade fired this
 * frame; `face_nx/face_ny` is the centroid in [-1,1] per axis
 * (ignored unless present). `now_ms` stamps fresh Locked transitions.
 */
void tracker_engage_step(tracker_engage_t *e, bool face_present,
                         float face_nx, float face_ny, uint32_t now_ms);

void tracker_engage_reset(tracker_engage_t *e);

#ifdef __cplusplus
}
#endif

#endif /* TRACKER_ENGAGE_H */
