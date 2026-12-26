#pragma once
#include "tracker_luma.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Block-grid motion tracker.
 *
 * Pure-C port of `crates/tracker/src/lib.rs` (host-testable, no
 * ESP-IDF). Consumes big-endian RGB565 camera frames, computes
 * inter-frame motion via per-block luma deltas, and emits a target
 * head pose (pan/tilt degrees) for the servos. Algorithm contract
 * matches the Rust crate field-for-field so the C firmware and the
 * Rust reference produce identical poses on the same frames.
 */

/* Core safe pose range (stackchan-core/src/head.rs). */
#define TRACKER_MAX_PAN_DEG 45.0f
#define TRACKER_MIN_TILT_DEG 0.0f
#define TRACKER_MAX_TILT_DEG 30.0f

#define TRACKER_MAX_CANDIDATES 4u
#define TRACKER_MAX_TEMPORAL_WINDOW 8u

typedef enum {
    TRACKER_MOTION_WARMUP = 0,
    TRACKER_MOTION_TRACKING,
    TRACKER_MOTION_HOLDING,
    TRACKER_MOTION_RETURNING,
    TRACKER_MOTION_GLOBAL_EVENT,
} tracker_motion_t;

typedef struct {
    float pan_deg;
    float tilt_deg;
} tracker_pose_t;

/* Mirrors tracker::TrackerConfig. */
typedef struct {
    uint16_t frame_width;
    uint16_t frame_height;
    uint16_t blocks_x;
    uint16_t blocks_y;
    uint8_t subsample_step;
    float fov_h_deg;
    float fov_v_deg;
    float block_threshold;
    uint16_t min_fired_cells;
    float max_fired_fraction;
    uint8_t temporal_window;
    uint8_t temporal_required;
    uint16_t min_blob_cells;
    float p_gain;
    float dead_zone;
    float max_step_deg;
    uint32_t idle_timeout_ms;
    float idle_step_deg;
    bool flip_x;
    bool flip_y;
    float target_smoothing_alpha;
} tracker_config_t;

/* One detected motion blob, after temporal filtering + CCL. */
typedef struct {
    float nx;          /* normalised centroid [-1, 1], frame coords */
    float ny;
    uint16_t cell_count;
} tracker_candidate_t;

/* Outcome of one tracker_step call. */
typedef struct {
    uint16_t fired_cells;
    bool has_centroid;
    float centroid_nx;
    float centroid_ny;
    tracker_motion_t motion;
    tracker_pose_t target;        /* published (smoothed) pose */
    tracker_candidate_t candidates[TRACKER_MAX_CANDIDATES];
    uint8_t candidate_count;
    bool face_present;
    bool has_face_centroid;
    float face_nx;
    float face_ny;
} tracker_outcome_t;

typedef struct {
    tracker_config_t config;
    uint8_t prev_grid[TRACKER_MAX_BLOCKS];
    bool have_prev;
    uint8_t fire_history[TRACKER_MAX_BLOCKS];
    tracker_pose_t target_pose;      /* internal P-gain accumulator */
    tracker_pose_t published_pose;   /* EMA output published to callers */
    uint32_t idle_ms;
} tracker_t;
/* One blob from connected-component labelling. */
typedef struct {
    uint16_t sum_x;
    uint16_t sum_y;
    uint16_t cell_count;
} tracker_blob_t;

/*
 * Reusable working set for tracker_step().
 *
 * A full-resolution frame (16x16 blocks) needs ~3.25 KiB of scratch: the
 * current luma grid, the temporal filter mask, the labelled blobs and the
 * flood-fill working arrays. That exceeds the camera task's 4096 B stack
 * once a single `tracker_step` frame plus its own locals is on it, so the
 * scratch is a caller-owned object — allocated from PSRAM in the firmware
 * (mirroring `tracker_cascade_scratch_t`) and stack-allocated by the host
 * tests. `tracker_step` writes all of it before reading it.
 */
typedef struct {
    uint8_t curr_grid[TRACKER_MAX_BLOCKS];
    bool filtered[TRACKER_MAX_BLOCKS];
    tracker_blob_t blobs[TRACKER_MAX_BLOCKS];
    bool visited[TRACKER_MAX_BLOCKS];
    uint16_t stack_x[TRACKER_MAX_BLOCKS];
    uint16_t stack_y[TRACKER_MAX_BLOCKS];
} tracker_scratch_t;

const tracker_config_t *tracker_default_config(void);

void tracker_init(tracker_t *t, const tracker_config_t *config);

/* Most-recently commanded (smoothed) target pose. */
tracker_pose_t tracker_target_pose(const tracker_t *t);

/* Forget the previous frame and reset the target to NEUTRAL. */
void tracker_reset(tracker_t *t);

/*
 * Process one frame. `frame` must hold at least
 * frame_width * frame_height * 2 bytes of big-endian RGB565; frames
 * smaller than that produce a warmup result with the target unchanged.
 * `dt_ms` is the wall-clock interval since the previous step. `scratch`
 * is the caller's reusable working set (see tracker_scratch_t).
 */
tracker_outcome_t tracker_step(tracker_t *t, const uint8_t *frame,
                               size_t frame_len, uint32_t dt_ms,
                               tracker_scratch_t *scratch);

#ifdef __cplusplus
}
#endif
