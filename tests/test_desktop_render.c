/* Host tests for the desktop render mapping
 * (port of crates/stackchan-firmware/src/desktop_render.rs). */
#include <stdio.h>
#include <string.h>

#include "desktop_render.h"
#include "stackchan_desktop_protocol.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    ++g_checks; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        ++g_failures; \
    } \
} while (0)

static void make_snap(stackchan_desktop_inbound_t *in, uint32_t total,
                      uint32_t running, uint32_t waiting, const char *msg)
{
    memset(in, 0, sizeof(*in));
    in->kind = STACKCHAN_DESKTOP_INBOUND_SNAPSHOT;
    in->total = total;
    in->running = running;
    in->waiting = waiting;
    if (msg) snprintf(in->msg, sizeof(in->msg), "%s", msg);
}

static void test_waiting_is_curious(void)
{
    desktop_render_t r;
    memset(&r, 0, sizeof(r));
    stackchan_desktop_inbound_t in;
    make_snap(&in, 1, 0, 1, "approve? tap-twice back");
    char emo[16];
    uint32_t hold = 0;
    bool rel = false;
    dr_action_t a = desktop_render_apply(&r, &in, emo, sizeof(emo), &hold, &rel);
    CHECK(a == DR_ACTION_SET_EMOTION);
    CHECK(strcmp(emo, "curious") == 0);
    CHECK(hold == DESKTOP_RENDER_HOLD_MS);
    CHECK(!rel);
    desktop_render_note_emotion(&r, emo);
    /* Idle snapshot releases autonomy. */
    make_snap(&in, 0, 0, 0, "");
    rel = false;
    a = desktop_render_apply(&r, &in, emo, sizeof(emo), &hold, &rel);
    CHECK(a == DR_ACTION_NONE);
    CHECK(rel);
}

static void test_running_is_happy(void)
{
    desktop_render_t r;
    memset(&r, 0, sizeof(r));
    stackchan_desktop_inbound_t in;
    make_snap(&in, 1, 1, 0, "");
    char emo[16];
    uint32_t hold = 0;
    bool rel = false;
    dr_action_t a = desktop_render_apply(&r, &in, emo, sizeof(emo), &hold, &rel);
    CHECK(a == DR_ACTION_SET_EMOTION);
    CHECK(strcmp(emo, "happy") == 0);
    CHECK(!rel);
}

static void test_total_only_is_neutral(void)
{
    desktop_render_t r;
    memset(&r, 0, sizeof(r));
    stackchan_desktop_inbound_t in;
    make_snap(&in, 3, 0, 0, "");
    char emo[16];
    uint32_t hold = 0;
    bool rel = false;
    dr_action_t a = desktop_render_apply(&r, &in, emo, sizeof(emo), &hold, &rel);
    CHECK(a == DR_ACTION_SET_EMOTION);
    CHECK(strcmp(emo, "neutral") == 0);
    CHECK(!rel);
}

static void test_empty_snapshot_no_override(void)
{
    desktop_render_t r;
    memset(&r, 0, sizeof(r));
    stackchan_desktop_inbound_t in;
    make_snap(&in, 0, 0, 0, "");
    char emo[16];
    uint32_t hold = 0;
    bool rel = false;
    dr_action_t a = desktop_render_apply(&r, &in, emo, sizeof(emo), &hold, &rel);
    CHECK(a == DR_ACTION_NONE);
    CHECK(!rel); /* never set, so nothing to release */
}

int main(void)
{
    test_waiting_is_curious();
    test_running_is_happy();
    test_total_only_is_neutral();
    test_empty_snapshot_no_override();

    printf("desktop_render: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
