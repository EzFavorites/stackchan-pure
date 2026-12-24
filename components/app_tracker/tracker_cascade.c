/*
 * Pure-C port of crates/tracker/src/cascade.rs.
 * See tracker_cascade.h for the algorithm contract.
 */
#include "tracker_cascade.h"

#include <math.h>
#include <string.h>

/* Multiply a base-window dimension by a Q16.16 scale, rounding to the
 * nearest pixel. */
static uint16_t scale_dim(uint8_t base, uint32_t scale_q16)
{
    uint64_t scaled = (uint64_t)base * (uint64_t)scale_q16;
    uint64_t rounded = (scaled + (TRACKER_Q16_ONE / 2)) >> 16;
    if (rounded > 65535ull) return 65535u;
    return (uint16_t)rounded;
}

bool tracker_integral_from_luma(const uint8_t *luma, uint16_t width,
                               uint16_t height, uint32_t *sum_buf,
                               uint64_t *sum_sq_buf, size_t sum_len,
                               size_t sum_sq_len, tracker_integral_t *out)
{
    size_t w = width;
    size_t h = height;
    size_t stride = w + 1;
    size_t needed = stride * (h + 1);
    /* w * h cannot overflow a size_t here: width and height are u16. */
    if (sum_len < needed || sum_sq_len < needed) {
        return false;
    }
    /* Zero the first row + first column. */
    for (size_t x = 0; x < stride; ++x) {
        sum_buf[x] = 0;
        sum_sq_buf[x] = 0;
    }
    for (size_t y = 1; y <= h; ++y) {
        sum_buf[y * stride] = 0;
        sum_sq_buf[y * stride] = 0;
    }
    for (size_t y = 0; y < h; ++y) {
        uint32_t row_sum = 0;
        uint64_t row_sum_sq = 0;
        for (size_t x = 0; x < w; ++x) {
            uint32_t pix = luma[y * w + x];
            row_sum += pix;
            row_sum_sq += (uint64_t)pix * (uint64_t)pix;
            size_t ii_idx = (y + 1) * stride + (x + 1);
            size_t above_idx = y * stride + (x + 1);
            sum_buf[ii_idx] = sum_buf[above_idx] + row_sum;
            sum_sq_buf[ii_idx] = sum_sq_buf[above_idx] + row_sum_sq;
        }
    }
    out->sum = sum_buf;
    out->sum_sq = sum_sq_buf;
    out->width = width;
    out->height = height;
    out->stride = stride;
    return true;
}

uint32_t tracker_integral_rect_sum(const tracker_integral_t *ii,
                                   uint16_t rx, uint16_t ry,
                                   uint16_t rw, uint16_t rh)
{
    if ((uint32_t)rx + (uint32_t)rw > (uint32_t)ii->width ||
        (uint32_t)ry + (uint32_t)rh > (uint32_t)ii->height) {
        return 0;
    }
    size_t x0 = rx, y0 = ry, x1 = x0 + rw, y1 = y0 + rh;
    uint32_t top_l = ii->sum[y0 * ii->stride + x0];
    uint32_t top_r = ii->sum[y0 * ii->stride + x1];
    uint32_t bot_l = ii->sum[y1 * ii->stride + x0];
    uint32_t bot_r = ii->sum[y1 * ii->stride + x1];
    return bot_r + top_l - top_r - bot_l;
}

uint64_t tracker_integral_rect_sum_sq(const tracker_integral_t *ii,
                                      uint16_t rx, uint16_t ry,
                                      uint16_t rw, uint16_t rh)
{
    if ((uint32_t)rx + (uint32_t)rw > (uint32_t)ii->width ||
        (uint32_t)ry + (uint32_t)rh > (uint32_t)ii->height) {
        return 0;
    }
    size_t x0 = rx, y0 = ry, x1 = x0 + rw, y1 = y0 + rh;
    uint64_t top_l = ii->sum_sq[y0 * ii->stride + x0];
    uint64_t top_r = ii->sum_sq[y0 * ii->stride + x1];
    uint64_t bot_l = ii->sum_sq[y1 * ii->stride + x0];
    uint64_t bot_r = ii->sum_sq[y1 * ii->stride + x1];
    return bot_r + top_l - top_r - bot_l;
}

size_t tracker_luma_from_rgb565_frame(const uint8_t *frame, size_t frame_len,
                                      uint16_t width, uint16_t height,
                                      uint8_t *out, size_t out_len)
{
    size_t w = width;
    size_t h = height;
    size_t needed = w * h;
    if (out_len < needed || frame_len < needed * 2) {
        return 0;
    }
    for (size_t y = 0; y < h; ++y) {
        for (size_t x = 0; x < w; ++x) {
            size_t off = (y * w + x) * 2;
            uint16_t pixel = ((uint16_t)frame[off] << 8) |
                             (uint16_t)frame[off + 1];
            out[y * w + x] = tracker_luma_from_rgb565(pixel);
        }
    }
    return needed;
}

/* One feature value: the weighted sum of its rectangles in the
 * integral image, in pixel-sum units. */
static int64_t feature_value(const tracker_feature_t *feat,
                             const tracker_integral_t *ii,
                             uint16_t wx, uint16_t wy, uint32_t scale_q16)
{
    int64_t acc = 0;
    size_t count = feat->rect_count > TRACKER_CASCADE_MAX_RECTS
                        ? TRACKER_CASCADE_MAX_RECTS
                        : feat->rect_count;
    for (size_t i = 0; i < count; ++i) {
        const tracker_rect_t *r = &feat->rects[i];
        uint16_t rx = wx + scale_dim(r->x, scale_q16);
        uint16_t ry = wy + scale_dim(r->y, scale_q16);
        uint16_t rw = scale_dim(r->w, scale_q16);
        uint16_t rh = scale_dim(r->h, scale_q16);
        acc += (int64_t)tracker_integral_rect_sum(ii, rx, ry, rw, rh) *
               (int64_t)r->weight;
    }
    return acc;
}

/* Tie-breaker for scan: prefer more stages passed, then larger window. */
static bool better(const tracker_detection_t *cand,
                   const tracker_detection_t *cur)
{
    if (cand->stages_passed != cur->stages_passed) {
        return cand->stages_passed > cur->stages_passed;
    }
    return (uint32_t)cand->w * (uint32_t)cand->h >
           (uint32_t)cur->w * (uint32_t)cur->h;
}

uint16_t tracker_cascade_evaluate(const tracker_cascade_t *cascade,
                                  const tracker_integral_t *ii,
                                  uint16_t wx, uint16_t wy,
                                  uint32_t scale_q16)
{
    uint16_t win_w = scale_dim(cascade->window_w, scale_q16);
    uint16_t win_h = scale_dim(cascade->window_h, scale_q16);
    if (win_w == 0 || win_h == 0) return 0;
    if ((uint32_t)wx + (uint32_t)win_w > (uint32_t)ii->width ||
        (uint32_t)wy + (uint32_t)win_h > (uint32_t)ii->height) {
        return 0;
    }
    uint64_t area = (uint64_t)win_w * (uint64_t)win_h;
    /* Variance norm: sqrt(sumSqs * area - sum * sum). Clamped at 1 to
     * avoid div-by-zero on flat regions where every stump trivially
     * fires. */
    uint64_t win_sum = tracker_integral_rect_sum(ii, wx, wy, win_w, win_h);
    uint64_t win_sum_sq = tracker_integral_rect_sum_sq(ii, wx, wy, win_w, win_h);
    int64_t term_left = (int64_t)win_sum_sq * (int64_t)area;
    int64_t term_right = (int64_t)win_sum * (int64_t)win_sum;
    int64_t var_term = term_left > term_right ? term_left - term_right : 0;
    float var_norm = var_term <= 0 ? 1.0f : (float)sqrt((double)var_term);
    float inv_area = 1.0f / (float)area;

    for (uint16_t s = 0; s < cascade->stage_count; ++s) {
        const tracker_stage_t *stage = &cascade->stages[s];
        float sum = 0.0f;
        for (uint16_t i = 0; i < stage->count; ++i) {
            const tracker_stump_t *stump = &stage->stumps[i];
            float feat = (float)feature_value(&stump->feature, ii, wx, wy,
                                               scale_q16);
            /* Compare against threshold * varNorm / area; the feature
             * value is a raw weighted pixel-sum so we compensate for
             * window area on both sides. */
            float normed = feat * inv_area;
            float cmp = stump->threshold * var_norm * inv_area;
            sum += (normed < cmp) ? stump->left_val : stump->right_val;
        }
        if (sum < stage->threshold) {
            return 0;
        }
    }
    return cascade->stage_count;
}

bool tracker_cascade_scan(const tracker_cascade_t *cascade,
                          const tracker_integral_t *ii,
                          uint32_t min_scale_q16, uint32_t max_scale_q16,
                          uint32_t step_q16, uint16_t pixel_step,
                          tracker_detection_t *out)
{
    bool have_best = false;
    tracker_detection_t best;
    uint32_t scale_q16 = min_scale_q16 < TRACKER_Q16_ONE
                             ? TRACKER_Q16_ONE
                             : min_scale_q16;
    if (step_q16 < TRACKER_Q16_ONE + 1) step_q16 = TRACKER_Q16_ONE + 1;
    if (pixel_step < 1) pixel_step = 1;
    while (scale_q16 <= max_scale_q16) {
        uint16_t win_w = scale_dim(cascade->window_w, scale_q16);
        uint16_t win_h = scale_dim(cascade->window_h, scale_q16);
        if (win_w == 0 || win_h == 0 || win_w > ii->width ||
            win_h > ii->height) {
            break;
        }
        uint32_t max_x = (uint32_t)ii->width - win_w;
        uint32_t max_y = (uint32_t)ii->height - win_h;
        for (uint32_t wy = 0; wy <= max_y; wy += pixel_step) {
            for (uint32_t wx = 0; wx <= max_x; wx += pixel_step) {
                uint16_t passed = tracker_cascade_evaluate(
                    cascade, ii, (uint16_t)wx, (uint16_t)wy, scale_q16);
                if (passed != 0) {
                    tracker_detection_t det = {
                        .x = (uint16_t)wx,
                        .y = (uint16_t)wy,
                        .w = win_w,
                        .h = win_h,
                        .scale_q16 = scale_q16,
                        .stages_passed = passed,
                    };
                    if (!have_best || better(&det, &best)) {
                        best = det;
                        have_best = true;
                    }
                }
            }
        }
        uint64_t next = ((uint64_t)scale_q16 * (uint64_t)step_q16) /
                        (uint64_t)TRACKER_Q16_ONE;
        uint32_t next_u32 = next > UINT32_MAX ? UINT32_MAX : (uint32_t)next;
        if (next_u32 <= scale_q16) break;
        scale_q16 = next_u32;
    }
    if (!have_best) return false;
    *out = best;
    return true;
}

/* Centre an roi_dim x roi_dim window on the normalised centroid inside
 * the frame. Clamps to frame bounds; returns false if the ROI is
 * degenerate (zero area). */
static bool roi_around_centroid(uint16_t frame_w, uint16_t frame_h,
                                float cx_norm, float cy_norm, uint16_t roi_dim,
                                uint16_t *rx, uint16_t *ry, uint16_t *dim_out)
{
    if (frame_w == 0 || frame_h == 0) return false;
    uint16_t dim = roi_dim;
    if (dim > TRACKER_CASCADE_MAX_ROI) dim = TRACKER_CASCADE_MAX_ROI;
    if (dim > frame_w) dim = frame_w;
    if (dim > frame_h) dim = frame_h;
    if (dim == 0) return false;
    float nx = cx_norm;
    float ny = cy_norm;
    if (nx < -1.0f) nx = -1.0f;
    if (nx > 1.0f) nx = 1.0f;
    if (ny < -1.0f) ny = -1.0f;
    if (ny > 1.0f) ny = 1.0f;
    /* midpoint(nx, 1.0) = (nx + 1.0) / 2.0 */
    float cx = (nx + 1.0f) * 0.5f * (float)frame_w;
    float cy = (ny + 1.0f) * 0.5f * (float)frame_h;
    float half = (float)dim * 0.5f;
    float x0 = cx - half;
    if (x0 < 0.0f) x0 = 0.0f;
    float xmax = (float)frame_w - (float)dim;
    if (x0 > xmax) x0 = xmax;
    float y0 = cy - half;
    if (y0 < 0.0f) y0 = 0.0f;
    float ymax = (float)frame_h - (float)dim;
    if (y0 > ymax) y0 = ymax;
    *rx = (uint16_t)x0;
    *ry = (uint16_t)y0;
    *dim_out = dim;
    return true;
}

/* Translate the best ROI-local detection to frame coordinates. */
static tracker_face_detection_t best_detection(const tracker_centroid_scan_t *scan)
{
    tracker_face_detection_t det;
    memset(&det, 0, sizeof(det));
    if (!scan->have_best) return det;
    uint32_t frame_x = (uint32_t)scan->roi_x + scan->best.x;
    uint32_t frame_y = (uint32_t)scan->roi_y + scan->best.y;
    /* Centre = top-left + half the window. */
    float cx = 0.5f * (float)scan->best.w + (float)frame_x;
    float cy = 0.5f * (float)scan->best.h + (float)frame_y;
    float inv_frame_w = 1.0f / (float)scan->frame_w;
    float inv_frame_h = 1.0f / (float)scan->frame_h;
    det.found = true;
    det.centroid_nx = 2.0f * (cx * inv_frame_w) - 1.0f;
    det.centroid_ny = 2.0f * (cy * inv_frame_h) - 1.0f;
    det.frame_rect_x = (uint16_t)frame_x;
    det.frame_rect_y = (uint16_t)frame_y;
    det.frame_rect_w = scan->best.w;
    det.frame_rect_h = scan->best.h;
    det.stages_passed = scan->best.stages_passed;
    return det;
}

/* Load window bounds for the current scale_q16. */
static bool scan_load_current_scale(tracker_centroid_scan_t *scan)
{
    if (scan->scale_q16 > scan->max_scale_q16) return false;
    uint16_t win_w = scale_dim(scan->cascade->window_w, scan->scale_q16);
    uint16_t win_h = scale_dim(scan->cascade->window_h, scan->scale_q16);
    if (win_w == 0 || win_h == 0 || win_w > scan->roi_w || win_h > scan->roi_h) {
        return false;
    }
    scan->win_w = win_w;
    scan->win_h = win_h;
    scan->max_x = scan->roi_w - win_w;
    scan->max_y = scan->roi_h - win_h;
    scan->wx = 0;
    scan->wy = 0;
    return true;
}

/* Advance the scan cursor to the next (scale, wx, wy) position. */
static bool scan_advance_position(tracker_centroid_scan_t *scan)
{
    uint32_t next_x = (uint32_t)scan->wx + scan->pixel_step;
    if (next_x <= (uint32_t)scan->max_x) {
        scan->wx = (uint16_t)next_x;
        return true;
    }
    uint32_t next_y = (uint32_t)scan->wy + scan->pixel_step;
    if (next_y <= (uint32_t)scan->max_y) {
        scan->wx = 0;
        scan->wy = (uint16_t)next_y;
        return true;
    }
    uint64_t next_scale = ((uint64_t)scan->scale_q16 * (uint64_t)scan->step_q16) /
                          (uint64_t)TRACKER_Q16_ONE;
    uint32_t next_u32 = next_scale > UINT32_MAX ? UINT32_MAX : (uint32_t)next_scale;
    if (next_u32 <= scan->scale_q16) return false;
    scan->scale_q16 = next_u32;
    return scan_load_current_scale(scan);
}

bool tracker_cascade_scan_begin(const tracker_cascade_t *cascade,
                                const uint8_t *frame, size_t frame_len,
                                uint16_t frame_w,
                                uint16_t frame_h, float centroid_nx,
                                float centroid_ny, uint16_t roi_dim,
                                tracker_cascade_scratch_t *scratch,
                                tracker_centroid_scan_t *scan)
{
    uint16_t rx, ry, dim;
    if ((size_t)frame_w * (size_t)frame_h * 2u > frame_len) {
        return false;
    }
    if (!roi_around_centroid(frame_w, frame_h, centroid_nx, centroid_ny,
                            roi_dim, &rx, &ry, &dim)) {
        return false;
    }
    /* Extract the luma plane for the ROI. */
    size_t stride = frame_w;
    size_t roi_pixels_x = dim;
    size_t roi_pixels_y = dim;
    for (size_t py = 0; py < roi_pixels_y; ++py) {
        for (size_t px = 0; px < roi_pixels_x; ++px) {
            size_t fx = (size_t)rx + px;
            size_t fy = (size_t)ry + py;
            size_t off = (fy * stride + fx) * 2;
            uint16_t pix = ((uint16_t)frame[off] << 8) |
                           (uint16_t)frame[off + 1];
            scratch->luma[py * roi_pixels_x + px] =
                tracker_luma_from_rgb565(pix);
        }
    }
    size_t cap = ((size_t)TRACKER_CASCADE_MAX_ROI + 1) *
                 ((size_t)TRACKER_CASCADE_MAX_ROI + 1);
    if (!tracker_integral_from_luma(scratch->luma, dim, dim, scratch->sum,
                                    scratch->sum_sq, cap, cap,
                                    &scan->ii)) {
        return false;
    }
    memset(scan, 0, sizeof(*scan));
    scan->cascade = cascade;
    scan->scratch = scratch;
    scan->roi_x = rx;
    scan->roi_y = ry;
    scan->roi_w = dim;
    scan->roi_h = dim;
    scan->frame_w = frame_w;
    scan->frame_h = frame_h;
    scan->scale_q16 = TRACKER_SCAN_MIN_SCALE_Q16 > TRACKER_Q16_ONE
                          ? TRACKER_SCAN_MIN_SCALE_Q16
                          : TRACKER_Q16_ONE;
    scan->step_q16 = TRACKER_SCAN_SCALE_STEP_Q16;
    scan->max_scale_q16 = TRACKER_SCAN_MAX_SCALE_Q16;
    scan->pixel_step = TRACKER_SCAN_PIXEL_STEP;
    if (!scan_load_current_scale(scan)) {
        return false;
    }
    return true;
}

tracker_scan_result_t tracker_cascade_scan_slice(
    tracker_centroid_scan_t *scan, uint32_t max_windows)
{
    tracker_scan_result_t res;
    memset(&res, 0, sizeof(res));
    if (scan->finished) {
        res.status = TRACKER_SCAN_DONE;
        res.detection = best_detection(scan);
        res.found = res.detection.found;
        return res;
    }
    uint32_t budget = max_windows > 1 ? max_windows : 1;
    uint32_t evaluated = 0;
    while (evaluated < budget) {
        uint16_t passed = tracker_cascade_evaluate(
            scan->cascade, &scan->ii, scan->wx, scan->wy, scan->scale_q16);
        if (passed != 0) {
            tracker_detection_t det = {
                .x = scan->wx,
                .y = scan->wy,
                .w = scan->win_w,
                .h = scan->win_h,
                .scale_q16 = scan->scale_q16,
                .stages_passed = passed,
            };
            if (!scan->have_best || better(&det, &scan->best)) {
                scan->best = det;
                scan->have_best = true;
            }
        }
        evaluated++;
        if (!scan_advance_position(scan)) {
            scan->finished = true;
            break;
        }
    }
    res.evaluated = evaluated;
    if (scan->finished) {
        res.status = TRACKER_SCAN_DONE;
        res.detection = best_detection(scan);
        res.found = res.detection.found;
    } else {
        res.status = TRACKER_SCAN_PENDING;
    }
    return res;
}

bool tracker_cascade_scan_around_centroid(
    const tracker_cascade_t *cascade, const uint8_t *frame, size_t frame_len,
    uint16_t frame_w, uint16_t frame_h, float centroid_nx, float centroid_ny,
    uint16_t roi_dim, tracker_cascade_scratch_t *scratch,
    tracker_face_detection_t *out)
{
    tracker_centroid_scan_t scan;
    if (!tracker_cascade_scan_begin(cascade, frame, frame_len, frame_w, frame_h,
                                    centroid_nx, centroid_ny, roi_dim, scratch,
                                    &scan)) {
        return false;
    }
    for (;;) {
        tracker_scan_result_t r = tracker_cascade_scan_slice(&scan, UINT32_MAX);
        if (r.status == TRACKER_SCAN_DONE) {
            if (out != NULL) *out = r.detection;
            return r.detection.found;
        }
    }
}
