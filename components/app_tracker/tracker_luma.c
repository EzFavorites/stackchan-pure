/*
 * Pure-C port of crates/tracker/src/luma.rs.
 * See tracker_luma.h for the coordinate and luma conventions.
 */

#include "tracker_luma.h"

uint8_t tracker_luma_from_rgb565(uint16_t pixel)
{
    uint32_t r5 = (pixel >> 11) & 0x1Fu;
    uint32_t g6 = (pixel >> 5) & 0x3Fu;
    uint32_t b5 = pixel & 0x1Fu;
    uint32_t r8 = (r5 << 3) | (r5 >> 2);
    uint32_t g8 = (g6 << 2) | (g6 >> 4);
    uint32_t b8 = (b5 << 3) | (b5 >> 2);
    uint32_t y = (r8 + 2 * g8 + b8) >> 2;
    /* Weights sum to 4, so y ≤ 255 and fits u8. */
    return (uint8_t)y;
}

void tracker_fill_block_luma(const uint8_t *frame, size_t frame_len,
                             uint16_t width, uint16_t height,
                             uint16_t blocks_x, uint16_t blocks_y,
                             uint8_t subsample_step, uint8_t *out)
{
    if (blocks_x == 0 || blocks_y == 0) {
        return;
    }
    size_t bx = blocks_x;
    size_t by = blocks_y;
    size_t w = width;
    size_t h = height;
    size_t block_w = w / bx;
    size_t block_h = h / by;
    if (block_w == 0 || block_h == 0) {
        return;
    }
    size_t step = subsample_step > 1 ? subsample_step : 1;

    for (size_t iy = 0; iy < by; ++iy) {
        for (size_t ix = 0; ix < bx; ++ix) {
            size_t x0 = ix * block_w;
            size_t y0 = iy * block_h;
            uint32_t sum = 0;
            uint32_t count = 0;
            for (size_t y = y0; y < y0 + block_h; y += step) {
                size_t row_off = y * w * TRACKER_BYTES_PER_PIXEL;
                for (size_t x = x0; x < x0 + block_w; x += step) {
                    size_t off = row_off + x * TRACKER_BYTES_PER_PIXEL;
                    /* Bounds check folded in, as in the Rust version: a
                     * truncated DMA capture must not read past the end. */
                    if (off + 1 < frame_len) {
                        uint16_t pixel = ((uint16_t)frame[off] << 8) |
                                         (uint16_t)frame[off + 1];
                        sum += tracker_luma_from_rgb565(pixel);
                        count += 1;
                    }
                }
            }
            size_t cell = iy * bx + ix;
            if (cell < TRACKER_MAX_BLOCKS && out != NULL && count > 0) {
                out[cell] = (uint8_t)(sum / count);
            }
        }
    }
}
