#pragma once

#include <esp_err.h>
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

/* Verdict of one camera fetch, against the full-frame contract.
 *
 * bsp_camera_fetch() consumes the V4L2 DONE/ERROR flags itself: it
 * re-queues and skips any !DONE or ERROR buffer, and clamps the returned
 * length to the mmap buffer length (which esp_video sizes as the frame
 * size, 153600 for QVGA RGB565, aligned to 4). So the only inputs the
 * consumer actually has are the fetch error code and the returned length;
 * a length over the frame size is therefore unreachable and is not a
 * verdict. CAMERA_FRAME_TRUNCATED is what the DVP driver defect -- GDMA
 * halting after one DMA half -- produced: 15360 bytes of 153600. */
typedef enum {
    CAMERA_FRAME_GOOD = 0,    /* fetch OK, len == frame_bytes */
    CAMERA_FRAME_TRUNCATED,   /* fetch OK, len < frame_bytes (broken stream) */
    CAMERA_FRAME_FETCH_ERROR, /* fetch failed: DQBUF timeout, bad buffer,
                               * or stream not running */
} camera_frame_verdict_t;

/* Classify one bsp_camera_fetch() result. `fetch_err` is what the fetch
 * returned, `len` the length it reported, `frame_bytes` the expected full
 * frame size. The error code dominates: on the error paths no buffer is
 * held, so `len` is meaningless there. */
camera_frame_verdict_t camera_frame_classify(esp_err_t fetch_err, size_t len,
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
