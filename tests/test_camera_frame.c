#include "camera_frame.h"

#include <stdio.h>
#include <stdint.h>
#include <string.h>

static int failures = 0;

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

static void test_frame_constants(void)
{
    check(CAMERA_FRAME_WIDTH == 320, "frame width 320");
    check(CAMERA_FRAME_HEIGHT == 240, "frame height 240");
    check(CAMERA_FRAME_PIXELS == 320u * 240u, "pixels 76800");
    check(CAMERA_FRAME_BYTES == 320u * 240u * 2u, "bytes 153600");
}

static void test_classify(void)
{
    /* A full frame is the only GOOD verdict. */
    check(camera_frame_classify(ESP_OK, CAMERA_FRAME_BYTES,
                                CAMERA_FRAME_BYTES) == CAMERA_FRAME_GOOD,
          "full frame good");

    /* The defect this branch fixes: GDMA halted after one DMA half, so the
     * DVP delivered 15360 of 153600 bytes with ESP_OK. It must NOT classify
     * GOOD, or app_camera would blit a garbage frame at full speed while the
     * DVP task churns and IDLE starves (TaskWdt reset loop). */
    check(camera_frame_classify(ESP_OK, 15360, CAMERA_FRAME_BYTES) ==
              CAMERA_FRAME_TRUNCATED,
          "15360-byte frame truncated");

    /* Zero-length and just-short frames are truncation too, not GOOD. */
    check(camera_frame_classify(ESP_OK, 0, CAMERA_FRAME_BYTES) ==
              CAMERA_FRAME_TRUNCATED,
          "zero-length frame truncated");
    check(camera_frame_classify(ESP_OK, CAMERA_FRAME_BYTES - 2,
                                CAMERA_FRAME_BYTES) == CAMERA_FRAME_TRUNCATED,
          "one pixel short truncated");

    /* Fetch errors dominate the length: no buffer is held on those paths.
     * (ESP_FAIL = DQBUF timeout / unknown buffer, ESP_ERR_INVALID_STATE =
     * fd closed or stream stopped, ESP_ERR_INVALID_ARG.) */
    check(camera_frame_classify(ESP_FAIL, CAMERA_FRAME_BYTES,
                                CAMERA_FRAME_BYTES) == CAMERA_FRAME_FETCH_ERROR,
          "DQBUF timeout -> fetch error");
    check(camera_frame_classify(ESP_ERR_INVALID_STATE, 0,
                                CAMERA_FRAME_BYTES) == CAMERA_FRAME_FETCH_ERROR,
          "stream stopped -> fetch error");
    check(camera_frame_classify(ESP_FAIL, 0, CAMERA_FRAME_BYTES) ==
              CAMERA_FRAME_FETCH_ERROR,
          "error with stale zero len -> fetch error");
}

static void test_be_to_native_known_colors(void)
{
    /* RGB565 big-endian bytes: red F8 00, green 07 E0, blue 00 1F, white FF FF. */
    const uint8_t src[] = {0xF8, 0x00, 0x07, 0xE0, 0x00, 0x1F, 0xFF, 0xFF, 0x12, 0x34};
    uint16_t dst[5] = {0};
    camera_frame_be_to_native(src, dst, 5);
    check(dst[0] == 0xF800, "red -> 0xF800");
    check(dst[1] == 0x07E0, "green -> 0x07E0");
    check(dst[2] == 0x001F, "blue -> 0x001F");
    check(dst[3] == 0xFFFF, "white -> 0xFFFF");
    check(dst[4] == 0x1234, "high byte becomes the high half");
}

static void test_be_to_native_full_frame(void)
{
    static uint8_t src[CAMERA_FRAME_BYTES];
    static uint16_t dst[CAMERA_FRAME_PIXELS];
    for (size_t i = 0; i < CAMERA_FRAME_PIXELS; ++i) {
        src[i * 2] = (uint8_t)((i * 7u + 3u) & 0xFFu);
        src[i * 2 + 1] = (uint8_t)((i * 13u + 5u) & 0xFFu);
    }
    camera_frame_be_to_native(src, dst, CAMERA_FRAME_PIXELS);
    int ok = 1;
    for (size_t i = 0; i < CAMERA_FRAME_PIXELS; ++i) {
        uint16_t expect = (uint16_t)(((uint16_t)src[i * 2] << 8) | src[i * 2 + 1]);
        if (dst[i] != expect) { ok = 0; break; }
    }
    check(ok, "full QVGA frame byte-swapped in order");
}

static void test_be_to_native_is_wire_identity(void)
{
    /* The camera mmap bytes are wire (big-endian) order and the panel blit
     * memcpys them as-is; the OLD preview path converted to native LE and
     * the blit byte-swapped back to BE. Invariant: converting to native LE
     * and back (the lcd_swap16 mirror) must reproduce the source bytes
     * exactly, i.e. the old path's net pixel value on the wire is identity.
     * This is the host proof that pushing the BE frame directly (no swap)
     * produces identical wire pixels. */
    static uint8_t src[CAMERA_FRAME_BYTES];
    static uint16_t native[CAMERA_FRAME_PIXELS];
    for (size_t i = 0; i < CAMERA_FRAME_PIXELS; ++i) {
        src[i * 2] = (uint8_t)((i * 31u + 17u) & 0xFFu);
        src[i * 2 + 1] = (uint8_t)((i * 59u + 23u) & 0xFFu);
    }
    camera_frame_be_to_native(src, native, CAMERA_FRAME_PIXELS);
    int ok = 1;
    for (size_t i = 0; i < CAMERA_FRAME_PIXELS; ++i) {
        uint16_t back = (uint16_t)((native[i] >> 8) | (native[i] << 8));
        if ((uint8_t)(back & 0xFFu) != src[i * 2] ||
            (uint8_t)(back >> 8) != src[i * 2 + 1]) {
            ok = 0;
            break;
        }
    }
    check(ok, "swap(be_to_native(bytes)) reproduces the wire bytes");
}

static void test_null_safe(void)
{
    uint8_t src[2] = {0, 0};
    uint16_t dst[1] = {0};
    camera_frame_be_to_native(NULL, dst, 1);
    camera_frame_be_to_native(src, NULL, 1);
    camera_frame_be_to_native(src, dst, 0);
    check(dst[0] == 0, "zero-pixel call writes nothing");
}

static void test_stats_known_colors(void)
{
    /* red F8 00, green 07 E0, blue 00 1F, white FF FF (RGB565 BE). */
    const uint8_t src[] = {0xF8, 0x00, 0x07, 0xE0, 0x00, 0x1F, 0xFF, 0xFF};
    camera_frame_stats_t s;
    camera_frame_stats(src, 4, &s);
    check(s.valid, "stats valid on 4 pixels");
    check(s.pixels == 4, "stats pixels == 4");
    check(s.lum_min == 28, "stats blue luma is the min (28)");
    check(s.lum_max == 255, "stats white luma is the max (255)");
    check(s.lum_sum == 76u + 149u + 28u + 255u, "stats luma sum matches");
}

static void test_stats_dark_vs_bright(void)
{
    /* A dark/grey preview: every pixel the same RGB565 grey 0x0841 (BT.601
     * luma ≈ 12) vs a full-white frame. */
    static uint8_t dark[CAMERA_FRAME_BYTES];
    static uint8_t bright[CAMERA_FRAME_BYTES];
    for (size_t i = 0; i < CAMERA_FRAME_PIXELS; ++i) {
        dark[i * 2] = 0x08;
        dark[i * 2 + 1] = 0x41;
        bright[i * 2] = 0xFF;
        bright[i * 2 + 1] = 0xFF;
    }
    camera_frame_stats_t d, b;
    camera_frame_stats(dark, CAMERA_FRAME_PIXELS, &d);
    camera_frame_stats(bright, CAMERA_FRAME_PIXELS, &b);
    check(d.valid && d.lum_max <= 16, "dark frame stays dark (max <= 16)");
    check(d.lum_min == d.lum_max, "dark frame is uniform");
    check(b.valid && b.lum_min == 255, "bright frame is all max luma");
    check(d.lum_max < b.lum_min, "dark max < bright min (usable separation)");
}

static void test_stats_null_safe(void)
{
    camera_frame_stats_t s;
    camera_frame_stats(NULL, 10, &s);
    check(!s.valid && s.pixels == 0, "NULL src -> invalid");
    camera_frame_stats(NULL, 0, &s);
    check(!s.valid, "0 pixels -> invalid");
    camera_frame_stats(NULL, 0, NULL); /* must not crash */
}

int main(void)
{
    printf("camera_frame host tests\n");
    test_frame_constants();
    test_be_to_native_known_colors();
    test_be_to_native_full_frame();
    test_be_to_native_is_wire_identity();
    test_null_safe();
    test_stats_known_colors();
    test_stats_dark_vs_bright();
    test_stats_null_safe();
    test_classify();
    if (failures == 0) {
        printf("PASS: all camera_frame tests\n");
        return 0;
    }
    printf("%d failure(s)\n", failures);
    return 1;
}
