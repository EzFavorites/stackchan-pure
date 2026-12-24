#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Pure decision state machine for desktop permission prompts.
 *
 * Port of `crates/stackchan-firmware/src/desktop_permission.rs`. The
 * machine is time-driven and allocation-free so it runs unmodified on
 * the host in `tests/test_desktop_permission.c`; the device wiring
 * (snapshot subscriber, body-touch poll) feeds it and ships its
 * decisions.
 *
 * Gesture: two taps of the SAME body-touch zone within
 * DP_TAP_TWICE_WINDOW_MS commit a decision — left = deny, right =
 * approve once. A centre tap clears an armed half-tap. Only release
 * edges (held -> not-held) count, so picking the device up does not
 * commit a held contact.
 */

#ifdef __cplusplus
extern "C" {
#endif

/* How long an armed half-tap stays valid before it resets. */
#define DP_TAP_TWICE_WINDOW_MS 3000u
/* How long to suppress duplicate decisions for the same prompt id. */
#define DP_DECISION_LATCH_MS 5000u

/* Body-touch zones (indices into dp_state_t.held[]). */
#define DP_ZONE_LEFT 0
#define DP_ZONE_CENTRE 1
#define DP_ZONE_RIGHT 2
#define DP_ZONE_COUNT 3

typedef enum {
    DP_DECISION_NONE = 0,
    DP_DECISION_APPROVE_ONCE,
    DP_DECISION_DENY,
} dp_decision_t;

/* Operator-visible prompt transitions (for chirps / toasts). */
typedef enum {
    DP_PROMPT_NONE = 0,
    DP_PROMPT_ARRIVED,    /* rising edge from idle */
    DP_PROMPT_REPLACED,   /* a different prompt id took over */
    DP_PROMPT_WITHDRAWN,  /* desktop withdrew it upstream */
} dp_prompt_event_t;

typedef struct {
    /* Active prompt id; empty when none. */
    char prompt_id[64];
    uint32_t prompt_at_ms;

    /* Armed half-tap awaiting confirmation. */
    bool armed;
    int armed_zone; /* DP_ZONE_*; meaningless when !armed */
    uint32_t armed_at_ms;

    /* Last id we committed a decision for (duplicate suppression). */
    char last_id[64];
    uint32_t last_at_ms;

    /* Per-zone "currently held" flag (release-edge detector). */
    bool held[DP_ZONE_COUNT];

    /* Decisions counted so far (surface them in status). */
    uint32_t approvals;
    uint32_t denies;
} dp_state_t;

/* Clear all state. */
void dp_reset(dp_state_t *s);

/* Feed one snapshot's prompt field. `id` is NULL or empty when the
 * snapshot carries no prompt. Returns the transition, if any. */
dp_prompt_event_t dp_on_prompt(dp_state_t *s,
                              const char *id, uint32_t now_ms);

/* Feed one body-touch poll (0..3 per zone). Returns the decision
 * committed on this tick, if any. Caller reports it via
 * stackchan_desktop_build_permission(). */
dp_decision_t dp_on_touch(dp_state_t *s, uint8_t left, uint8_t centre,
                         uint8_t right, uint32_t now_ms);

/* Was a decision committed in `dp_on_touch` for `s->prompt_id`? */
bool dp_decided(const dp_state_t *s);

#ifdef __cplusplus
}
#endif
