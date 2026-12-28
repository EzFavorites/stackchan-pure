#include "camera_follow.h"
#include "camera_frame.h"
#include "camera_pace.h"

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

static void test_pace_first_frame_due(void)
{
    /* No slot recorded yet: the very first frame is always processed and
     * records the schedule at `now`. */
    camera_pace_t p = camera_frame_pace(1234, CAMERA_PACE_NO_SLOT,
                                        CAMERA_PACE_MIN_INTERVAL_MS, false);
    check(p.process, "pace: first frame (no slot) is processed");
    check(p.slot == 1234, "pace: first frame records slot at now");
}

static void test_pace_in_window_skip(void)
{
    /* now - slot < interval: the frame is not due and must not move the
     * schedule. */
    camera_pace_t p = camera_frame_pace(100, 50, 67, false);
    check(!p.process, "pace: in-window frame is skipped");
    check(p.slot == 50, "pace: skipped frame leaves the slot untouched");
}

static void test_pace_at_window_process(void)
{
    /* now - slot == interval: due. Slot advances by exactly one interval. */
    camera_pace_t p = camera_frame_pace(117, 50, 67, false);
    check(p.process, "pace: at-window frame is processed");
    check(p.slot == 117, "pace: at-window slot = slot + interval (117)");
}

static void test_pace_force_consumes_slot(void)
{
    /* A pending capture forces the frame through, and it still consumes a
     * slot (so the ~15 FPS cap holds around captures). */
    camera_pace_t p = camera_frame_pace(60, 50, 67, true);
    check(p.process, "pace: forced (capture) frame is processed in-window");
    check(p.slot == 117, "pace: forced frame still advances the slot");
}

static void test_pace_resync_no_burst(void)
{
    /* Stream stopped for 5000 ms after a slot at 67: a restarted frame at
     * 5000 is processed but the slot resyncs to now, not to 67+67, so the
     * next arrivals follow the normal schedule instead of bursting at full
     * sensor rate. */
    camera_pace_t p = camera_frame_pace(5000, 67, 67, false);
    check(p.process, "pace: long-gap frame is processed");
    check(p.slot == 5000, "pace: long gap resyncs slot to now (no credit)");
    camera_pace_t q = camera_frame_pace(5050, p.slot, 67, false);
    check(!q.process, "pace: frame 50 ms after resync is skipped");
}

static void test_pace_wraparound(void)
{
    /* uint32 millisecond rollover: slot just before the wrap, now just
     * after. elapsed = (uint32)(0x10 - 0xFFFFFFF0) = 0x20 = 32 < 67 -> not
     * due. The naive signed comparison would misread this. */
    camera_pace_t p = camera_frame_pace(0x00000010u, 0xFFFFFFF0u, 67, false);
    check(!p.process, "pace: wrap in-window is skipped");
    check(p.slot == 0xFFFFFFF0u, "pace: wrap skip leaves slot");

    /* Same wrap but a wider gap: elapsed = 0x60 = 96 >= 67 -> due, and the
     * slot advances past the wrap correctly. */
    camera_pace_t q = camera_frame_pace(0x00000040u, 0xFFFFFFF0u, 67, false);
    check(q.process, "pace: wrap past-interval is processed");
    check(q.slot == 0x00000033u, "pace: wrap slot advances past rollover");
}

static void test_pace_steady_state_15fps(void)
{
    /* Simulate the real 20 FPS sensor (50 ms arrivals) for 1000 ms with the
     * 67 ms interval and count processed frames. The algorithm's purpose is
     * exactly 15 per second (746/1000 over a full window; 15 per any whole
     * second from steady state). */
    uint32_t slot = CAMERA_PACE_NO_SLOT;
    unsigned processed = 0;
    for (uint32_t t = 0; t < 1000; t += 50) {
        camera_pace_t p = camera_frame_pace(t, slot,
                                            CAMERA_PACE_MIN_INTERVAL_MS, false);
        slot = p.slot;
        if (p.process) processed++;
    }
    check(processed == 15u, "pace: 15 processed frames per 1000 ms");

    /* Long run (50 s of 20 FPS arrivals): 746 processed out of 1000, mean
     * interval ~67.0 ms. Gaps are not a strict >= 67 ms spacing (they
     * alternate 50 ms and 100 ms), which is the documented schedule
     * behaviour. */
    slot = CAMERA_PACE_NO_SLOT;
    processed = 0;
    uint32_t first = 0, last = 0;
    for (uint32_t i = 0; i < 1000u; ++i) {
        uint32_t t = 50u * i;
        camera_pace_t p = camera_frame_pace(t, slot,
                                            CAMERA_PACE_MIN_INTERVAL_MS, false);
        slot = p.slot;
        if (!p.process) continue;
        if (processed == 0) first = t;
        last = t;
        processed++;
    }
    check(processed == 746u, "pace: 746 of 1000 arrivals processed (15 FPS)");
    /* Mean interval: span / (processed - 1) ≈ 67.0 ms; assert the
     * 66.9..67.2 ms band so a schedule that drifted to 10 FPS (100 ms) or
     * 20 FPS (50 ms) fails. */
    double mean_ms = (double)(last - first) / (double)(processed - 1u);
    check(mean_ms >= 66.9 && mean_ms <= 67.2,
          "pace: mean processed interval ~67.0 ms");
}

static void test_follow_edge_hold_release(void)
{
    /* 07b45e2: the tracking-hold release must fire on the tracking -> off
     * edge regardless of the servo_enabled gate deeper in app_head. The
     * pure edge detector is the host-testable proof. */
    bool prev = true;
    check(camera_follow_edge(false, &prev) == CAMERA_FOLLOW_RELEASE,
          "follow: true -> false releases the hold");
    check(prev == false, "follow: prev records the new state (false)");
    check(camera_follow_edge(false, &prev) == CAMERA_FOLLOW_NONE,
          "follow: false -> false does nothing");
    check(camera_follow_edge(true, &prev) == CAMERA_FOLLOW_RESYNC,
          "follow: false -> true resyncs the step cadence");
    check(prev == true, "follow: prev records the new state (true)");
    check(camera_follow_edge(true, &prev) == CAMERA_FOLLOW_NONE,
          "follow: true -> true does nothing");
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
    test_pace_first_frame_due();
    test_pace_in_window_skip();
    test_pace_at_window_process();
    test_pace_force_consumes_slot();
    test_pace_resync_no_burst();
    test_pace_wraparound();
    test_pace_steady_state_15fps();
    test_follow_edge_hold_release();
    if (failures == 0) {
        printf("PASS: all camera_frame tests\n");
        return 0;
    }
    printf("%d failure(s)\n", failures);
    return 1;
}
