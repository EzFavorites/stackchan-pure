#include "wake_framer.h"

#include <string.h>

void wake_framer_reset(wake_framer_t *f)
{
    if (f == NULL) return;
    f->filled = 0;
}

uint32_t wake_framer_push(wake_framer_t *f, const int16_t *samples, size_t n,
                          void (*on_chunk)(int16_t *chunk, void *ctx), void *ctx)
{
    if (f == NULL || samples == NULL || n == 0) return 0;
    uint32_t chunks = 0;
    const int16_t *p = samples;
    while (n > 0) {
        size_t room = WAKE_CHUNK_SAMPLES - f->filled;
        size_t take = room < n ? room : n;
        memcpy(&f->samples[f->filled], p, take * sizeof(int16_t));
        f->filled += (uint32_t)take;
        p += take;
        n -= take;
        if (f->filled == WAKE_CHUNK_SAMPLES) {
            if (on_chunk != NULL) on_chunk(f->samples, ctx);
            chunks++;
            f->filled = 0;
        }
    }
    return chunks;
}

void wake_ring_init(wake_ring_t *r, int16_t *buf, size_t capacity)
{
    if (r == NULL) return;
    r->buf = buf;
    r->capacity = capacity;
    r->tail = 0;
    r->len = 0;
}

size_t wake_ring_overflow(const wake_ring_t *r, size_t n)
{
    if (r == NULL || r->capacity == 0) return n;
    size_t room = r->capacity - r->len;
    return n > room ? n - room : 0;
}

size_t wake_ring_push(wake_ring_t *r, const int16_t *samples, size_t n)
{
    if (r == NULL || r->buf == NULL || samples == NULL || n == 0) return 0;
    size_t cap = r->capacity;
    if (cap == 0) return 0;

    size_t room = cap - r->len;
    size_t take = n < room ? n : room;
    if (take == 0) return 0;

    size_t off = r->tail % cap;
    size_t first = cap - off;
    if (first > take) first = take;
    memcpy(&r->buf[off], samples, first * sizeof(int16_t));
    if (take > first) {
        memcpy(&r->buf[0], samples + first, (take - first) * sizeof(int16_t));
    }
    r->tail += take;
    r->len += take;
    return take;
}

size_t wake_ring_drain(wake_ring_t *r, int16_t *out, size_t out_cap)
{
    if (r == NULL || r->buf == NULL || out == NULL || out_cap == 0) return 0;
    size_t len = r->len;
    if (len == 0) return 0;
    if (out_cap < len) len = out_cap;

    size_t cap = r->capacity;
    size_t head = r->tail - r->len;   /* oldest sample index */
    size_t off = head % cap;
    size_t first = cap - off;
    if (first > len) first = len;
    memcpy(out, &r->buf[off], first * sizeof(int16_t));
    if (len > first) {
        memcpy(out + first, &r->buf[0], (len - first) * sizeof(int16_t));
    }
    r->len -= len;
    /* If we didn't drain everything (out_cap < buffered), keep the
     * remaining newest samples; `tail` stays, `head` advances. */
    return len;
}
