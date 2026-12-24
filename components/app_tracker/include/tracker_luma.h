#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * RGB565 → per-block luma reduction.
 *
 * Pure-C port of `crates/tracker/src/luma.rs` (host-testable, no ESP-IDF).
 *
 * Coordinate convention: pixels are row-major, byte index for pixel
 * (x, y) is `(y * width + x) * BYTES_PER_PIXEL`. Each pixel is two
 * bytes, big-endian (the GC0308 RGB565_BE emit order).
 *
 * Luma approximation: `y ≈ (R8 + 2·G8 + B8) >> 2` — adds-and-shifts
 * only, ~5 ops per pixel. The tracker compares deltas, not absolute
 * values, so the extra precision of full-weight Rec. 601 isn't worth
 * the cycles.
 */

#define TRACKER_BYTES_PER_PIXEL 2u

#define TRACKER_MAX_BLOCKS_X 16u
#define TRACKER_MAX_BLOCKS_Y 16u
#define TRACKER_MAX_BLOCKS (TRACKER_MAX_BLOCKS_X * TRACKER_MAX_BLOCKS_Y)

/* Approximate luma from one RGB565 pixel (0..255). */
uint8_t tracker_luma_from_rgb565(uint16_t pixel);

/*
 * Compute the per-block mean luma for one frame.
 *
 * `frame` must hold at least `width * height * BYTES_PER_PIXEL` bytes
 * of big-endian RGB565. `blocks_x` × `blocks_y` cells (≤ MAX_BLOCKS_X /
 * MAX_BLOCKS_Y) of width `floor(width / blocks_x)` and height
 * `floor(height / blocks_y)` are scanned. `subsample_step` skips
 * pixels inside each block (1 = every pixel, 2 = every other in both
 * axes).
 *
 * `out[0 .. blocks_x * blocks_y]` is filled with mean luma values in
 * [0, 255]; entries past that range are untouched.
 */
void tracker_fill_block_luma(const uint8_t *frame, size_t frame_len,
                             uint16_t width, uint16_t height,
                             uint16_t blocks_x, uint16_t blocks_y,
                             uint8_t subsample_step, uint8_t *out);

#ifdef __cplusplus
}
#endif
