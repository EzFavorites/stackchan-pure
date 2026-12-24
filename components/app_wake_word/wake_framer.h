#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdalign.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Pure-C audio framing for the WakeNet wake word, extracted from
 * app_wake_word.c so it can be unit-tested on a host without ESP-IDF.
 *
 * Two parts, both device-free:
 *
 *   wake_framer_t — accumulate mono 16-bit samples into fixed 512-sample
 *   (32 ms @ 16 kHz) chunks. The buffer is 16-byte aligned because the
 *   vendor dl_fft FFT tables behind `esp_wn_iface_t.detect()` read SIMD.
 *   Host tests assert the alignment so a future refactor cannot silently
 *   break the contract.
 *
 *   wake_ring_t — bounded mono sample ring (producer = audio RX task,
 *   consumer = wake task). The push/oldest arithmetic is lock-free in
 *   itself; callers serialize the shared counters (FreeRTOS critical
 *   section on target, single-threaded on a host).
 */

/* WakeNet wn9 contract: 512 samples = 32 ms at 16 kHz. */
#define WAKE_CHUNK_SAMPLES 512

typedef struct {
    alignas(16) int16_t samples[WAKE_CHUNK_SAMPLES];
    uint32_t filled;
} wake_framer_t;

void wake_framer_reset(wake_framer_t *f);

/* Feed `n` samples, invoking `on_chunk` (with the chunk's samples and
 * `ctx`) once per completed 512-sample chunk. Returns the number of
 * chunks fired. Leftover samples stay buffered for the next call. */
uint32_t wake_framer_push(wake_framer_t *f, const int16_t *samples, size_t n,
                         void (*on_chunk)(int16_t *chunk, void *ctx), void *ctx);

typedef struct {
    int16_t *buf;    /* capacity `capacity` samples (NULL until bound) */
    size_t capacity;
    size_t tail;     /* write index, samples written so far (not wrapped) */
    size_t len;      /* samples currently buffered */
} wake_ring_t;

void wake_ring_init(wake_ring_t *r, int16_t *buf, size_t capacity);

/* Samples that would be dropped by a push of `n`. */
size_t wake_ring_overflow(const wake_ring_t *r, size_t n);

/* Push up to `n` samples (oldest dropped when full). Returns samples
 * written. Shared counters must be serialised by the caller. */
size_t wake_ring_push(wake_ring_t *r, const int16_t *samples, size_t n);

/* Copy the oldest buffered samples, in order, into `out` (up to
 * `out_cap` samples) and clear the ring. Returns samples copied. */
size_t wake_ring_drain(wake_ring_t *r, int16_t *out, size_t out_cap);

#ifdef __cplusplus
}
#endif
