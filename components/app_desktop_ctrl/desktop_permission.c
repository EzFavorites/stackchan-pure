/*
 * Pure decision state machine for desktop permission prompts.
 * Port of crates/stackchan-firmware/src/desktop_permission.rs.
 * Allocation-free, host-testable (no ESP-IDF).
 */
#include "desktop_permission.h"

#include <stdio.h>
#include <string.h>

void dp_reset(dp_state_t *s)
{
    if (s == NULL) return;
    memset(s, 0, sizeof(*s));
}

dp_prompt_event_t dp_on_prompt(dp_state_t *s,
                              const char *id, uint32_t now_ms)
{
    if (s == NULL) return DP_PROMPT_NONE;
    const char *new_id = (id != NULL) ? id : "";

    if (new_id[0] == '\0') {
        /* Falling edge — desktop withdrew the prompt. */
        if (s->prompt_id[0] != '\0') {
            s->prompt_id[0] = '\0';
            s->armed = false;
            return DP_PROMPT_WITHDRAWN;
        }
        return DP_PROMPT_NONE;
    }

    if (s->prompt_id[0] != '\0' && strcmp(s->prompt_id, new_id) == 0) {
        return DP_PROMPT_NONE; /* same prompt, no transition */
    }

    dp_prompt_event_t ev = (s->prompt_id[0] != '\0') ? DP_PROMPT_REPLACED
                                                     : DP_PROMPT_ARRIVED;
    snprintf(s->prompt_id, sizeof(s->prompt_id), "%s", new_id);
    s->prompt_at_ms = now_ms;
    s->armed = false;
    return ev;
}

dp_decision_t dp_on_touch(dp_state_t *s, uint8_t left, uint8_t centre,
                         uint8_t right, uint32_t now_ms)
{
    if (s == NULL) return DP_DECISION_NONE;

    /* Expire stale armed half-tap and the decision latch. */
    if (s->armed && now_ms - s->armed_at_ms >= DP_TAP_TWICE_WINDOW_MS) {
        s->armed = false;
    }
    if (s->last_id[0] != '\0' &&
        now_ms - s->last_at_ms >= DP_DECISION_LATCH_MS) {
        s->last_id[0] = '\0';
    }

    /* Release edges only (held -> not held). */
    bool left_rel = s->held[DP_ZONE_LEFT] && left == 0;
    bool centre_rel = s->held[DP_ZONE_CENTRE] && centre == 0;
    bool right_rel = s->held[DP_ZONE_RIGHT] && right == 0;
    s->held[DP_ZONE_LEFT] = (left != 0);
    s->held[DP_ZONE_CENTRE] = (centre != 0);
    s->held[DP_ZONE_RIGHT] = (right != 0);

    if (!left_rel && !centre_rel && !right_rel) {
        return DP_DECISION_NONE;
    }
    /* Bystander touches must not arm anything. */
    if (s->prompt_id[0] == '\0') {
        return DP_DECISION_NONE;
    }

    if (centre_rel && s->armed) {
        s->armed = false;
        return DP_DECISION_NONE;
    }

    int zone = left_rel ? DP_ZONE_LEFT : (right_rel ? DP_ZONE_RIGHT : -1);
    if (zone < 0) return DP_DECISION_NONE;

    if (s->armed && s->armed_zone == zone) {
        /* Second tap of the same zone: commit. */
        if (s->last_id[0] != '\0' &&
            strcmp(s->last_id, s->prompt_id) == 0 &&
            now_ms - s->last_at_ms < DP_DECISION_LATCH_MS) {
            /* Already sent for this prompt; suppress. */
            return DP_DECISION_NONE;
        }
        dp_decision_t d = (zone == DP_ZONE_LEFT) ? DP_DECISION_DENY
                                                 : DP_DECISION_APPROVE_ONCE;
        snprintf(s->last_id, sizeof(s->last_id), "%s", s->prompt_id);
        s->last_at_ms = now_ms;
        if (d == DP_DECISION_APPROVE_ONCE) s->approvals++;
        else s->denies++;
        s->prompt_id[0] = '\0';
        s->armed = false;
        return d;
    }

    /* First tap: arm the zone. */
    s->armed = true;
    s->armed_zone = zone;
    s->armed_at_ms = now_ms;
    return DP_DECISION_NONE;
}

bool dp_decided(const dp_state_t *s)
{
    /* True when a decision was committed (approvals/denies moved). */
    return s != NULL && (s->approvals > 0 || s->denies > 0);
}
