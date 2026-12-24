/* Host tests for the desktop permission decision state machine
 * (port of crates/stackchan-firmware/src/desktop_permission.rs tests). */
#include <stdio.h>
#include <string.h>

#include "desktop_permission.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    ++g_checks; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        ++g_failures; \
    } \
} while (0)

/* --- prompt transitions --------------------------------------------- */

static void test_prompt_arrive_withdraw(void)
{
    dp_state_t s;
    dp_reset(&s);
    dp_prompt_event_t ev = dp_on_prompt(&s, "req_1", 1000);
    CHECK(ev == DP_PROMPT_ARRIVED);
    CHECK(strcmp(s.prompt_id, "req_1") == 0);
    /* Same id -> no transition. */
    ev = dp_on_prompt(&s, "req_1", 1100);
    CHECK(ev == DP_PROMPT_NONE);
    /* Withdraw -> WITHDRAWN. */
    ev = dp_on_prompt(&s, "", 1200);
    CHECK(ev == DP_PROMPT_WITHDRAWN);
    CHECK(s.prompt_id[0] == '\0');
}

static void test_prompt_replace(void)
{
    dp_state_t s;
    dp_reset(&s);
    dp_on_prompt(&s, "req_1", 0);
    dp_prompt_event_t ev = dp_on_prompt(&s, "req_2", 100);
    CHECK(ev == DP_PROMPT_REPLACED);
    CHECK(strcmp(s.prompt_id, "req_2") == 0);
}

/* --- tap-twice gesture ---------------------------------------------- */

static void test_approve_once_tap_twice_right(void)
{
    dp_state_t s;
    dp_reset(&s);
    dp_on_prompt(&s, "p1", 0);
    /* Tap 1 press: held (no release yet). */
    dp_decision_t d = dp_on_touch(&s, 0, 0, 1, 100);
    CHECK(d == DP_DECISION_NONE);
    CHECK(!s.armed); /* arm happens on release */
    /* Release: arm the zone. */
    d = dp_on_touch(&s, 0, 0, 0, 200);
    CHECK(d == DP_DECISION_NONE);
    CHECK(s.armed);
    CHECK(s.armed_zone == DP_ZONE_RIGHT);
    /* Tap 2 press then release within window: commit on release. */
    d = dp_on_touch(&s, 0, 0, 1, 300);
    CHECK(d == DP_DECISION_NONE);
    CHECK(s.armed);
    d = dp_on_touch(&s, 0, 0, 0, 400);
    CHECK(d == DP_DECISION_APPROVE_ONCE);
    CHECK(s.approvals == 1);
    CHECK(s.prompt_id[0] == '\0'); /* cleared after commit */
}

static void test_deny_tap_twice_left(void)
{
    dp_state_t s;
    dp_reset(&s);
    dp_on_prompt(&s, "p1", 0);
    dp_on_touch(&s, 1, 0, 0, 100);  /* press 1 */
    dp_on_touch(&s, 0, 0, 0, 200);  /* release -> arm left */
    CHECK(s.armed && s.armed_zone == DP_ZONE_LEFT);
    dp_on_touch(&s, 1, 0, 0, 300);  /* press 2 */
    dp_decision_t d = dp_on_touch(&s, 0, 0, 0, 400);  /* release -> commit */
    CHECK(d == DP_DECISION_DENY);
    CHECK(s.denies == 1);
}

static void test_centre_cancels_armed(void)
{
    dp_state_t s;
    dp_reset(&s);
    dp_on_prompt(&s, "p1", 0);
    dp_on_touch(&s, 0, 0, 1, 100); /* press right */
    dp_on_touch(&s, 0, 0, 0, 200); /* release -> arm right */
    CHECK(s.armed);
    dp_on_touch(&s, 0, 1, 0, 300); /* centre press */
    dp_decision_t d = dp_on_touch(&s, 0, 0, 0, 400); /* centre release */
    CHECK(d == DP_DECISION_NONE);
    CHECK(!s.armed);
}

static void test_bystander_touch_no_prompt(void)
{
    dp_state_t s;
    dp_reset(&s);
    /* No prompt: touches must not arm. */
    dp_on_touch(&s, 0, 0, 1, 100);
    dp_on_touch(&s, 0, 0, 0, 200); /* release, but no prompt */
    CHECK(!s.armed);
}

static void test_half_tap_times_out(void)
{
    dp_state_t s;
    dp_reset(&s);
    dp_on_prompt(&s, "p1", 0);
    dp_on_touch(&s, 0, 0, 1, 100);  /* press */
    dp_on_touch(&s, 0, 0, 0, 200);  /* release -> arm right */
    CHECK(s.armed);
    /* The armed half-tap stays valid across a few ticks. */
    dp_on_touch(&s, 0, 0, 1, 250);  /* press again, still armed */
    CHECK(s.armed);
    /* A release past the window clears the stale arm and re-arms on the
     * same edge (Rust: expire_stale runs first, then edge detection).
     * The guarantee is that it does NOT commit using the stale arm. */
    dp_decision_t d = dp_on_touch(&s, 0, 0, 0, 200 + DP_TAP_TWICE_WINDOW_MS + 1);
    CHECK(d == DP_DECISION_NONE);
    CHECK(s.approvals == 0);
    CHECK(s.armed); /* re-armed by this release edge */
    /* A second tap now commits (armed within window). */
    dp_on_touch(&s, 0, 0, 1, 200 + DP_TAP_TWICE_WINDOW_MS + 100);
    d = dp_on_touch(&s, 0, 0, 0, 200 + DP_TAP_TWICE_WINDOW_MS + 200);
    CHECK(d == DP_DECISION_APPROVE_ONCE);
    CHECK(s.approvals == 1);
}

static void test_duplicate_suppression(void)
{
    dp_state_t s;
    dp_reset(&s);
    dp_on_prompt(&s, "p1", 0);
    dp_on_touch(&s, 0, 0, 1, 100);
    dp_on_touch(&s, 0, 0, 0, 200);
    dp_on_touch(&s, 0, 0, 1, 300);
    dp_decision_t d = dp_on_touch(&s, 0, 0, 0, 400);
    CHECK(d == DP_DECISION_APPROVE_ONCE);
    /* A new prompt arrives with the SAME id before the latch expires. */
    dp_on_prompt(&s, "p1", 500);
    /* Even a fresh tap-twice must not re-send. */
    dp_on_touch(&s, 0, 0, 1, 600);
    dp_on_touch(&s, 0, 0, 0, 700);
    dp_on_touch(&s, 0, 0, 1, 800);
    d = dp_on_touch(&s, 0, 0, 0, 900);
    CHECK(d == DP_DECISION_NONE);
    CHECK(s.approvals == 1);
}

int main(void)
{
    test_prompt_arrive_withdraw();
    test_prompt_replace();
    test_approve_once_tap_twice_right();
    test_deny_tap_twice_left();
    test_centre_cancels_armed();
    test_bystander_touch_no_prompt();
    test_half_tap_times_out();
    test_duplicate_suppression();

    printf("desktop_permission: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
