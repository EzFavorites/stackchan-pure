#include "camera_frame.h"

#include <stddef.h>

void camera_frame_be_to_native(const uint8_t *src, uint16_t *dst, size_t pixels)
{
    if (src == NULL || dst == NULL) {
        return;
    }
    for (size_t i = 0; i < pixels; ++i) {
        dst[i] = (uint16_t)(((uint16_t)src[i * 2] << 8) | (uint16_t)src[i * 2 + 1]);
    }
}

void camera_frame_stats(const uint8_t *src, size_t pixels,
                        camera_frame_stats_t *out)
{
    if (out == NULL) {
        return;
    }
    out->valid = (src != NULL && pixels > 0);
    out->pixels = 0;
    out->lum_sum = 0;
    out->lum_min = 255;
    out->lum_max = 0;
    if (!out->valid) {
        /* NULL / empty input: report an empty, not-a-frame result. */
        out->lum_min = 0;
        return;
    }
    for (size_t i = 0; i < pixels; ++i) {
        uint16_t px = (uint16_t)(((uint16_t)src[i * 2] << 8) |
                                 (uint16_t)src[i * 2 + 1]);
        uint32_t r5 = (px >> 11) & 0x1F;
        uint32_t g6 = (px >> 5) & 0x3F;
        uint32_t b5 = px & 0x1F;
        /* Expand to 0-255 then BT.601 luma (0-255). */
        uint32_t r = (r5 * 255u) / 31u;
        uint32_t g = (g6 * 255u) / 63u;
        uint32_t b = (b5 * 255u) / 31u;
        uint32_t luma = (77u * r + 150u * g + 29u * b) >> 8;
        if (luma > 255u) luma = 255u;
        out->lum_sum += luma;
        if (luma < out->lum_min) out->lum_min = luma;
        if (luma > out->lum_max) out->lum_max = luma;
    }
    out->pixels = pixels;
}
