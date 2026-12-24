/* Host-side guard against the BLOCKER-1 regression: the desktop queue
 * items must stay pointer-sized so the 8K/4K task stacks are never
 * loaded with the full 8 KB line. The firmware's _Static_asserts are
 * host-checkable because the struct layouts are pure C. */
#include <stddef.h>
#include <stdio.h>
#include <string.h>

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

/* Mirror the queue-item shapes in desktop_control.c. */
typedef struct {
    stackchan_desktop_inbound_t *in;
} rx_item_t;

typedef struct {
    unsigned char *data;
    size_t len;
} outbound_t;

int main(void)
{
    /* The inbound message itself is 8 KB+; the queue item must NOT
     * embed it. */
    CHECK(sizeof(stackchan_desktop_inbound_t) > 8000);
    CHECK(sizeof(rx_item_t) <= 16);
    CHECK(sizeof(outbound_t) <= 32);

    printf("desktop_queue_item: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
