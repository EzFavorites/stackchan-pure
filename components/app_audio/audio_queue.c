#include "audio_queue.h"

#include <string.h>

/* --- pure queue policy (see audio_queue.h for the Rust mapping) -------- */

void audio_queue_init(audio_queue_t *q)
{
    if (q == NULL) return;
    memset(q, 0, sizeof(*q));
}

size_t audio_queue_len(const audio_queue_t *q)
{
    return q != NULL ? q->len : 0;
}

bool audio_queue_is_full(const audio_queue_t *q)
{
    return q != NULL && q->len >= AUDIO_QUEUE_CAPACITY;
}

bool audio_queue_push(audio_queue_t *q, const audio_queue_item_t *item,
                      audio_queue_item_t *evicted)
{
    if (q == NULL || item == NULL) return false;

    if (q->len < AUDIO_QUEUE_CAPACITY) {
        q->items[q->len++] = *item;
        return true;
    }

    /* Queue full. Only a Critical incoming item attempts to evict; every
     * other rank is dropped so in-flight / queued audio is preserved. */
    if (item->priority != APP_AUDIO_PRIORITY_CRITICAL) {
        return false;
    }

    /* Evict the oldest non-Critical slot (FIFO scan from the head). */
    size_t evict_idx = q->len;
    for (size_t i = 0; i < q->len; ++i) {
        if (q->items[i].priority != APP_AUDIO_PRIORITY_CRITICAL) {
            evict_idx = i;
            break;
        }
    }
    if (evict_idx >= q->len) {
        /* Every queued slot is Critical too — nothing of lower urgency to
         * evict without losing equivalent urgency. Drop the incoming. */
        return false;
    }
    if (evicted != NULL) {
        *evicted = q->items[evict_idx];
    }
    /* Remove the evicted slot, keeping survivor order. */
    for (size_t i = evict_idx; i + 1 < q->len; ++i) {
        q->items[i] = q->items[i + 1];
    }
    q->len--;
    /* Insert the Critical at the head so it plays next. */
    for (size_t i = q->len; i > 0; --i) {
        q->items[i] = q->items[i - 1];
    }
    q->items[0] = *item;
    q->len++;
    return true;
}

bool audio_queue_pop(audio_queue_t *q, audio_queue_item_t *out)
{
    if (q == NULL || out == NULL || q->len == 0) return false;
    /* Highest rank first; ties break oldest-first (stable FIFO). */
    size_t best = 0;
    for (size_t i = 1; i < q->len; ++i) {
        if ((int)q->items[i].priority > (int)q->items[best].priority) {
            best = i;
        }
    }
    *out = q->items[best];
    for (size_t i = best; i + 1 < q->len; ++i) {
        q->items[i] = q->items[i + 1];
    }
    q->len--;
    return true;
}

size_t audio_queue_drain(audio_queue_t *q, audio_queue_item_t *out, size_t out_cap)
{
    if (q == NULL || q->len == 0) return 0;
    size_t n = q->len;
    if (out != NULL) {
        if (n > out_cap) n = out_cap;
        for (size_t i = 0; i < n; ++i) {
            out[i] = q->items[i];
        }
    }
    q->len = 0;
    return n;
}

bool audio_queue_should_preempt(app_audio_priority_t incoming,
                                app_audio_priority_t current)
{
    return (int)incoming > (int)current;
}
