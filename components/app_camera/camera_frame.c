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
