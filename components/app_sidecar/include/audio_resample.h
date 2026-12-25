#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Pure-C linear-interpolation resampler for the sidecar TTS path.
 *
 * The sidecar HTTP agent always serves/accepts 16 kHz mono s16 PCM
 * (`audio/L16;rate=16000;channels=1`, protocol contract), but the BSP TX
 * codec runs at 24 kHz (`BSP_AUDIO_SAMPLE_RATE_HZ`). Playing 16 kHz PCM
 * unmodified through the 24 kHz TX clock makes speech 1.5x fast and a
 * minor third high. This module resamples 16 kHz -> 24 kHz (a fixed 3:2
 * ratio) with linear interpolation, as a pure function that a host test
 * can exercise without ESP-IDF.
 *
 * Contract:
 *   - input `in` has `in_count` samples (may be NULL only when 0).
 *   - output is written to `out` up to `out_cap` samples.
 *   - returns the number of samples written (== out_cap when the output
 *     does not fit; the caller may pass a larger buffer for the full
 *     `audio_resample_16k_to_24k_count(in_count)` samples).
 *   - the last input sample is replicated on the output tail (clamping)
 *     so the 3:2 ratio never leaves a gap; no reads past `in_count`.
 */

/* Number of 24 kHz samples a 16 kHz buffer of `in_count` samples maps to
 * (floor(in_count * 3 / 2)). */
size_t audio_resample_16k_to_24k_count(size_t in_count);

/* Resample `in_count` 16 kHz samples into `out` (capacity `out_cap`).
 * Returns samples written. */
size_t audio_resample_16k_to_24k(const int16_t *in, size_t in_count,
                                 int16_t *out, size_t out_cap);

#ifdef __cplusplus
}
#endif
