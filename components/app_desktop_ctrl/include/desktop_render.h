#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "stackchan_desktop_protocol.h"

/*
 * Pure mapping from a desktop heartbeat snapshot to the avatar's
 * existing affect surfaces. Port of
 * `crates/stackchan-firmware/src/desktop_render.rs`.
 *
 * The desktop guarantees a keepalive snapshot every ~10 s, so each
 * derived emotion is held for two keepalive intervals
 * (DESKTOP_RENDER_HOLD_MS): long enough to ride out one dropped
 * notification, short enough that a silently dead link falls back to
 * autonomy within one hold window.
 *
 * Host-testable: the snapshot in, an action out. The device caller
 * performs the action (set emotion with hold, push the toast, release
 * autonomy).
 */

#ifdef __cplusplus
extern "C" {
#endif

#define DESKTOP_RENDER_HOLD_MS 25000u

/* What the caller should do after applying a snapshot. */
typedef enum {
    /* No autonomy override (total == 0); release if previously set. */
    DR_ACTION_NONE = 0,
    /* Set `emotion_out` with the hold. */
    DR_ACTION_SET_EMOTION,
} dr_action_t;

typedef struct {
    /* Emotion last applied (edge-detection so the caller can log only
     * on transitions instead of at every keepalive). */
    char last_emotion[16];
} desktop_render_t;

/* Map one snapshot to an action. `emotion_out` holds a wire emotion
 * string ("curious"/"happy"/"neutral") when the action is SET_EMOTION.
 * Returns the action; `release_autonomy` is set when the caller must
 * drop a previously granted autonomy override. */
dr_action_t desktop_render_apply(const desktop_render_t *s,
                                const stackchan_desktop_inbound_t *in,
                                char emotion_out[16], size_t emotion_cap,
                                uint32_t *hold_ms, bool *release_autonomy);

/* Track the last emotion the caller applied, so a later idle snapshot
 * releases autonomy (and a later non-idle one is an edge transition). */
void desktop_render_note_emotion(desktop_render_t *s, const char *emotion);

#ifdef __cplusplus
}
#endif
