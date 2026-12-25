#pragma once

#include <stdbool.h>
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

/* Verdict of one dequeue result from the camera (V4L2 DVP pipeline).
 * Pure-C, host-testable: mirrors the bsp_camera_fetch()/app_camera.c
 * classification of (done flag, error flag, bytesused) against the
 * expected frame size. A full frame is CAMERA_FRAME_BYTES; the DVP driver
 * defect that truncated each frame to one DMA half (15360 B) is what
 * CAMERA_FRAME_TRUNCATED detects. */
typedef enum {
    CAMERA_FRAME_GOOD = 0,      /* done && !error && bytesused == frame_bytes */
    CAMERA_FRAME_TRUNCATED,     /* done && !error && 0 < bytesused < frame_bytes */
    CAMERA_FRAME_OVERSIZED,     /* done && !error && bytesused > frame_bytes */
    CAMERA_FRAME_EMPTY,         /* done && !error && bytesused == 0 */
    CAMERA_FRAME_ERROR,         /* error flag, or !done */
} camera_frame_verdict_t;

/* Classify a camera buffer dequeue result. `done`/`error` are the V4L2
 * DONE/ERROR flags, `bytesused` the received size, `frame_bytes` the
 * expected full-frame size. */
camera_frame_verdict_t camera_frame_classify(bool done, bool error,
                                             size_t bytesused,
                                             size_t frame_bytes);

/* Luminance summary of a packed RGB565 big-endian frame (GC0308 DVP output).
 * Used to split a dark/grey-preview defect (low min/max, tight spread) from a
 * blit/luma bug (normal spread). Pure-C, host-testable. */
typedef struct {
    bool valid;       /* false when src was NULL or pixels == 0 */
    size_t pixels;    /* pixels scanned */
    uint32_t lum_sum; /* sum of per-pixel luma (0-255 each) */
    uint32_t lum_min; /* minimum luma 0-255 */
    uint32_t lum_max; /* maximum luma 0-255 */
} camera_frame_stats_t;

/* Scan `pixels` pixels and accumulate per-pixel luma (BT.601 weights). */
void camera_frame_stats(const uint8_t *src, size_t pixels,
                        camera_frame_stats_t *out);

#ifdef __cplusplus
}
#endif
