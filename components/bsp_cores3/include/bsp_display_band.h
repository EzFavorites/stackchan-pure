#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Dirty-band geometry shared by bsp_display.c and the host test: 240/8 = 30
 * bands of 8 rows. */
#define BSP_BAND_ROWS       8
#define BSP_BAND_COUNT_MAX  30

/* Native little-endian (r<<11)|(g<<5)|b RGB565 -> wire high-byte-first
 * (ILI9342CRgb565) byte order. */
static inline uint16_t bsp_display_swap16(uint16_t v)
{
    return (uint16_t)((v >> 8) | (v << 8));
}

/* Copy one dirty band out of a `frame_width`-wide RGB565 frame into a
 * tightly packed band buffer: rows [y0, y0+rows), columns [bx0, bx1). The
 * destination stride is (bx1 - bx0), NOT frame_width, so each row must be
 * copied from its own source row span. A flat copy reads the leftover
 * pixels of row 0 from row 1 onward when the span is narrower than the
 * frame (the dirty-band common case).
 *
 * `be_copy` selects memcpy (camera RGB565X bytes already in wire order) vs
 * per-pixel byte swap (native-LE avatar canvas). */
static inline void bsp_display_band_copy(uint16_t *band, const uint16_t *frame,
                                         int frame_width, int y0, int rows,
                                         int bx0, int bx1, bool be_copy)
{
    size_t span = (size_t)(bx1 - bx0);
    for (int y = 0; y < rows; ++y) {
        const uint16_t *s =
            frame + (size_t)(y0 + y) * (size_t)frame_width + (size_t)bx0;
        uint16_t *d = band + (size_t)y * span;
        if (be_copy) {
            memcpy(d, s, span * sizeof(uint16_t));
        } else {
            for (size_t x = 0; x < span; ++x) d[x] = bsp_display_swap16(s[x]);
        }
    }
}
