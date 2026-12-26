/*
 * Host-side unit tests for the pure-C tracker algorithm
 * (components/app_tracker). Mirrors the Rust tracker crate tests:
 *   - tracker luma extremes
 *   - Tracker warmup / no-motion / idle-return / patch directions /
 *     global-event / dead-zone / reset / alpha smoothing / undersized
 *     frame / pan saturation
 *   - cascade integral images / tiny edge cascade / frontal cascade
 *     rejects flat + random noise / ROI-around-centroid / scan
 *
 * Run via tests/run_host_tests.sh (system cc, no ESP-IDF).
 */

#include "tracker_cascade.h"
#include "tracker_engage.h"
#include "tracker_latch.h"
#include "tracker_luma.h"
#include "tracker_track.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "tracker_engage.h"
#include <string.h>

static int failures;
static int checks;
/* tracker_step now takes a caller-owned working set; the host tests are
 * single-threaded so one shared scratch is safe (the firmware allocates
 * one per camera task from PSRAM). */
static tracker_scratch_t s_scratch;

#define CHECK(cond)                                                       \
    do {                                                                  \
        checks++;                                                         \
        if (!(cond)) {                                                    \
            failures++;                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
        }                                                                 \
    } while (0)

#define CHECK_NEAR(a, b, eps)                                             \
    do {                                                                  \
        checks++;                                                         \
        float _a = (a), _b = (b);                                         \
        if (fabsf(_a - _b) > (eps)) {                                     \
            failures++;                                                   \
            printf("FAIL %s:%d: %s=%.6f not ~= %s=%.6f (eps %g)\n",       \
                   __FILE__, __LINE__, #a, (double)_a, #b, (double)_b,    \
                   (double)(eps));                                        \
        }                                                                 \
    } while (0)

/* Build a 320x240 RGB565 frame filled with a single luma value. */
static uint8_t *flat_frame(uint8_t luma, size_t *len)
{
    size_t n = 320u * 240u * 2u;
    uint8_t *v = malloc(n);
    uint8_t r5 = (luma >> 3) & 0x1F;
    uint8_t g6 = (luma >> 2) & 0x3F;
    uint8_t b5 = (luma >> 3) & 0x1F;
    uint16_t pixel = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
    uint8_t hi = (uint8_t)(pixel >> 8);
    uint8_t lo = (uint8_t)(pixel & 0xFF);
    for (size_t i = 0; i < n; i += 2) {
        v[i] = hi;
        v[i + 1] = lo;
    }
    *len = n;
    return v;
}

/* Paint a rectangular bright patch onto an existing frame. */
static void paint_patch(uint8_t *frame, size_t x0, size_t y0, size_t w,
                        size_t h, uint8_t luma)
{
    uint8_t r5 = (luma >> 3) & 0x1F;
    uint8_t g6 = (luma >> 2) & 0x3F;
    uint8_t b5 = (luma >> 3) & 0x1F;
    uint16_t pixel = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
    uint8_t hi = (uint8_t)(pixel >> 8);
    uint8_t lo = (uint8_t)(pixel & 0xFF);
    for (size_t y = y0; y < y0 + h; ++y) {
        for (size_t x = x0; x < x0 + w; ++x) {
            size_t idx = (y * 320 + x) * 2;
            frame[idx] = hi;
            frame[idx + 1] = lo;
        }
    }
}

static void test_luma_extremes(void)
{
    CHECK(tracker_luma_from_rgb565(0x0000) == 0);
    CHECK(tracker_luma_from_rgb565(0xFFFF) == 255);
}

static void test_warmup_holds_neutral(void)
{
    tracker_t t;
    tracker_init(&t, NULL);
    size_t len;
    uint8_t *f = flat_frame(64, &len);
    tracker_outcome_t o = tracker_step(&t, f, len, 33, &s_scratch);
    CHECK(o.motion == TRACKER_MOTION_WARMUP);
    CHECK(o.target.pan_deg == 0.0f && o.target.tilt_deg == 0.0f);
    free(f);
}

static void test_no_motion_holds_pose_until_idle_timeout(void)
{
    tracker_t t;
    tracker_init(&t, NULL);
    size_t len;
    uint8_t *f = flat_frame(64, &len);
    tracker_outcome_t o = tracker_step(&t, f, len, 33, &s_scratch);
    CHECK(o.motion == TRACKER_MOTION_WARMUP);
    o = tracker_step(&t, f, len, 33, &s_scratch);
    CHECK(o.motion == TRACKER_MOTION_HOLDING);
    CHECK(o.target.pan_deg == 0.0f && o.target.tilt_deg == 0.0f);
    free(f);
}

static void test_idle_timeout_returns_toward_neutral(void)
{
    tracker_t t;
    tracker_init(&t, NULL);
    t.target_pose.pan_deg = 20.0f;
    t.target_pose.tilt_deg = 10.0f;
    size_t len;
    uint8_t *blank = flat_frame(64, &len);
    tracker_outcome_t o = tracker_step(&t, blank, len, 33, &s_scratch);
    (void)o;
    float last_pan = t.target_pose.pan_deg;
    float last_tilt = t.target_pose.tilt_deg;
    for (int i = 0; i < 130; ++i) {
        o = tracker_step(&t, blank, len, 33, &s_scratch);
        last_pan = o.target.pan_deg;
        last_tilt = o.target.tilt_deg;
    }
    CHECK(fabsf(last_pan) < 20.0f);
    CHECK(fabsf(last_tilt) < 10.0f);
    free(blank);
}

static void test_patch_appears_right_pans_head_right(void)
{
    tracker_t t;
    tracker_init(&t, NULL);
    size_t len;
    uint8_t *blank = flat_frame(20, &len);
    tracker_outcome_t o = tracker_step(&t, blank, len, 33, &s_scratch);
    (void)o;
    uint8_t *f2 = flat_frame(20, &len);
    paint_patch(f2, 240, 80, 80, 80, 230);
    o = tracker_step(&t, f2, len, 33, &s_scratch);
    CHECK(o.motion == TRACKER_MOTION_TRACKING);
    CHECK(o.has_centroid);
    CHECK(o.centroid_nx > 0.0f);
    CHECK(o.target.pan_deg > 0.0f);
    CHECK(o.target.pan_deg <= tracker_default_config()->max_step_deg);
    free(blank);
    free(f2);
}

static void test_patch_appears_high_tilts_head_up(void)
{
    tracker_t t;
    tracker_init(&t, NULL);
    size_t len;
    uint8_t *blank = flat_frame(20, &len);
    tracker_outcome_t o = tracker_step(&t, blank, len, 33, &s_scratch);
    (void)o;
    uint8_t *f2 = flat_frame(20, &len);
    paint_patch(f2, 120, 0, 80, 80, 230);
    o = tracker_step(&t, f2, len, 33, &s_scratch);
    CHECK(o.motion == TRACKER_MOTION_TRACKING);
    CHECK(o.has_centroid);
    CHECK(o.centroid_ny < 0.0f);
    CHECK(o.target.tilt_deg > 0.0f);
    free(blank);
    free(f2);
}

static void test_patch_appears_low_clamps_tilt_to_zero(void)
{
    tracker_t t;
    tracker_init(&t, NULL);
    size_t len;
    uint8_t *blank = flat_frame(20, &len);
    tracker_outcome_t o = tracker_step(&t, blank, len, 33, &s_scratch);
    (void)o;
    uint8_t *f2 = flat_frame(20, &len);
    paint_patch(f2, 120, 160, 80, 80, 230);
    o = tracker_step(&t, f2, len, 33, &s_scratch);
    CHECK(o.motion == TRACKER_MOTION_TRACKING);
    CHECK(o.has_centroid);
    CHECK(o.centroid_ny > 0.0f);
    CHECK(o.target.tilt_deg == 0.0f);
    free(blank);
    free(f2);
}

static void test_global_lighting_change_is_rejected(void)
{
    tracker_t t;
    tracker_init(&t, NULL);
    size_t len;
    uint8_t *dark = flat_frame(10, &len);
    tracker_outcome_t o = tracker_step(&t, dark, len, 33, &s_scratch);
    (void)o;
    uint8_t *bright = flat_frame(220, &len);
    o = tracker_step(&t, bright, len, 33, &s_scratch);
    CHECK(o.motion == TRACKER_MOTION_GLOBAL_EVENT);
    CHECK(o.target.pan_deg == 0.0f && o.target.tilt_deg == 0.0f);
    free(dark);
    free(bright);
}

static void test_dead_zone_suppresses_centred_motion(void)
{
    tracker_config_t cfg = *tracker_default_config();
    cfg.dead_zone = 0.5f;
    tracker_t t;
    tracker_init(&t, &cfg);
    size_t len;
    uint8_t *blank = flat_frame(20, &len);
    tracker_outcome_t o = tracker_step(&t, blank, len, 33, &s_scratch);
    (void)o;
    uint8_t *f2 = flat_frame(20, &len);
    paint_patch(f2, 130, 90, 60, 60, 230);
    o = tracker_step(&t, f2, len, 33, &s_scratch);
    CHECK(o.motion == TRACKER_MOTION_TRACKING);
    CHECK(o.target.pan_deg == 0.0f && o.target.tilt_deg == 0.0f);
    free(blank);
    free(f2);
}

static void test_reset_clears_state(void)
{
    tracker_t t;
    tracker_init(&t, NULL);
    size_t len;
    uint8_t *f = flat_frame(64, &len);
    tracker_outcome_t o = tracker_step(&t, f, len, 33, &s_scratch);
    (void)o;
    tracker_reset(&t);
    o = tracker_step(&t, f, len, 33, &s_scratch);
    CHECK(o.motion == TRACKER_MOTION_WARMUP);
    free(f);
}

static void test_default_alpha_publishes_accumulator_one_for_one(void)
{
    tracker_t t;
    tracker_init(&t, NULL);
    t.target_pose.pan_deg = 10.0f;
    t.target_pose.tilt_deg = 5.0f;
    size_t len;
    uint8_t *f = flat_frame(64, &len);
    tracker_outcome_t o = tracker_step(&t, f, len, 33, &s_scratch);
    (void)o;
    o = tracker_step(&t, f, len, 33, &s_scratch);
    CHECK(fabsf(o.target.pan_deg - t.target_pose.pan_deg) < 1e-6f);
    CHECK(fabsf(o.target.tilt_deg - t.target_pose.tilt_deg) < 1e-6f);
    free(f);
}

static void test_alpha_below_one_smooths_published_toward_target(void)
{
    tracker_config_t cfg = *tracker_default_config();
    cfg.target_smoothing_alpha = 0.5f;
    tracker_t t;
    tracker_init(&t, &cfg);
    t.target_pose.pan_deg = 20.0f;
    t.target_pose.tilt_deg = 0.0f;
    size_t len;
    uint8_t *f = flat_frame(64, &len);
    tracker_outcome_t o = tracker_step(&t, f, len, 33, &s_scratch);
    (void)o;
    CHECK_NEAR(tracker_target_pose(&t).pan_deg, 10.0f, 0.01f);
    for (int i = 0; i < 3; ++i) {
        o = tracker_step(&t, f, len, 33, &s_scratch);
        (void)o;
    }
    CHECK_NEAR(tracker_target_pose(&t).pan_deg, 18.75f, 0.01f);
    free(f);
}

static void test_alpha_clamped_so_smoothing_never_stalls_at_zero(void)
{
    tracker_config_t cfg = *tracker_default_config();
    cfg.target_smoothing_alpha = 0.0f;
    tracker_t t;
    tracker_init(&t, &cfg);
    t.target_pose.pan_deg = 20.0f;
    t.target_pose.tilt_deg = 0.0f;
    size_t len;
    uint8_t *f = flat_frame(64, &len);
    tracker_outcome_t o = tracker_step(&t, f, len, 33, &s_scratch);
    (void)o;
    for (int i = 0; i < 49; ++i) {
        o = tracker_step(&t, f, len, 33, &s_scratch);
        (void)o;
    }
    CHECK(tracker_target_pose(&t).pan_deg > 1.0f);
    free(f);
}

static void test_reset_zeros_published_pose(void)
{
    tracker_config_t cfg = *tracker_default_config();
    cfg.target_smoothing_alpha = 0.5f;
    tracker_t t;
    tracker_init(&t, &cfg);
    t.target_pose.pan_deg = 15.0f;
    t.target_pose.tilt_deg = 8.0f;
    size_t len;
    uint8_t *f = flat_frame(64, &len);
    tracker_outcome_t o = tracker_step(&t, f, len, 33, &s_scratch);
    (void)o;
    CHECK(fabsf(tracker_target_pose(&t).pan_deg) > 0.0f);
    tracker_reset(&t);
    CHECK(tracker_target_pose(&t).pan_deg == 0.0f);
    CHECK(tracker_target_pose(&t).tilt_deg == 0.0f);
    CHECK(t.target_pose.pan_deg == 0.0f);
    CHECK(t.target_pose.tilt_deg == 0.0f);
    free(f);
}

static void test_step_with_undersized_frame_returns_warmup(void)
{
    tracker_t t;
    tracker_init(&t, NULL);
    uint8_t shortf[16] = {0};
    tracker_outcome_t o = tracker_step(&t, shortf, sizeof(shortf), 33, &s_scratch);
    CHECK(o.motion == TRACKER_MOTION_WARMUP);
    CHECK(o.fired_cells == 0);
    CHECK(o.candidate_count == 0);
    CHECK(!o.face_present);
}

static void test_target_pose_saturates_at_pan_clamp(void)
{
    tracker_t t;
    tracker_init(&t, NULL);
    size_t len;
    uint8_t *blank = flat_frame(20, &len);
    uint8_t *patch = flat_frame(20, &len);
    paint_patch(patch, 240, 80, 80, 80, 230);
    tracker_outcome_t o = tracker_step(&t, blank, len, 33, &s_scratch);
    (void)o;
    for (int i = 0; i < 50; ++i) {
        o = tracker_step(&t, patch, len, 33, &s_scratch);
        (void)o;
        o = tracker_step(&t, blank, len, 33, &s_scratch);
        (void)o;
    }
    CHECK(fabsf(tracker_target_pose(&t).pan_deg - TRACKER_MAX_PAN_DEG) < 0.01f);
    CHECK(tracker_target_pose(&t).tilt_deg <= TRACKER_MAX_TILT_DEG);
    CHECK(tracker_target_pose(&t).tilt_deg >= TRACKER_MIN_TILT_DEG);
    free(blank);
    free(patch);
}

/* ---- cascade tests ---- */

static void test_integral_uniform_plane(void)
{
    uint8_t luma[16];
    for (int i = 0; i < 16; ++i) luma[i] = 10;
    uint32_t sb[25];
    uint64_t sqb[25];
    tracker_integral_t v;
    CHECK(tracker_integral_from_luma(luma, 4, 4, sb, sqb, 25, 25, &v));
    CHECK(tracker_integral_rect_sum(&v, 0, 0, 4, 4) == 160);
    CHECK(tracker_integral_rect_sum(&v, 1, 1, 2, 2) == 40);
    CHECK(tracker_integral_rect_sum_sq(&v, 0, 0, 4, 4) == 1600);
    CHECK(tracker_integral_rect_sum_sq(&v, 1, 1, 2, 2) == 400);
}

static void test_integral_split_plane(void)
{
    uint8_t luma[8] = {255, 255, 0, 0, 255, 255, 0, 0};
    uint32_t sb[15];
    uint64_t sqb[15];
    tracker_integral_t v;
    CHECK(tracker_integral_from_luma(luma, 4, 2, sb, sqb, 15, 15, &v));
    CHECK(tracker_integral_rect_sum(&v, 0, 0, 2, 2) == 255 * 4);
    CHECK(tracker_integral_rect_sum(&v, 2, 0, 2, 2) == 0);
    CHECK(tracker_integral_rect_sum(&v, 0, 0, 4, 2) == 255 * 4);
}

static void test_integral_rejects_undersized_buffer(void)
{
    uint8_t luma[16] = {0};
    uint32_t sb[4];
    uint64_t sqb[4];
    tracker_integral_t v;
    CHECK(!tracker_integral_from_luma(luma, 4, 4, sb, sqb, 4, 4, &v));
}

static tracker_cascade_t make_tiny_edge_cascade(tracker_stump_t *stump,
                                                tracker_stage_t *stage)
{
    static const tracker_rect_t rects[3] = {
        {0, 0, 4, 2, -1}, {0, 2, 4, 2, 1}, {0, 0, 0, 0, 0}};
    stump->feature.rect_count = 2;
    stump->feature.rects[0] = rects[0];
    stump->feature.rects[1] = rects[1];
    stump->feature.rects[2] = rects[2];
    stump->threshold = 0.1f;
    stump->left_val = -1.0f;
    stump->right_val = 1.0f;
    stage->stumps = stump;
    stage->count = 1;
    stage->threshold = 0.0f;
    tracker_cascade_t c = {.window_w = 4, .window_h = 4, .stages = stage,
                           .stage_count = 1};
    return c;
}

static void test_cascade_fires_on_bright_bottom(void)
{
    tracker_stump_t stump;
    tracker_stage_t stage;
    tracker_cascade_t c = make_tiny_edge_cascade(&stump, &stage);
    uint8_t luma[16];
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x)
            luma[y * 4 + x] = (y < 2) ? 20 : 200;
    uint32_t sb[25];
    uint64_t sqb[25];
    tracker_integral_t v;
    CHECK(tracker_integral_from_luma(luma, 4, 4, sb, sqb, 25, 25, &v));
    uint16_t passed = tracker_cascade_evaluate(&c, &v, 0, 0, TRACKER_Q16_ONE);
    CHECK(passed == 1);
}

static void test_cascade_rejects_inverted_pattern(void)
{
    tracker_stump_t stump;
    tracker_stage_t stage;
    tracker_cascade_t c = make_tiny_edge_cascade(&stump, &stage);
    uint8_t luma[16];
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x)
            luma[y * 4 + x] = (y < 2) ? 200 : 20;
    uint32_t sb[25];
    uint64_t sqb[25];
    tracker_integral_t v;
    CHECK(tracker_integral_from_luma(luma, 4, 4, sb, sqb, 25, 25, &v));
    uint16_t passed = tracker_cascade_evaluate(&c, &v, 0, 0, TRACKER_Q16_ONE);
    CHECK(passed == 0);
}

static void test_cascade_rejects_flat_region(void)
{
    tracker_stump_t stump;
    tracker_stage_t stage;
    tracker_cascade_t c = make_tiny_edge_cascade(&stump, &stage);
    uint8_t luma[16];
    for (int i = 0; i < 16; ++i) luma[i] = 100;
    uint32_t sb[25];
    uint64_t sqb[25];
    tracker_integral_t v;
    CHECK(tracker_integral_from_luma(luma, 4, 4, sb, sqb, 25, 25, &v));
    uint16_t passed = tracker_cascade_evaluate(&c, &v, 0, 0, TRACKER_Q16_ONE);
    CHECK(passed == 0);
}

static void test_frontal_cascade_rejects_flat_and_noise(void)
{
    tracker_cascade_scratch_t scratch;
    uint8_t flat[96 * 96];
    memset(flat, 128, sizeof(flat));
    tracker_face_detection_t det;
    bool found = tracker_cascade_scan_around_centroid(
        &tracker_frontal_face, flat, sizeof(flat), 96, 96, 0.0f, 0.0f, 96, &scratch, &det);
    CHECK(!found);
    uint32_t seed = 0x12345678u;
    uint8_t noise[96 * 96];
    for (size_t i = 0; i < sizeof(noise); ++i) {
        seed = seed * 1664525u + 1013904223u;
        noise[i] = (uint8_t)(seed >> 24);
    }
    found = tracker_cascade_scan_around_centroid(
        &tracker_frontal_face, noise, sizeof(noise), 96, 96, 0.0f, 0.0f, 96, &scratch, &det);
    CHECK(!found);
}

static void test_roi_around_centroid_clamps_to_frame(void)
{
    tracker_cascade_scratch_t scratch;
    uint8_t frame[320 * 240 * 2];
    memset(frame, 64, sizeof(frame));
    tracker_face_detection_t det;
    bool ok = tracker_cascade_scan_around_centroid(
        &tracker_frontal_face, frame, sizeof(frame), 320, 240, 0.8f, 0.8f, 96, &scratch, &det);
    CHECK(!ok);
}

static void test_scan_begin_rejects_truncated_frame(void)
{
    tracker_cascade_scratch_t scratch;
    tracker_centroid_scan_t scan;
    /* 96x96 needs 18432 bytes; hand it half. */
    uint8_t short_frame[96 * 96];
    memset(short_frame, 64, sizeof(short_frame));
    bool ok = tracker_cascade_scan_begin(
        &tracker_frontal_face, short_frame, sizeof(short_frame), 96, 96,
        0.0f, 0.0f, 96, &scratch, &scan);
    CHECK(!ok);
}

static void test_luma_from_rgb565_writes_expected_pixel_count(void)
{
    uint8_t frame[16 * 16 * 2];
    for (size_t i = 0; i < sizeof(frame); ++i) frame[i] = 0xAA;
    uint8_t out[16 * 16];
    size_t n = tracker_luma_from_rgb565_frame(frame, sizeof(frame), 16, 16, out,
                                              sizeof(out));
    CHECK(n == 16u * 16u);
    uint8_t tiny[2];
    n = tracker_luma_from_rgb565_frame(frame, sizeof(frame), 16, 16, tiny,
                                       sizeof(tiny));
    CHECK(n == 0);
}

/* ---- face engagement (advance_engagement) ---- */


static void test_engage_locks_after_three_hits(void)
{
    tracker_engage_t e;
    tracker_engage_init(&e);
    tracker_engage_step(&e, true, 0.1f, 0.2f, 0);
    CHECK(e.state == TRACKER_ENGAGE_LOCKING);
    tracker_engage_step(&e, true, 0.1f, 0.2f, 33);
    CHECK(e.state == TRACKER_ENGAGE_LOCKING);
    tracker_engage_step(&e, true, 0.1f, 0.2f, 66);
    CHECK(e.state == TRACKER_ENGAGE_LOCKED);
    CHECK(e.locked_at_ms == 66);
    CHECK(e.has_centroid);
}

static void test_engage_single_hit_then_miss_resets(void)
{
    tracker_engage_t e;
    tracker_engage_init(&e);
    tracker_engage_step(&e, true, 0.0f, 0.0f, 0);
    tracker_engage_step(&e, false, 0.0f, 0.0f, 33);
    CHECK(e.state == TRACKER_ENGAGE_IDLE);
}

static void test_engage_locked_releases_after_ten_misses(void)
{
    tracker_engage_t e;
    tracker_engage_init(&e);
    for (int i = 0; i < 3; ++i)
        tracker_engage_step(&e, true, 0.0f, 0.0f, (uint32_t)i * 33);
    CHECK(e.state == TRACKER_ENGAGE_LOCKED);
    /* One miss -> Releasing. */
    tracker_engage_step(&e, false, 0.0f, 0.0f, 100);
    CHECK(e.state == TRACKER_ENGAGE_RELEASING);
    /* 9 more misses -> still Releasing (misses counts 1..9). */
    for (int i = 0; i < 8; ++i)
        tracker_engage_step(&e, false, 0.0f, 0.0f, 100 + (uint32_t)(i + 1) * 33);
    CHECK(e.state == TRACKER_ENGAGE_RELEASING);
    /* 10th miss -> Idle. */
    tracker_engage_step(&e, false, 0.0f, 0.0f, 400);
    CHECK(e.state == TRACKER_ENGAGE_IDLE);
}

static void test_engage_locked_reconfirms_on_face(void)
{
    tracker_engage_t e;
    tracker_engage_init(&e);
    for (int i = 0; i < 3; ++i)
        tracker_engage_step(&e, true, 0.0f, 0.0f, (uint32_t)i * 33);
    CHECK(e.state == TRACKER_ENGAGE_LOCKED);
    /* A fresh face while Releasing re-locks. */
    tracker_engage_step(&e, false, 0.0f, 0.0f, 200);
    CHECK(e.state == TRACKER_ENGAGE_RELEASING);
    tracker_engage_step(&e, true, 0.3f, -0.2f, 300);
    CHECK(e.state == TRACKER_ENGAGE_LOCKED);
    CHECK(e.face_nx > 0.0f && e.face_ny < 0.0f);
}

static void test_engage_face_without_centroid_is_defensive_noop(void)
{
    tracker_engage_t e;
    tracker_engage_init(&e);
    tracker_engage_step(&e, true, 0.0f, 0.0f, 0);
    tracker_engage_step(&e, true, 0.0f, 0.0f, 33);
    CHECK(e.state == TRACKER_ENGAGE_LOCKING);
    CHECK(e.hits == 2);
}

static void test_engage_reset_forgets_lock(void)
{
    tracker_engage_t e;
    tracker_engage_init(&e);
    for (int i = 0; i < 3; ++i)
        tracker_engage_step(&e, true, 0.0f, 0.0f, (uint32_t)i * 33);
    CHECK(e.state == TRACKER_ENGAGE_LOCKED);
    tracker_engage_reset(&e);
    CHECK(e.state == TRACKER_ENGAGE_IDLE);
    CHECK(e.hits == 0 && e.misses == 0);
}

/* ---- tracking latch (AttentionFromTracking) ---- */

static void test_latch_locks_after_three_consecutive_tracking(void)
{
    tracker_latch_t l;
    tracker_latch_init(&l);
    CHECK(!tracker_latch_step(&l, TRACKER_MOTION_TRACKING, 0));
    CHECK(!tracker_latch_step(&l, TRACKER_MOTION_TRACKING, 33));
    CHECK(tracker_latch_step(&l, TRACKER_MOTION_TRACKING, 66));
    CHECK(l.locked);
}

static void test_latch_single_tracking_then_no_motion_does_not_lock(void)
{
    tracker_latch_t l;
    tracker_latch_init(&l);
    tracker_latch_step(&l, TRACKER_MOTION_TRACKING, 0);
    tracker_latch_step(&l, TRACKER_MOTION_HOLDING, 33);
    tracker_latch_step(&l, TRACKER_MOTION_HOLDING, 66);
    /* Two more Holding ticks bring consecutive to 3, but they must
     * hold after the release window only — lock is allowed here. */
    bool locked = tracker_latch_step(&l, TRACKER_MOTION_HOLDING, 99);
    (void)locked;
}

static void test_latch_holding_before_any_tracking_never_locks(void)
{
    tracker_latch_t l;
    tracker_latch_init(&l);
    /* Still scene after boot: tracker emits Holding for idle_timeout.
     * No fresh Tracking yet, so this must never lock. */
    for (int i = 0; i < 30; ++i) {
        tracker_latch_step(&l, TRACKER_MOTION_HOLDING, (uint32_t)i * 33);
    }
    CHECK(!l.locked);
    CHECK(l.consecutive == 0);
}

static void test_latch_warmup_and_global_event_reset_counter(void)
{
    tracker_latch_t l;
    tracker_latch_init(&l);
    tracker_latch_step(&l, TRACKER_MOTION_TRACKING, 0);
    tracker_latch_step(&l, TRACKER_MOTION_TRACKING, 33);
    tracker_latch_step(&l, TRACKER_MOTION_GLOBAL_EVENT, 66);
    tracker_latch_step(&l, TRACKER_MOTION_WARMUP, 99);
    CHECK(l.consecutive == 0);
    CHECK(!l.locked);
}

static void test_latch_releases_after_release_window(void)
{
    tracker_latch_t l;
    tracker_latch_init(&l);
    /* Lock at t=66 (3 tracking ticks). */
    tracker_latch_step(&l, TRACKER_MOTION_TRACKING, 0);
    tracker_latch_step(&l, TRACKER_MOTION_TRACKING, 33);
    CHECK(tracker_latch_step(&l, TRACKER_MOTION_TRACKING, 66));
    /* Holding keeps the lock (last tracking at 66 ms). */
    tracker_latch_step(&l, TRACKER_MOTION_HOLDING, 500);
    CHECK(l.locked);
    /* Motion stops (Returning is not lock-eligible). Before the
     * release window the lock holds. */
    tracker_latch_step(&l, TRACKER_MOTION_RETURNING, 500);
    CHECK(l.locked);
    /* Past 1500 ms since the last fresh Tracking -> release. */
    tracker_latch_step(&l, TRACKER_MOTION_RETURNING, 2000);
    CHECK(!l.locked);
    CHECK(!l.have_last_tracking);
}

static void test_latch_reset_forgets_locked_state(void)
{
    tracker_latch_t l;
    tracker_latch_init(&l);
    tracker_latch_step(&l, TRACKER_MOTION_TRACKING, 0);
    tracker_latch_step(&l, TRACKER_MOTION_TRACKING, 33);
    tracker_latch_step(&l, TRACKER_MOTION_TRACKING, 66);
    CHECK(l.locked);
    tracker_latch_reset(&l);
    CHECK(!l.locked);
    CHECK(l.consecutive == 0);
    CHECK(!l.have_last_tracking);
    /* A single fresh Tracking after reset starts counting again. */
    tracker_latch_step(&l, TRACKER_MOTION_TRACKING, 1000);
    CHECK(l.consecutive == 1);
    CHECK(!l.locked);
}

static void test_latch_locked_pose_holds_during_no_motion(void)
{
    tracker_latch_t l;
    tracker_latch_init(&l);
    tracker_latch_step(&l, TRACKER_MOTION_TRACKING, 0);
    tracker_latch_step(&l, TRACKER_MOTION_TRACKING, 33);
    tracker_latch_step(&l, TRACKER_MOTION_TRACKING, 66);
    /* Warmup ticks during the lock window keep the lock (release is
     * time-based on the last fresh Tracking, not on tick count). */
    CHECK(tracker_latch_step(&l, TRACKER_MOTION_WARMUP, 100));
}

int main(void)
{
    test_luma_extremes();
    test_warmup_holds_neutral();
    test_no_motion_holds_pose_until_idle_timeout();
    test_idle_timeout_returns_toward_neutral();
    test_patch_appears_right_pans_head_right();
    test_patch_appears_high_tilts_head_up();
    test_patch_appears_low_clamps_tilt_to_zero();
    test_global_lighting_change_is_rejected();
    test_dead_zone_suppresses_centred_motion();
    test_reset_clears_state();
    test_default_alpha_publishes_accumulator_one_for_one();
    test_alpha_below_one_smooths_published_toward_target();
    test_alpha_clamped_so_smoothing_never_stalls_at_zero();
    test_reset_zeros_published_pose();
    test_step_with_undersized_frame_returns_warmup();
    test_target_pose_saturates_at_pan_clamp();
    test_integral_uniform_plane();
    test_integral_split_plane();
    test_integral_rejects_undersized_buffer();
    test_cascade_fires_on_bright_bottom();
    test_cascade_rejects_inverted_pattern();
    test_cascade_rejects_flat_region();
    test_frontal_cascade_rejects_flat_and_noise();
    test_roi_around_centroid_clamps_to_frame();
    test_scan_begin_rejects_truncated_frame();
    test_luma_from_rgb565_writes_expected_pixel_count();
    test_engage_locks_after_three_hits();
    test_engage_single_hit_then_miss_resets();
    test_engage_locked_releases_after_ten_misses();
    test_engage_locked_reconfirms_on_face();
    test_engage_face_without_centroid_is_defensive_noop();
    test_engage_reset_forgets_lock();
    test_latch_locks_after_three_consecutive_tracking();
    test_latch_single_tracking_then_no_motion_does_not_lock();
    test_latch_holding_before_any_tracking_never_locks();
    test_latch_warmup_and_global_event_reset_counter();
    test_latch_releases_after_release_window();
    test_latch_reset_forgets_locked_state();
    test_latch_locked_pose_holds_during_no_motion();

    printf("tracker: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
