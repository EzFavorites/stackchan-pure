#include "app_face.h"

#include <math.h>
#include <stdint.h>
#include <string.h>


void face_style_target(const char *emotion, face_style_t *out)
{
    if (emotion == NULL) emotion = "neutral";
    face_style_t t = {0, 0, 0, SCALE_DEFAULT, 128, 128, 100, 0};
    if (strcmp(emotion, "happy") == 0)        t = (face_style_t){70, 80, 160, SCALE_DEFAULT, 128, 128, 100, 0};
    else if (strcmp(emotion, "sad") == 0)     t = (face_style_t){-55, -70, 0, SCALE_DEFAULT, 96, 170, 90, 0};
    else if (strcmp(emotion, "sleepy") == 0)  t = (face_style_t){0, 0, 0, SCALE_DEFAULT, 48, 200, 55, 0};
    else if (strcmp(emotion, "surprised") == 0) t = (face_style_t){0, 0, 0, 170, 0, 64, 100, 100};
    else if (strcmp(emotion, "angry") == 0)   t = (face_style_t){-25, -50, 80, 96, 96, 180, 80, 0};
    else if (strcmp(emotion, "doubt") == 0)   t = (face_style_t){-15, 20, 0, 110, 80, 110, 80, 0};
    else if (strcmp(emotion, "boring") == 0)  t = (face_style_t){0, -15, 0, SCALE_DEFAULT, 56, 150, 65, 0};
    else if (strcmp(emotion, "hi") == 0)      t = (face_style_t){50, 70, 100, 140, 160, 110, 100, 0};
    else if (strcmp(emotion, "loved") == 0)   t = (face_style_t){90, 50, 220, 110, 140, 110, 100, 0};
    else if (strcmp(emotion, "curious") == 0) t = (face_style_t){30, 25, 40, 150, 110, SCALE_DEFAULT, 100, 0};
    else if (strcmp(emotion, "confused") == 0) t = (face_style_t){-20, -20, 0, SCALE_DEFAULT, 160, SCALE_DEFAULT, 95, 0};
    else if (strcmp(emotion, "mad") == 0)     t = (face_style_t){-55, -85, 120, 100, 70, 200, 85, 0};
    *out = t;
}

static int clamp_int(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static int ease_int(int from, int to, int elapsed, int duration)
{
    if (duration == 0 || elapsed >= duration) return to;
    int64_t progress = (int64_t)(to - from) * (int64_t)elapsed / (int64_t)duration;
    return from + (int)progress;
}

void face_style_ease(face_style_t *out, const face_style_t *from, const face_style_t *to,
                     int elapsed_ms, int duration_ms)
{
    out->eye_curve = clamp_int(ease_int(from->eye_curve, to->eye_curve, elapsed_ms, duration_ms), -128, 127);
    out->mouth_curve = clamp_int(ease_int(from->mouth_curve, to->mouth_curve, elapsed_ms, duration_ms), -128, 127);
    out->cheek_blush = clamp_int(ease_int(from->cheek_blush, to->cheek_blush, elapsed_ms, duration_ms), 0, 255);
    out->eye_scale = clamp_int(ease_int(from->eye_scale, to->eye_scale, elapsed_ms, duration_ms), 0, 255);
    out->blink_rate_scale = clamp_int(ease_int(from->blink_rate_scale, to->blink_rate_scale, elapsed_ms, duration_ms), 0, 255);
    out->breath_depth_scale = clamp_int(ease_int(from->breath_depth_scale, to->breath_depth_scale, elapsed_ms, duration_ms), 0, 255);
    out->open_weight = clamp_int(ease_int(from->open_weight, to->open_weight, elapsed_ms, duration_ms), 0, 100);
    out->mouth_weight = clamp_int(ease_int(from->mouth_weight, to->mouth_weight, elapsed_ms, duration_ms), 0, 100);
}

/* ------------------------------------------------------------------ */
/* Animation math (StyleFromMood / Blink / Breath / xorshift32)         */
/* ------------------------------------------------------------------ */
static int scale_u8_mult(int value, float multiplier)
{
    if (!isfinite(multiplier) || multiplier <= 0.0f) return 0;
    float scaled = (float)value * multiplier;
    if (scaled <= 0.0f) return 0;
    if (scaled >= 255.0f) return 255;
    return (int)scaled;
}

void face_style_apply_mood(face_style_t *st, const char *mood)
{
    if (st == NULL) return;
    if (mood == NULL) mood = "neutral";
    float blink = 1.0f, breath = 1.0f;
    if (strcmp(mood, "calm") == 0) { blink = 0.7f; breath = 1.2f; }
    else if (strcmp(mood, "playful") == 0) { blink = 1.4f; breath = 0.9f; }
    else if (strcmp(mood, "focus") == 0) { blink = 0.6f; breath = 0.85f; }
    else if (strcmp(mood, "sleepy") == 0) { blink = 0.4f; breath = 1.4f; }
    st->blink_rate_scale = scale_u8_mult(st->blink_rate_scale, blink);
    st->breath_depth_scale = scale_u8_mult(st->breath_depth_scale, breath);
}

uint32_t face_xorshift32(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

int face_blink_effective_rate(int blink_rate_scale, bool engaged, bool attention_active)
{
    if (blink_rate_scale == 0) return 0;
    if (engaged) {
        int r = blink_rate_scale * 2;
        return r > 255 ? 255 : r;
    }
    if (!attention_active) return blink_rate_scale;
    int r = blink_rate_scale / 2;
    return r < 1 ? 1 : r;
}

int face_blink_open_ms(int blink_rate_scale, int base_open_ms)
{
    if (blink_rate_scale <= 0) return 0;
    return (int)((int64_t)base_open_ms * SCALE_DEFAULT / blink_rate_scale);
}

int face_breath_offset_px(int now_ms, int breath_depth_scale, bool attention_active)
{
    int64_t amplitude = (int64_t)2 * breath_depth_scale / SCALE_DEFAULT;
    int64_t cycle_ms = attention_active ? 6000LL * 5 / 3 : 6000LL;
    if (cycle_ms == 0 || amplitude == 0) return 0;
    int64_t now = now_ms < 0 ? 0 : now_ms;
    int64_t phase = now % cycle_ms;
    int64_t half = cycle_ms / 2;
    bool ascending = phase < half;
    int64_t within = ascending ? phase : phase - half;
    int64_t progress = amplitude * within / (half > 0 ? half : 1);
    return (int)(ascending ? progress - amplitude / 2 : amplitude / 2 - progress);
}

void face_style_apply_intent(face_style_t *st, face_intent_t intent)
{
    if (st == NULL) return;
    if (intent != FACE_INTENT_PETTED) return;
    int blush = st->cheek_blush + 30;
    st->cheek_blush = blush > 255 ? 255 : blush;
    int curve = st->eye_curve + 30;
    if (curve > 127) curve = 127;
    if (curve < -128) curve = -128;
    st->eye_curve = curve;
    if (st->open_weight > 60) st->open_weight = 60;
}

static int f32_to_i32(float v)
{
    if (!isfinite(v)) return 0;
    if (v >= 2147483647.0f) return 2147483647;
    if (v <= -2147483648.0f) return (-2147483647 - 1);
    return (int)v; /* Rust `as i32` truncates toward zero. */
}

static void gaze_target_to_offset(float pan_deg, float tilt_deg, int *dx, int *dy)
{
    int ox = f32_to_i32(pan_deg * 0.5f);
    int oy = f32_to_i32(tilt_deg * 0.5f);
    if (ox > 6) ox = 6;
    if (ox < -6) ox = -6;
    if (oy > 6) oy = 6;
    if (oy < -6) oy = -6;
    *dx = ox;
    *dy = oy;
}

void face_gaze_target_offset(bool has_centroid, float nx, float ny,
                             bool tracking, float pan_deg, float tilt_deg,
                             bool has_point, float px, float py, float pz,
                             int *dx, int *dy)
{
    *dx = 0;
    *dy = 0;
    if (has_centroid) {
        gaze_target_to_offset(nx * 31.0f, -ny * 24.5f, dx, dy);
        return;
    }
    if (tracking) {
        gaze_target_to_offset(pan_deg, tilt_deg, dx, dy);
        return;
    }
    if (has_point) {
        if (!isfinite(px) || !isfinite(py) || !isfinite(pz)) return;
        float planar_sq = px * px + pz * pz;
        float radial_sq = planar_sq + py * py;
        if (radial_sq < 1e-6f) return;
        const float rad2deg = 57.29577951308232f;
        float pan = atan2f(px, pz) * rad2deg;
        float tilt = atan2f(py, sqrtf(planar_sq)) * rad2deg;
        gaze_target_to_offset(pan, tilt, dx, dy);
    }
}

void face_microsaccade_init(face_microsaccade_t *st, uint32_t seed)
{
    if (st == NULL) return;
    memset(st, 0, sizeof(*st));
    st->rng_state = seed;
}

static int av_rand_offset_u32(uint32_t *rng, int max)
{
    if (max <= 0) return 0;
    uint32_t span = (uint32_t)(max * 2 + 1);
    uint32_t raw = face_xorshift32(rng) % span;
    return (int)raw - max;
}

static uint32_t micro_interval_ms(uint32_t *rng)
{
    /* Rust rand_interval(500, 1500): span = 1001. */
    return 500u + (face_xorshift32(rng) % 1001u);
}

void face_microsaccade_step(face_microsaccade_t *st, uint32_t now_ms,
                            bool tracking, int *dx, int *dy)
{
    int tx = 0, ty = 0;
    if (tracking) {
        if (!st->has_next) {
            st->next_ms = now_ms + micro_interval_ms(&st->rng_state);
            st->has_next = true;
        }
        if (st->has_until && (int32_t)(now_ms - st->until_ms) >= 0) {
            st->has_until = false;
            st->next_ms = now_ms + micro_interval_ms(&st->rng_state);
            st->has_next = true;
        }
        if (!st->has_until && st->has_next && (int32_t)(now_ms - st->next_ms) >= 0) {
            tx = av_rand_offset_u32(&st->rng_state, 2);
            ty = av_rand_offset_u32(&st->rng_state, 2);
            st->until_ms = now_ms + 66u;
            st->has_until = true;
        } else if (st->has_until) {
            tx = st->last_x;
            ty = st->last_y;
        }
    } else {
        st->has_next = false;
        st->has_until = false;
    }
    st->last_x = tx;
    st->last_y = ty;
    if (dx != NULL) *dx = tx;
    if (dy != NULL) *dy = ty;
}


/* ------------------------------------------------------------------ */
/* MouthFromAudio (dB mapping + attack/release + 1/64 quantisation)     */
/* ------------------------------------------------------------------ */
static float mfa_clamp_unit(float v)
{
    if (isnan(v) || v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

static float mfa_fmaf(float a, float b, float c)
{
    return fmaf(a, b, c);
}

/* Port of Rust ln_approx: 2^k * m, Taylor series of ln(1.5 + u), max err ~1e-3. */
static float mfa_ln_approx(float x)
{
    uint32_t bits;
    memcpy(&bits, &x, sizeof(bits));
    int exp = (int)((bits >> 23) & 0xFFu) - 127;
    uint32_t m_bits = (bits & 0x007FFFFFu) | 0x3F800000u;
    float m;
    memcpy(&m, &m_bits, sizeof(m));
    float u = m - 1.5f;
    float ln_m = mfa_fmaf(u,
        mfa_fmaf(u,
            mfa_fmaf(u, mfa_fmaf(u, -0.049382716f, 0.09876543f), -0.22222222f),
            1.0f / 1.5f),
        0.4054651f);
    return mfa_fmaf((float)exp, 0.6931471805599453f, ln_m);
}

static float mfa_linear_to_db(float x)
{
    /* 20 * log10(x) = 20 * ln(x) * LOG10_E */
    return 20.0f * mfa_ln_approx(x) * 0.4342944819f;
}

static float mfa_one_minus_exp_approx(float x)
{
    if (x <= 0.0f) return 0.0f;
    if (x >= 4.0f) return 1.0f;
    float x2 = x * x;
    float num = mfa_fmaf(x2, 0.5f, x);
    float den = 1.0f + num;
    return num / den;
}

static float mfa_quantize(float v)
{
    if (!isfinite(v) || v <= 0.0f) return 0.0f;
    if (v >= 1.0f) return 1.0f;
    float scaled = v * 64.0f;
    uint32_t floored = (uint32_t)scaled;
    float frac = scaled - (float)floored;
    uint32_t step = frac >= 0.5f ? floored + 1u : floored;
    if (step == 0u) return 0.0f;
    if (step >= 64u) return 1.0f;
    return (float)step / 64.0f;
}

void face_mouth_from_audio_init(face_mouth_from_audio_t *st)
{
    if (st == NULL) return;
    st->current = 0.0f;
    st->has_last = false;
    st->last_ms = 0;
}

static float mfa_target_from_rms(float rms)
{
    const float inaudible = 1e-5f;
    const float silence_db = -50.0f;
    const float full_db = -10.0f;
    if (!isfinite(rms) || rms <= inaudible) return 0.0f;
    float db = mfa_linear_to_db(rms);
    float span = full_db - silence_db;
    if (fabsf(span) < 1.1920929e-7f) return 0.0f;
    return mfa_clamp_unit((db - silence_db) / span);
}

float face_mouth_from_audio_step(face_mouth_from_audio_t *st, uint32_t now_ms,
                                 bool tx_active, float tx_envelope, float mic_rms)
{
    float target = tx_active ? mfa_clamp_unit(tx_envelope) : mfa_target_from_rms(mic_rms);
    if (!st->has_last) {
        st->current = target;
        st->has_last = true;
        st->last_ms = now_ms;
        return mfa_quantize(st->current);
    }
    uint32_t dt = now_ms - st->last_ms;
    if (dt < 1u) dt = 1u;
    if (dt > 200u) dt = 200u;
    st->last_ms = now_ms;
    float tau = target > st->current ? 20.0f : 100.0f;
    float alpha = mfa_one_minus_exp_approx((float)dt / tau);
    st->current = st->current + (target - st->current) * alpha;
    return mfa_quantize(st->current);
}
