/*
 * Pure-C port of crates/tracker/src/lib.rs.
 * See tracker_track.h for the algorithm contract.
 */

#include "tracker_track.h"

#include <string.h>

static float clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* Pose::clamped(): pan ±MAX_PAN_DEG, tilt [MIN_TILT_DEG, MAX_TILT_DEG];
 * NaN collapses to 0 for that axis (servos can't honour NaN, and a
 * non-number passed into pulse-width math upstream is a latent bug). */
static tracker_pose_t pose_clamped(tracker_pose_t p)
{
    tracker_pose_t out;
    out.pan_deg = (p.pan_deg != p.pan_deg)
                      ? 0.0f
                      : clampf(p.pan_deg, -TRACKER_MAX_PAN_DEG,
                               TRACKER_MAX_PAN_DEG);
    out.tilt_deg = (p.tilt_deg != p.tilt_deg)
                       ? 0.0f
                       : clampf(p.tilt_deg, TRACKER_MIN_TILT_DEG,
                                TRACKER_MAX_TILT_DEG);
    return out;
}

static tracker_pose_t pose_new(float pan, float tilt)
{
    tracker_pose_t p;
    p.pan_deg = pan;
    p.tilt_deg = tilt;
    return p;
}

const tracker_config_t *tracker_default_config(void)
{
    static const tracker_config_t def = {
        .frame_width = 320,
        .frame_height = 240,
        .blocks_x = 8,
        .blocks_y = 6,
        .subsample_step = 2,
        .fov_h_deg = 62.0f,
        .fov_v_deg = 49.0f,
        .block_threshold = 0.08f,
        .min_fired_cells = 2,
        .max_fired_fraction = 0.50f,
        .temporal_window = 1,
        .temporal_required = 1,
        .min_blob_cells = 2,
        .p_gain = 0.4f,
        .dead_zone = 0.10f,
        .max_step_deg = 4.0f,
        .idle_timeout_ms = 3000,
        .idle_step_deg = 1.0f,
        .flip_x = false,
        .flip_y = false,
        .target_smoothing_alpha = 1.0f,
    };
    return &def;
}

void tracker_init(tracker_t *t, const tracker_config_t *config)
{
    memset(t, 0, sizeof(*t));
    if (config != NULL) {
        t->config = *config;
    } else {
        t->config = *tracker_default_config();
    }
    t->target_pose = pose_new(0.0f, 0.0f);
    t->published_pose = pose_new(0.0f, 0.0f);
}

tracker_pose_t tracker_target_pose(const tracker_t *t)
{
    return t->published_pose;
}

/* Refresh published_pose from target_pose via the configured EMA.
 * Called once per outcome construction so smoothing keeps converging
 * during Holding / Returning even when the accumulator hasn't moved. */
static tracker_pose_t tracker_publish(tracker_t *t)
{
    float alpha = clampf(t->config.target_smoothing_alpha, 0.05f, 1.0f);
    if (alpha >= 1.0f) {
        t->published_pose = t->target_pose;
    } else {
        float inv = 1.0f - alpha;
        t->published_pose.pan_deg =
            inv * t->published_pose.pan_deg + alpha * t->target_pose.pan_deg;
        t->published_pose.tilt_deg =
            inv * t->published_pose.tilt_deg + alpha * t->target_pose.tilt_deg;
    }
    return t->published_pose;
}

void tracker_reset(tracker_t *t)
{
    t->have_prev = false;
    t->target_pose = pose_new(0.0f, 0.0f);
    t->published_pose = pose_new(0.0f, 0.0f);
    t->idle_ms = 0;
    memset(t->fire_history, 0, sizeof(t->fire_history));
}

static uint16_t clamp_blocks(uint16_t requested, uint16_t max)
{
    if (requested == 0) return 1;
    if (requested > max) return max;
    return requested;
}

/* Step value toward target by at most step units. */
static float slew_toward(float value, float target, float step)
{
    float diff = target - value;
    if (diff < 0.0f) diff = -diff;
    if (diff <= step) return target;
    return target > value ? value + step : value - step;
}

/* Outcome for a "no motion this frame" step: splits the idle-timeout /
 * return-to-centre logic out of step() for readability. */
static tracker_outcome_t no_motion_outcome(tracker_t *t, uint32_t dt_ms,
                                           uint16_t fired_cells)
{
    tracker_outcome_t o;
    memset(&o, 0, sizeof(o));
    t->idle_ms = (t->idle_ms > UINT32_MAX - dt_ms) ? UINT32_MAX
                                                   : t->idle_ms + dt_ms;
    if (t->idle_ms < t->config.idle_timeout_ms) {
        o.motion = TRACKER_MOTION_HOLDING;
    } else {
        float step = t->config.idle_step_deg > 0.0f ? t->config.idle_step_deg
                                                    : 0.0f;
        t->target_pose = pose_clamped(pose_new(
            slew_toward(t->target_pose.pan_deg, 0.0f, step),
            slew_toward(t->target_pose.tilt_deg, 0.0f, step)));
        o.motion = TRACKER_MOTION_RETURNING;
    }
    o.fired_cells = fired_cells;
    o.target = tracker_publish(t);
    return o;
}

/* 4-connected CCL via iterative flood-fill; each fired cell is visited
 * exactly once. Stack capacity equals MAX_BLOCKS — the worst-case blob
 * fills the entire grid. Uses the caller's scratch (no large stack
 * locals: the camera task stack is only 4096 B). Returns the blob count. */
static int label_blobs(const bool *filtered, uint16_t bx, uint16_t by,
                       tracker_blob_t *blobs, int max_blobs,
                       bool *visited, uint16_t *stack_x, uint16_t *stack_y)
{
    memset(visited, 0, TRACKER_MAX_BLOCKS * sizeof(*visited));

    size_t cols = bx;
    size_t rows = by;
    int count = 0;

    for (size_t sy = 0; sy < rows; ++sy) {
        for (size_t sx = 0; sx < cols; ++sx) {
            size_t seed = sy * cols + sx;
            if (!filtered[seed] || visited[seed]) {
                continue;
            }
            size_t sp = 0;
            stack_x[sp] = (uint16_t)sx;
            stack_y[sp] = (uint16_t)sy;
            sp++;
            visited[seed] = true;
            tracker_blob_t blob = {.sum_x = 0, .sum_y = 0, .cell_count = 0};
            while (sp > 0) {
                sp--;
                uint16_t cx = stack_x[sp];
                uint16_t cy = stack_y[sp];
                blob.sum_x += cx;
                blob.sum_y += cy;
                blob.cell_count++;
                uint16_t nbx[4];
                uint16_t nby[4];
                bool nin[4];
                nbx[0] = cx > 0 ? (uint16_t)(cx - 1) : 0;
                nby[0] = cy;
                nin[0] = cx > 0;
                nbx[1] = (uint16_t)(cx + 1);
                nby[1] = cy;
                nin[1] = (size_t)cx + 1 < cols;
                nbx[2] = cx;
                nby[2] = cy > 0 ? (uint16_t)(cy - 1) : 0;
                nin[2] = cy > 0;
                nbx[3] = cx;
                nby[3] = (uint16_t)(cy + 1);
                nin[3] = (size_t)cy + 1 < rows;
                for (int k = 0; k < 4; ++k) {
                    if (!nin[k]) continue;
                    size_t nidx = (size_t)nby[k] * cols + nbx[k];
                    if (filtered[nidx] && !visited[nidx]) {
                        visited[nidx] = true;
                        if (sp < TRACKER_MAX_BLOCKS) {
                            stack_x[sp] = nbx[k];
                            stack_y[sp] = nby[k];
                            sp++;
                        }
                    }
                }
            }
            if (count < max_blobs) {
                blobs[count++] = blob;
            }
        }
    }
    return count;
}

/* Sort key: cell_count descending. */
static int cmp_blob_desc(const void *a, const void *b)
{
    const tracker_blob_t *ba = (const tracker_blob_t *)a;
    const tracker_blob_t *bb = (const tracker_blob_t *)b;
    if (ba->cell_count < bb->cell_count) return 1;
    if (ba->cell_count > bb->cell_count) return -1;
    return 0;
}

tracker_outcome_t tracker_step(tracker_t *t, const uint8_t *frame,
                               size_t frame_len, uint32_t dt_ms,
                               tracker_scratch_t *scratch)
{
    tracker_config_t *cfg = &t->config;
    uint16_t bx = clamp_blocks(cfg->blocks_x, TRACKER_MAX_BLOCKS_X);
    uint16_t by = clamp_blocks(cfg->blocks_y, TRACKER_MAX_BLOCKS_Y);
    size_t total = (size_t)bx * (size_t)by;

    size_t need = (size_t)cfg->frame_width * (size_t)cfg->frame_height *
                  TRACKER_BYTES_PER_PIXEL;
    tracker_outcome_t o;
    memset(&o, 0, sizeof(o));
    if (frame_len < need) {
        o.motion = TRACKER_MOTION_WARMUP;
        o.target = tracker_publish(t);
        return o;
    }

    memset(scratch, 0, sizeof(*scratch));
    uint8_t *curr_grid = scratch->curr_grid;
    tracker_fill_block_luma(frame, frame_len, cfg->frame_width,
                            cfg->frame_height, bx, by, cfg->subsample_step,
                            curr_grid);

    if (!t->have_prev) {
        memcpy(t->prev_grid, curr_grid, total);
        t->have_prev = true;
        o.motion = TRACKER_MOTION_WARMUP;
        o.target = tracker_publish(t);
        return o;
    }

    float bt = clampf(cfg->block_threshold, 0.0f, 1.0f);
    uint16_t threshold_u = (uint16_t)(bt * 255.0f);
    uint16_t max_fired =
        (uint16_t)(clampf(cfg->max_fired_fraction, 0.0f, 1.0f) * (float)total);

    uint8_t temporal_window = cfg->temporal_window;
    if (temporal_window > TRACKER_MAX_TEMPORAL_WINDOW)
        temporal_window = TRACKER_MAX_TEMPORAL_WINDOW;
    if (temporal_window < 1) temporal_window = 1;
    uint8_t temporal_required = cfg->temporal_required;
    if (temporal_required < 1) temporal_required = 1;
    if (temporal_required > temporal_window) temporal_required = temporal_window;
    uint8_t history_mask = temporal_window >= 8
                               ? 0xFF
                               : (uint8_t)((1u << temporal_window) - 1);

    bool *filtered = scratch->filtered;
    uint16_t fired_cells = 0;
    for (uint16_t iy = 0; iy < by; ++iy) {
        for (uint16_t ix = 0; ix < bx; ++ix) {
            size_t idx = (size_t)iy * bx + ix;
            uint16_t curr = curr_grid[idx];
            uint16_t prev = t->prev_grid[idx];
            uint16_t delta = curr > prev ? curr - prev : prev - curr;
            bool raw_fired = delta > threshold_u;
            uint8_t shifted = (uint8_t)((t->fire_history[idx] << 1) &
                                        history_mask);
            uint8_t new_history = shifted | (raw_fired ? 1u : 0u);
            t->fire_history[idx] = new_history;
            uint8_t h = new_history;
            uint32_t ones = 0;
            while (h) { ones += h & 1u; h >>= 1; }
            if (ones >= temporal_required) {
                filtered[idx] = true;
                fired_cells++;
            } else {
                filtered[idx] = false;
            }
        }
    }
    /* Roll the previous grid forward unconditionally — even on a
     * global-event frame the next delta must be against the new state. */
    memcpy(t->prev_grid, curr_grid, total);

    if (fired_cells > max_fired) {
        t->idle_ms = 0;
        o.fired_cells = fired_cells;
        o.motion = TRACKER_MOTION_GLOBAL_EVENT;
        o.target = tracker_publish(t);
        return o;
    }

    tracker_blob_t *blobs = scratch->blobs;
    int blob_count = label_blobs(filtered, bx, by, blobs, TRACKER_MAX_BLOCKS,
                                 scratch->visited, scratch->stack_x,
                                 scratch->stack_y);

    /* Retain blobs >= min_blob_cells (drop scatter noise the temporal
     * filter happened to let through). */
    int kept = 0;
    for (int i = 0; i < blob_count; ++i) {
        if (blobs[i].cell_count >= cfg->min_blob_cells) {
            blobs[kept++] = blobs[i];
        }
    }
    blob_count = kept;

    uint32_t sum_x = 0, sum_y = 0;
    uint16_t valid_cells = 0;
    for (int i = 0; i < blob_count; ++i) {
        sum_x += blobs[i].sum_x;
        sum_y += blobs[i].sum_y;
        valid_cells += blobs[i].cell_count;
    }

    if (valid_cells < cfg->min_fired_cells) {
        o = no_motion_outcome(t, dt_ms, valid_cells);
        return o;
    }

    /* Candidates: blobs sorted by cell_count descending, capped. */
    qsort(blobs, blob_count, sizeof(blobs[0]), cmp_blob_desc);
    float half_x = ((float)bx - 1.0f) * 0.5f;
    float half_y = ((float)by - 1.0f) * 0.5f;
    float half_x_safe = half_x > 0.5f ? half_x : 0.5f;
    float half_y_safe = half_y > 0.5f ? half_y : 0.5f;
    uint8_t cand_count = 0;
    for (int i = 0; i < blob_count &&
                          (uint16_t)cand_count < TRACKER_MAX_CANDIDATES;
         ++i) {
        float cx = (float)blobs[i].sum_x / (float)blobs[i].cell_count;
        float cy = (float)blobs[i].sum_y / (float)blobs[i].cell_count;
        float nx = (cx - half_x) / half_x_safe;
        float ny = (cy - half_y) / half_y_safe;
        if (cfg->flip_x) nx = -nx;
        if (cfg->flip_y) ny = -ny;
        o.candidates[cand_count].nx = nx;
        o.candidates[cand_count].ny = ny;
        o.candidates[cand_count].cell_count = blobs[i].cell_count;
        cand_count++;
    }
    o.candidate_count = cand_count;

    /* Centroid in block-index space, then normalised to [-1, 1]. */
    float cell_cx = (float)sum_x / (float)valid_cells;
    float cell_cy = (float)sum_y / (float)valid_cells;
    float nx = (cell_cx - half_x) / half_x_safe;
    float ny = (cell_cy - half_y) / half_y_safe;
    if (cfg->flip_x) nx = -nx;
    if (cfg->flip_y) ny = -ny;

    float dz = clampf(cfg->dead_zone, 0.0f, 0.99f);
    float nx_eff = (nx < 0.0f ? -nx : nx) < dz ? 0.0f : nx;
    float ny_eff = (ny < 0.0f ? -ny : ny) < dz ? 0.0f : ny;

    /* Sign convention: nx > 0 → motion right-of-centre → +pan;
     * ny > 0 → motion below centre → -tilt (positive tilt = nod up). */
    float pan_delta = clampf(nx_eff * cfg->fov_h_deg * 0.5f * cfg->p_gain,
                             -cfg->max_step_deg, cfg->max_step_deg);
    float tilt_delta = clampf(-ny_eff * cfg->fov_v_deg * 0.5f * cfg->p_gain,
                              -cfg->max_step_deg, cfg->max_step_deg);

    t->target_pose = pose_clamped(
        pose_new(t->target_pose.pan_deg + pan_delta,
                 t->target_pose.tilt_deg + tilt_delta));
    t->idle_ms = 0;

    o.fired_cells = valid_cells;
    o.has_centroid = true;
    o.centroid_nx = nx;
    o.centroid_ny = ny;
    o.motion = TRACKER_MOTION_TRACKING;
    o.target = tracker_publish(t);
    return o;
}
