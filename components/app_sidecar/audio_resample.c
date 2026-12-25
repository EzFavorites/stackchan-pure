#include "audio_resample.h"

/*
 * 16 kHz -> 24 kHz linear-interpolation resampler (3:2 upsampling).
 *
 * Output sample o corresponds to input time o * (16/24) = o * 2/3. Using
 * exact integer arithmetic (numerator = o*2, denominator 3) avoids float
 * on the ESP32-S3 and gives identical results on host and target:
 *
 *   i0 = (o * 2) / 3              floor(input index)
 *   frac = ((o * 2) % 3) / 3      phase within [i0, i0+1]
 *   out[o] = in[i0] + (in[i0+1] - in[i0]) * frac
 *
 * The last output index (o = out_count - 1) maps to input position
 * (out_count*2/3 - 2/3) <= in_count - 2/3, so i0 never exceeds in_count-1;
 * the clamp guards the exact-boundary case anyway.
 */

size_t audio_resample_16k_to_24k_count(size_t in_count)
{
    return (in_count * 3u) / 2u;
}

size_t audio_resample_16k_to_24k(const int16_t *in, size_t in_count,
                                 int16_t *out, size_t out_cap)
{
    if (out == NULL || out_cap == 0) return 0;
    if (in == NULL || in_count == 0) return 0;

    size_t out_count = audio_resample_16k_to_24k_count(in_count);
    if (out_count > out_cap) out_count = out_cap;

    for (size_t o = 0; o < out_count; ++o) {
        size_t num = o * 2u;              /* input position * 3 */
        size_t i0 = num / 3u;
        unsigned frac = (unsigned)(num % 3u);
        int16_t a = in[i0];
        int16_t b;
        if (i0 + 1u < in_count) {
            b = in[i0 + 1u];
        } else {
            b = a;                        /* clamp last sample */
        }
        int32_t v = (int32_t)a + ((int32_t)b - (int32_t)a) * (int32_t)frac / 3;
        out[o] = (int16_t)v;
    }
    return out_count;
}
