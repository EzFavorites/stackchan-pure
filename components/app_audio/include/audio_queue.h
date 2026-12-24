#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Pure-C speech priority queue (no ESP-IDF deps, host-testable).
 *
 * Mirrors `stackchan_core::voice::Priority` and the Rust
 * `crates/stackchan-firmware/src/audio.rs` `AUDIO_TX_QUEUE` policy:
 *
 *   - ranks: Background(0) < Normal(1) < Important(2) < Critical(3), the
 *     discriminant order of the Rust `#[repr(u8)]` enum.
 *   - capacity 4 (Rust `AUDIO_TX_QUEUE`).
 *   - enqueue (Rust `try_dispatch_utterance`):
 *       * room: append at tail;
 *       * full + incoming not Critical: drop the incoming item;
 *       * full + incoming Critical: evict the oldest non-Critical slot;
 *         insert the Critical at the head, survivors keep their order; if
 *         every queued slot is Critical, drop the incoming item.
 *   - dequeue: highest rank first, oldest-first within the same rank.
 *     (Rust's sampler pops the FIFO head; rank-first keeps the FIFO order
 *     for equal priorities and honours the Priority contract "higher
 *     variants preempt lower in-flight speech".)
 *   - preemption: an incoming rank strictly greater than the in-flight rank
 *     preempts; Background (0) means idle (Rust `AUDIO_TX_CURRENT_PRIORITY`).
 */

typedef enum {
    APP_AUDIO_PRIORITY_BACKGROUND = 0,
    APP_AUDIO_PRIORITY_NORMAL = 1,
    APP_AUDIO_PRIORITY_IMPORTANT = 2,
    APP_AUDIO_PRIORITY_CRITICAL = 3,
} app_audio_priority_t;

#define AUDIO_QUEUE_CAPACITY 4

typedef struct {
    app_audio_priority_t priority;
    char phrase[32];
    char locale[16];
    int16_t *pcm;          /* owned PCM (heap) or NULL for baked phrases/chirps */
    size_t pcm_count;
} audio_queue_item_t;

typedef struct {
    audio_queue_item_t items[AUDIO_QUEUE_CAPACITY];
    size_t len;
} audio_queue_t;

void audio_queue_init(audio_queue_t *q);
size_t audio_queue_len(const audio_queue_t *q);
bool audio_queue_is_full(const audio_queue_t *q);

/* Enqueue per the policy above. Returns false when the incoming item is
 * dropped. When an eviction happened `evicted` receives the dropped slot
 * (caller owns/frees its pcm). */
bool audio_queue_push(audio_queue_t *q, const audio_queue_item_t *item,
                      audio_queue_item_t *evicted);

/* Pop the next item to play: highest rank, oldest-first on ties. */
bool audio_queue_pop(audio_queue_t *q, audio_queue_item_t *out);

/* Drop every queued item into `out` (caller must pass out_cap >= len) and
 * return the count copied. Returns 0 when the queue is empty. */
size_t audio_queue_drain(audio_queue_t *q, audio_queue_item_t *out, size_t out_cap);

/* Strictly-higher rank preempts the in-flight slot; `current` is Background
 * (0) while idle. */
bool audio_queue_should_preempt(app_audio_priority_t incoming,
                                app_audio_priority_t current);

#ifdef __cplusplus
}
#endif
