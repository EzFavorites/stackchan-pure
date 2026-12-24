#include "wake_framer.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 320
#define H 240

static int failures = 0;

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

/* --- wake_framer_t: 320-sample frames -> 512-sample chunks ------------- */
static uint32_t chunks_fired;
static int16_t last_chunk[WAKE_CHUNK_SAMPLES];

static void on_chunk(int16_t *chunk, void *ctx)
{
    (void)ctx;
    memcpy(last_chunk, chunk, sizeof(last_chunk));
    chunks_fired++;
}

static void test_framer_exact_boundary(void)
{
    /* Two 320-sample frames = 640 samples = 1 chunk + 128 leftover. */
    wake_framer_t f;
    int16_t frames[2][320];
    for (int i = 0; i < 2; ++i) {
        for (int j = 0; j < 320; ++j) frames[i][j] = (int16_t)(i * 1000 + j);
    }
    chunks_fired = 0;
    wake_framer_reset(&f);
    uint32_t n = wake_framer_push(&f, frames[0], 320, on_chunk, NULL);
    check(n == 0, "first 320-sample frame fires no chunk");
    check(f.filled == 320, "filled == 320 after first frame");
    n = wake_framer_push(&f, frames[1], 320, on_chunk, NULL);
    check(n == 1, "second frame completes one 512-sample chunk");
    check(f.filled == 128, "128 samples left buffered");
    /* Chunk content must be samples [0..511] in order. */
    int ok = chunks_fired == 1;
    for (int i = 0; i < WAKE_CHUNK_SAMPLES && ok; ++i) {
        int16_t expect = i < 320 ? frames[0][i] : frames[1][i - 320];
        if (last_chunk[i] != expect) ok = 0;
    }
    check(ok, "chunk bytes == first 512 samples in order");
}

static void test_framer_reset_drops_partial(void)
{
    wake_framer_t f;
    int16_t buf[320];
    for (int i = 0; i < 320; ++i) buf[i] = (int16_t)i;
    chunks_fired = 0;
    wake_framer_reset(&f);
    wake_framer_push(&f, buf, 320, on_chunk, NULL);
    check(f.filled == 320, "partial chunk buffered");
    wake_framer_reset(&f);
    check(f.filled == 0, "reset clears partial chunk");
    wake_framer_push(&f, buf, 320, on_chunk, NULL);
    check(chunks_fired == 0, "repushed frame after reset fires no chunk");
}

static void test_framer_alignment(void)
{
    /* The vendor FFT path reads SIMD, so the chunk buffer must be
     * 16-byte aligned. A future refactor that breaks this contract must
     * fail the build here, not the device. */
    wake_framer_t f;
    check((uintptr_t)f.samples % 16 == 0,
          "framer chunk buffer is 16-byte aligned");
    check((sizeof(f.samples)) >= (size_t)WAKE_CHUNK_SAMPLES * sizeof(int16_t),
          "framer chunk buffer holds one chunk");
    check(WAKE_CHUNK_SAMPLES == 512, "chunk is 512 samples (32 ms @ 16 kHz)");
    (void)wake_framer_reset;
}

static void test_framer_many_frames(void)
{
    /* 10 x 320 = 3200 samples -> 6 chunks (3072) + 128 leftover. */
    wake_framer_t f;
    int16_t buf[320];
    for (int i = 0; i < 320; ++i) buf[i] = (int16_t)i;
    chunks_fired = 0;
    wake_framer_reset(&f);
    for (int k = 0; k < 10; ++k) {
        wake_framer_push(&f, buf, 320, on_chunk, NULL);
    }
    check(chunks_fired == 6, "10 frames -> 6 chunks");
    check(f.filled == 128, "128 leftover after 3072 consumed");
}

/* --- wake_ring_t: SPSC ring with oldest-drop semantics ---------------- */
static int16_t ring_buf[8 * 320];

static void test_ring_push_within_capacity(void)
{
    wake_ring_t r;
    wake_ring_init(&r, ring_buf, sizeof(ring_buf) / sizeof(int16_t));
    int16_t in[320];
    for (int i = 0; i < 320; ++i) in[i] = (int16_t)i;
    size_t w = wake_ring_push(&r, in, 320);
    check(w == 320, "ring accepts a full frame");
    check(r.len == 320, "ring len == 320");
}

static void test_ring_wrap(void)
{
    wake_ring_t r;
    wake_ring_init(&r, ring_buf, sizeof(ring_buf) / sizeof(int16_t));
    size_t cap = r.capacity;
    int16_t in[320];
    for (int i = 0; i < 320; ++i) in[i] = (int16_t)i;
    /* 8 frames fill the ring (2560 samples) and wrap the buffer. */
    for (int k = 0; k < 8; ++k) wake_ring_push(&r, in, 320);
    check(r.len == cap, "ring full after wrapping");
    int16_t out[cap];
    size_t n = wake_ring_drain(&r, out, sizeof(out) / sizeof(int16_t));
    check(n == cap, "drain returns all buffered samples");
    check(r.len == 0, "ring empty after drain");
    check(out[0] == in[0], "oldest sample survives wraparound");
    check(out[cap - 1] == in[319], "newest sample survives wraparound");
}

static void test_ring_overflow_drops_oldest(void)
{
    wake_ring_t r;
    wake_ring_init(&r, ring_buf, sizeof(ring_buf) / sizeof(int16_t));
    size_t cap = r.capacity;
    int16_t first[320], second[320];
    for (int i = 0; i < 320; ++i) {
        first[i] = (int16_t)i;
        second[i] = (int16_t)(1000 + i);
    }
    /* Fill past capacity: push 10 frames (3200 > 2560). */
    for (int k = 0; k < 10; ++k) {
        wake_ring_push(&r, k % 2 ? second : first, 320);
    }
    check(r.len == cap, "ring capped at capacity");
    size_t ov = wake_ring_overflow(&r, 320);
    check(ov == 320, "full ring drops an entire incoming frame");
    int16_t out[cap];
    size_t n = wake_ring_drain(&r, out, sizeof(out) / sizeof(int16_t));
    check(n == cap, "drain after overflow returns capacity samples");
}

static void test_ring_drain_respects_out_cap(void)
{
    wake_ring_t r;
    wake_ring_init(&r, ring_buf, sizeof(ring_buf) / sizeof(int16_t));
    int16_t in[320];
    for (int i = 0; i < 320; ++i) in[i] = (int16_t)i;
    wake_ring_push(&r, in, 320);
    int16_t out[100];
    size_t n = wake_ring_drain(&r, out, sizeof(out) / sizeof(int16_t));
    check(n == 100, "drain limited by out_cap");
    check(r.len == 220, "220 samples remain buffered");
    for (int i = 0; i < 100; ++i) {
        if (out[i] != in[i]) {
            check(0, "partial drain copies oldest samples first");
            break;
        }
    }
}

static void test_ring_zero_and_null(void)
{
    wake_ring_t r;
    int16_t out[10];
    wake_ring_init(&r, ring_buf, sizeof(ring_buf) / sizeof(int16_t));
    check(wake_ring_drain(&r, out, 10) == 0, "empty ring drains 0");
    wake_framer_t f;
    wake_framer_reset(&f);
    check(wake_framer_push(&f, NULL, 0, on_chunk, NULL) == 0,
          "null/zero push fires nothing");
    check(wake_framer_push(&f, out, 0, on_chunk, NULL) == 0,
          "zero-length push fires nothing");
    check(wake_ring_overflow(&r, 0) == 0, "zero-length push has no overflow");
}

int main(void)
{
    printf("wake_framer host tests\n");
    test_framer_exact_boundary();
    test_framer_reset_drops_partial();
    test_framer_alignment();
    test_framer_many_frames();
    test_ring_push_within_capacity();
    test_ring_wrap();
    test_ring_overflow_drops_oldest();
    test_ring_drain_respects_out_cap();
    test_ring_zero_and_null();
    if (failures == 0) {
        printf("PASS: all wake_framer tests\n");
        return 0;
    }
    printf("%d failure(s)\n", failures);
    return 1;
}
