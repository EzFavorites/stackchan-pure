#include "audio_resample.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

static void check(int cond, const char *what)
{
    if (!cond) {
        ++failures;
        printf("  FAIL: %s\n", what);
    }
}

/* Does the resampler retain the very last input sample? (3:2 upsample maps
 * the final 24 kHz sample onto input index n-1 only for even n; an odd n
 * lands on n-2, so the tail is clamped to in[n-1].) */
static int last_sample_retained(size_t in_count)
{
    size_t o = audio_resample_16k_to_24k_count(in_count) - 1u;
    return (o * 2u) / 3u + 1u == in_count;
}

/* in_count maps to floor(in_count * 3 / 2) output samples. */
static void test_output_length(void)
{
    check(audio_resample_16k_to_24k_count(0) == 0, "zero input -> zero out");
    check(audio_resample_16k_to_24k_count(1) == 1, "one input sample -> one out");
    check(audio_resample_16k_to_24k_count(2) == 3, "2 in -> 3 out");
    check(audio_resample_16k_to_24k_count(320) == 480, "320 in -> 480 out");
    check(audio_resample_16k_to_24k_count(1000) == 1500, "1000 in -> 1500 out");
    check(audio_resample_16k_to_24k_count(1001) == 1501, "1001 in -> 1501 out");
    check(audio_resample_16k_to_24k_count(1000000u) == 1500000u,
          "1M in -> 1.5M out (upper bound bookkeeping)");
}

/* A 16 kHz ramp becomes a 24 kHz ramp of the same duration: the value at
 * output index o equals the input value at input time o/1.5. */
static void test_ramp(void)
{
    enum { N = 320 };
    static int16_t in[N];
    static int16_t out[1024];
    for (int i = 0; i < N; ++i) in[i] = (int16_t)i;
    size_t n = audio_resample_16k_to_24k(in, N, out, sizeof(out) / sizeof(out[0]));
    check(n == 480, "ramp: wrote 480 samples");
    /* Spot-check the phase steps: out[o] = o*2/3 + residual round, error <= 1. */
    for (size_t o = 0; o < n; o += 16u) {
        double want = (double)o * 2.0 / 3.0;
        double got = (double)out[o];
        if (fabs(got - want) > 1.0) {
            printf("  FAIL: ramp sample %zu = %d, expected ~%.2f\n", o, (int)out[o], want);
            ++failures;
            break;
        }
    }
    /* First and last samples are preserved exactly (no interpolation at i=0,
     * clamped copy of the tail). */
    check(out[0] == in[0], "ramp: first sample unchanged");
    check(out[n - 1] == in[N - 1], "ramp: last sample preserved");
}

/* DC passthrough and exact 3:2 upsample of a full-scale tone: amplitude is
 * never boosted past the input peak (linear interpolation of real samples). */
static void test_sine_amplitude(void)
{
    enum { N = 9600 };
    static int16_t in[N];
    static int16_t out[N * 2];
    int16_t peak_in = 0;
    for (int i = 0; i < N; ++i) {
        in[i] = (int16_t)(20000.0 * sin(2.0 * M_PI * 4000.0 * (double)i / 16000.0));
        if (in[i] > peak_in) peak_in = in[i];
    }
    size_t n = audio_resample_16k_to_24k(in, N, out, sizeof(out) / sizeof(out[0]));
    check(n == (size_t)N * 3 / 2, "sine: output length is 1.5x");
    int16_t peak_out = 0;
    for (size_t o = 0; o < n; ++o) {
        if (out[o] > peak_out) peak_out = out[o];
    }
    /* Linear interpolation cannot exceed the input peak by more than the
     * rounding residual (here none at all for a real signal). */
    check((int)peak_out <= (int)peak_in + 1, "sine: peak not amplified");
    check(peak_out > 10000, "sine: peak present");
}

/* An odd-length buffer (no exact 3:2 pairing at the tail) must still land
 * on the input's final value and stay inside the input value range. */
static void test_odd_boundary(void)
{
    enum { N = 321 };
    static int16_t in[N];
    static int16_t out[1024];
    for (int i = 0; i < N; ++i) in[i] = (int16_t)(100 + i);
    size_t n = audio_resample_16k_to_24k(in, N, out, sizeof(out) / sizeof(out[0]));
    check(n == audio_resample_16k_to_24k_count(N), "odd: length matches count()");
    check(last_sample_retained(N), "odd: 321 samples retain the last sample index");
    check(out[n - 1] == in[N - 1], "odd: last output is last input sample");
    for (size_t o = 0; o < n; ++o) {
        if (out[o] < in[0] || out[o] > in[N - 1]) {
            printf("  FAIL: odd sample %zu = %d out of [100, %d]\n", o, (int)out[o],
                   (int)in[N - 1]);
            ++failures;
            break;
        }
    }
}

/* A too-small output buffer is truncated, not overrun. */
static void test_cap_truncation(void)
{
    enum { N = 320 };
    static int16_t in[N];
    static int16_t small[64];
    for (int i = 0; i < N; ++i) in[i] = (int16_t)i;
    size_t n = audio_resample_16k_to_24k(in, N, small, sizeof(small) / sizeof(small[0]));
    check(n == 64, "cap: truncated to capacity");
    /* And the same input into a big-enough buffer returns the full length. */
    static int16_t big[N * 2];
    n = audio_resample_16k_to_24k(in, N, big, sizeof(big) / sizeof(big[0]));
    check(n == 480, "cap: full length with a roomy buffer");
}

/* Null / zero arguments are no-ops. */
static void test_empty(void)
{
    int16_t scratch[4] = {1, 2, 3, 4};
    check(audio_resample_16k_to_24k(NULL, 4, scratch, 4) == 0, "null input -> 0");
    check(audio_resample_16k_to_24k(scratch, 4, NULL, 4) == 0, "null out -> 0");
    check(audio_resample_16k_to_24k(scratch, 0, scratch, 4) == 0, "empty input -> 0");
    check(audio_resample_16k_to_24k(scratch, 4, scratch, 0) == 0, "zero cap -> 0");
}

int main(void)
{
    test_output_length();
    test_ramp();
    test_sine_amplitude();
    test_odd_boundary();
    test_cap_truncation();
    test_empty();
    if (failures == 0) {
        printf("audio_resample: all checks passed\n");
        return 0;
    }
    printf("audio_resample: %d failure(s)\n", failures);
    return 1;
}
