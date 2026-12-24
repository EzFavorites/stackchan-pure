#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* QVGA RGB565 frame contract — matches Rust camera.rs (/sd/CAPTURE.565 is
 * raw RGB565 big-endian). */
#define CAMERA_FRAME_WIDTH 320
#define CAMERA_FRAME_HEIGHT 240
#define CAMERA_FRAME_PIXELS ((size_t)CAMERA_FRAME_WIDTH * (size_t)CAMERA_FRAME_HEIGHT)
#define CAMERA_FRAME_BYTES (CAMERA_FRAME_PIXELS * 2u)

/* Convert packed RGB565 big-endian bytes (high byte first; GC0308 output and
 * the /sd/CAPTURE.565 wire format) into the panel-native uint16 pixel array
 * that bsp_display_blit() expects (same layout the face renderer writes).
 * Pure-C, host-testable. */
void camera_frame_be_to_native(const uint8_t *src, uint16_t *dst, size_t pixels);

#ifdef __cplusplus
}
#endif
