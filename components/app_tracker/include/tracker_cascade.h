#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "tracker_luma.h"

#include <limits.h>
#ifdef __cplusplus
extern "C" {
#endif

/*
 * Pure-Rust Viola–Jones face cascade scoring, ported to C.
 *
 * Pure-C port of `crates/tracker/src/cascade.rs` (host-testable, no
 * ESP-IDF). The scorer works against a caller-supplied luma plane (one
 * byte per pixel, row-major) and a cascade of stump-based weak
 * classifiers arranged into stages. Cascade weights are produced
 * offline by `xtask-cascade-convert` from OpenCV's reference
 * `haarcascade_frontalface_default.xml`; the C data lives in
 * `tracker_cascade_data.c` (auto-generated from the Rust source, which
 * is the single source of truth).
 *
 * Pipeline:
 *   1. Caller derives a luma plane for the ROI to scan.
 *   2. tracker_cascade_integral() computes sum and sum-of-squares
 *      integral images for the ROI.
 *   3. tracker_cascade_evaluate() runs the stages for one window,
 *      rejecting on the first stage whose accumulated score falls
 *      below the stage threshold.
 *   4. tracker_cascade_scan() sweeps a multi-scale grid across the ROI
 *      and returns the best-scoring detection (or none).
 */

#define TRACKER_Q16_ONE 65536u

/* Maximum supported ROI dimension for the on-chip face scanner.
 * 96 px is roughly four cascade base windows tall — generous enough
 * that a face occupying ~1/3 of the QVGA frame fits. */
#define TRACKER_CASCADE_MAX_ROI 96u

/* Default scan scale bounds (Q16.16). */
#define TRACKER_SCAN_MIN_SCALE_Q16 TRACKER_Q16_ONE
#define TRACKER_SCAN_MAX_SCALE_Q16 (TRACKER_Q16_ONE * 2)
#define TRACKER_SCAN_SCALE_STEP_Q16 ((TRACKER_Q16_ONE * 7) / 5)
#define TRACKER_SCAN_PIXEL_STEP 2u

#define TRACKER_CASCADE_MAX_RECTS 3u

typedef struct {
    uint8_t x;
    uint8_t y;
    uint8_t w;
    uint8_t h;
    int8_t weight;
} tracker_rect_t;

typedef struct {
    tracker_rect_t rects[TRACKER_CASCADE_MAX_RECTS];
    uint8_t rect_count;
} tracker_feature_t;

typedef struct {
    tracker_feature_t feature;
    float threshold;
    float left_val;
    float right_val;
} tracker_stump_t;

typedef struct {
    const tracker_stump_t *stumps;
    uint16_t count;
    float threshold;
} tracker_stage_t;

typedef struct {
    uint8_t window_w;
    uint8_t window_h;
    const tracker_stage_t *stages;
    uint16_t stage_count;
} tracker_cascade_t;

/* The frontal-face cascade compiled from OpenCV's reference XML.
 * Auto-generated in tracker_cascade_data.c. */
extern const tracker_cascade_t tracker_frontal_face;

/* Sum + sum-of-squares integral images over an 8-bit luma plane.
 * Each image is (w + 1) x (h + 1) cells with a zero-padded first row
 * and column. Cell (x, y) holds the sum of every pixel strictly above
 * and to the left of pixel (x, y). */
typedef struct {
    uint32_t *sum;
    uint64_t *sum_sq;
    uint16_t width;
    uint16_t height;
    size_t stride;
} tracker_integral_t;

/* Compute the integral images into caller-supplied buffers. Both must
 * hold at least (width + 1) x (height + 1) entries. Returns false if
 * either buffer is too small or luma is truncated. */
bool tracker_integral_from_luma(const uint8_t *luma, uint16_t width,
                                uint16_t height, uint32_t *sum_buf,
                                uint64_t *sum_sq_buf, size_t sum_len,
                                size_t sum_sq_len,
                                tracker_integral_t *out);

uint32_t tracker_integral_rect_sum(const tracker_integral_t *ii,
                                   uint16_t rx, uint16_t ry,
                                   uint16_t rw, uint16_t rh);
uint64_t tracker_integral_rect_sum_sq(const tracker_integral_t *ii,
                                      uint16_t rx, uint16_t ry,
                                      uint16_t rw, uint16_t rh);

/* Convert an interleaved big-endian RGB565 frame into a luma plane.
 * Returns the number of pixels written, or 0 if buffers are too small. */
size_t tracker_luma_from_rgb565_frame(const uint8_t *frame, size_t frame_len,
                                      uint16_t width, uint16_t height,
                                      uint8_t *out, size_t out_len);

/* One detected window, ROI-local coordinates. */
typedef struct {
    uint16_t x;
    uint16_t y;
    uint16_t w;
    uint16_t h;
    uint32_t scale_q16;
    uint16_t stages_passed;
} tracker_detection_t;

/* Evaluate the cascade at one window position + scale. Returns the
 * stage count passed (== stage_count when every stage accepted) or 0
 * if any stage rejected. */
uint16_t tracker_cascade_evaluate(const tracker_cascade_t *cascade,
                                  const tracker_integral_t *ii,
                                  uint16_t wx, uint16_t wy,
                                  uint32_t scale_q16);

/* Sweep windows across the integral image; returns the best detection
 * (largest stage-pass count; ties broken by largest window). Returns
 * false if no window passed. */
bool tracker_cascade_scan(const tracker_cascade_t *cascade,
                          const tracker_integral_t *ii,
                          uint32_t min_scale_q16, uint32_t max_scale_q16,
                          uint32_t step_q16, uint16_t pixel_step,
                          tracker_detection_t *out);

/* 120 KiB heap-friendly scratch buffers (luma + two integral images at
 * the max ROI). Callers allocate one and reuse it for every frame. */
typedef struct {
    uint8_t luma[TRACKER_CASCADE_MAX_ROI * TRACKER_CASCADE_MAX_ROI];
    uint32_t sum[(TRACKER_CASCADE_MAX_ROI + 1) * (TRACKER_CASCADE_MAX_ROI + 1)];
    uint64_t sum_sq[(TRACKER_CASCADE_MAX_ROI + 1) *
                    (TRACKER_CASCADE_MAX_ROI + 1)];
} tracker_cascade_scratch_t;

/* Outcome of a face scan around a centroid. */
typedef struct {
    bool found;
    float centroid_nx;             /* normalised frame coords [-1, 1] */
    float centroid_ny;
    uint16_t frame_rect_x;
    uint16_t frame_rect_y;
    uint16_t frame_rect_w;
    uint16_t frame_rect_h;
    uint16_t stages_passed;
} tracker_face_detection_t;

/* Scan a region around a normalised centroid for faces. Runs the whole
 * scan synchronously; cooperative callers that cannot block for the
 * ~80–120 ms sweep should drive the resumable scan instead. */
bool tracker_cascade_scan_around_centroid(
    const tracker_cascade_t *cascade, const uint8_t *frame, size_t frame_len,
    uint16_t frame_w, uint16_t frame_h, float centroid_nx, float centroid_ny,
    uint16_t roi_dim, tracker_cascade_scratch_t *scratch,
    tracker_face_detection_t *out);

/* Resumable form: evaluate a bounded number of candidate windows per
 * call so the firmware camera task can yield to WakeNet between DMA
 * waits. Call tracker_cascade_scan_begin() once per ROI, then
 * tracker_cascade_scan_slice() until it reports done. */
typedef struct {
    const tracker_cascade_t *cascade;
    tracker_cascade_scratch_t *scratch;
    tracker_integral_t ii;               /* ROI integral images */
    uint16_t roi_x;
    uint16_t roi_y;
    uint16_t roi_w;
    uint16_t roi_h;
    uint16_t frame_w;
    uint16_t frame_h;
    uint32_t scale_q16;
    uint32_t step_q16;
    uint32_t max_scale_q16;
    uint16_t pixel_step;
    uint16_t win_w;
    uint16_t win_h;
    uint16_t max_x;
    uint16_t max_y;
    uint16_t wx;
    uint16_t wy;
    bool finished;
    bool have_best;
    tracker_detection_t best;
} tracker_centroid_scan_t;

typedef enum {
    TRACKER_SCAN_PENDING = 0,
    TRACKER_SCAN_DONE,
} tracker_scan_step_t;

typedef struct {
    tracker_scan_step_t status;
    uint32_t evaluated;
    bool found;
    tracker_face_detection_t detection;
} tracker_scan_result_t;

/* Begin a resumable scan. Returns false (with `scratch` left intact)
 * if the ROI is degenerate or the frame is truncated (frame_len <
 * frame_w*frame_h*2, i.e. fewer bytes than an RGB565 frame). */
bool tracker_cascade_scan_begin(const tracker_cascade_t *cascade,
                                const uint8_t *frame, size_t frame_len,
                                uint16_t frame_w,
                                uint16_t frame_h, float centroid_nx,
                                float centroid_ny, uint16_t roi_dim,
                                tracker_cascade_scratch_t *scratch,
                                tracker_centroid_scan_t *scan);

/* Evaluate at most `max_windows` candidate windows, then return. */
tracker_scan_result_t tracker_cascade_scan_slice(
    tracker_centroid_scan_t *scan, uint32_t max_windows);

#ifdef __cplusplus
}
#endif
