/*
 * Pure mapping from a desktop heartbeat snapshot to avatar affect
 * actions. Port of crates/stackchan-firmware/src/desktop_render.rs.
 * Allocation-free, host-testable (no ESP-IDF).
 */
#include "desktop_render.h"

#include <stdio.h>
#include <string.h>

dr_action_t desktop_render_apply(const desktop_render_t *s,
                                const stackchan_desktop_inbound_t *in,
                                char emotion_out[16], size_t emotion_cap,
                                uint32_t *hold_ms, bool *release_autonomy)
{
    *release_autonomy = false;
    if (s == NULL || in == NULL) return DR_ACTION_NONE;

    const char *derived = NULL;
    if (in->waiting > 0) {
        derived = "curious";
    } else if (in->running > 0) {
        derived = "happy";
    } else if (in->total > 0) {
        derived = "neutral";
    }

    if (derived != NULL) {
        if (emotion_out != NULL && emotion_cap > 0) {
            snprintf(emotion_out, emotion_cap, "%s", derived);
        }
        if (hold_ms != NULL) *hold_ms = DESKTOP_RENDER_HOLD_MS;
        return DR_ACTION_SET_EMOTION;
    }

    /* total == 0: release autonomy if we had granted one. */
    if (s->last_emotion[0] != '\0') {
        *release_autonomy = true;
    }
    return DR_ACTION_NONE;
}

/* Track the last emotion applied (caller updates this after acting). */
void desktop_render_note_emotion(desktop_render_t *s, const char *emotion)
{
    if (s == NULL) return;
    if (emotion == NULL) {
        s->last_emotion[0] = '\0';
        return;
    }
    snprintf(s->last_emotion, sizeof(s->last_emotion), "%s", emotion);
}
