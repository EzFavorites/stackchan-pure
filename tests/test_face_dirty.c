/*
 * Host-side test for the per-band dirty tracking (dirty-band blit).
 *
 * Verifies, against a real rendered face frame:
 *   - the first frame forces a full blit
 *   - a static frame (identical render) dirties nothing
 *   - a blink dirties only the eye bands
 *   - a palette switch dirties every band
 *   - a failed blit forces the next frame to a full blit
 *   - the tracked per-band spans match a brute-force pixel scan of the
 *     two rendered frames
 *   - the span / union helpers behave like the Rust DirtyBands unit tests
 */

#include "app_face.h"
#include "face_dirty.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W FACE_CANVAS_W
#define H FACE_CANVAS_H
#define BANDS FACE_DIRTY_BANDS
#define ROWS FACE_DIRTY_BAND_ROWS

static int g_failures;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                                 \
        }                                                                 \
    } while (0)

static void fail_line(int line, const char *what)
{
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, line, what);
    g_failures++;
}

static app_face_frame_t base_frame(void)
{
    app_face_frame_t f;
    memset(&f, 0, sizeof(f));
    f.emotion = "neutral";
    f.palette = "default";
    f.geometry = "default";
    f.battery_percent = 80;
    return f;
}

static app_face_frame_t blink_frame(void)
{
    app_face_frame_t f = base_frame();
    f.eye_closed = true;
    return f;
}

static app_face_frame_t dark_frame(void)
{
    app_face_frame_t f = base_frame();
    f.palette = "dark";
    return f;
}

static app_face_frame_t toast_frame(void)
{
    app_face_frame_t f = base_frame();
    f.toast = "hi";
    f.toast_level = "info";
    return f;
}

static void render_into(const app_face_frame_t *f, int64_t now_us, uint16_t *out)
{
    app_face_render_frame(f, out, now_us);
}

/* Brute-force reference: scan the two canvases and widen the band spans. */
static face_dirty_t brute_diff(const uint16_t *a, const uint16_t *b)
{
    face_dirty_t d;
    face_dirty_reset(&d);
    for (int y = 0; y < H; ++y) {
        int band = y / ROWS;
        int m0 = -1, m1 = 0;
        const uint16_t *ra = a + (size_t)y * W;
        const uint16_t *rb = b + (size_t)y * W;
        for (int x = 0; x < W; ++x) {
            if (ra[x] == rb[x]) continue;
            if (m0 < 0) m0 = x;
            m1 = x + 1;
        }
        if (m0 >= 0) {
            if (m0 < d.x0[band]) d.x0[band] = (uint16_t)m0;
            if (m1 > d.x1[band]) d.x1[band] = (uint16_t)m1;
        }
    }
    return d;
}

static void check_matches_true_diff(const char *name,
                                   const uint16_t *prev, const uint16_t *cur,
                                   const face_dirty_t *tracked, bool force_full)
{
    if (force_full) {
        CHECK(face_dirty_is_full(tracked));
        return;
    }
    face_dirty_t truth = brute_diff(prev, cur);
    for (int b = 0; b < BANDS; ++b) {
        bool t_empty = truth.x0[b] >= truth.x1[b];
        bool d_empty = tracked->x0[b] >= tracked->x1[b];
        if (t_empty != d_empty) {
            fail_line(__LINE__, name);
            return;
        }
        if (!t_empty &&
            (tracked->x0[b] < truth.x0[b] || tracked->x1[b] > truth.x1[b])) {
            fail_line(__LINE__, name);
            return;
        }
    }
}

/* --- the renderer-driven cases ---------------------------------------- */

static void test_renderer_first_frame_full(void)
{
    static uint16_t a[W * H];
    static uint16_t b[W * H];
    face_dirty_state_t ds;
    face_dirty_state_init(&ds);
    ds.prev = b;

    app_face_frame_t f = base_frame();
    render_into(&f, 0, a);
    /* Boot: no previous frame -> full blit. */
    face_dirty_state_invalidate(&ds);
    face_dirty_state_diff(&ds, a, true);
    CHECK(face_dirty_is_full(&ds.cur));
    CHECK(face_dirty_count(&ds.cur) == BANDS);
    CHECK(face_dirty_state_needs_full(&ds));
}

static void test_renderer_static_is_empty(void)
{
    static uint16_t a[W * H];
    static uint16_t b[W * H];
    face_dirty_state_t ds;
    face_dirty_state_init(&ds);
    ds.prev = b;
    ds.have_frame = true;

    app_face_frame_t f = base_frame();
    render_into(&f, 0, a);
    memcpy(b, a, sizeof(a));
    face_dirty_state_diff(&ds, a, false);
    CHECK(face_dirty_is_empty(&ds.cur));
    CHECK(face_dirty_count(&ds.cur) == 0);
    /* A static frame pushes nothing. */
    CHECK(!face_dirty_state_needs_full(&ds));
    check_matches_true_diff("static", b, a, &ds.cur, false);
}

static void test_renderer_blink_only_eye_bands(void)
{
    static uint16_t a[W * H];
    static uint16_t b[W * H];
    face_dirty_state_t ds;
    face_dirty_state_init(&ds);
    ds.prev = b;
    ds.have_frame = true;

    app_face_frame_t open = base_frame();
    render_into(&open, 0, a);
    memcpy(b, a, sizeof(a));
    face_dirty_state_commit(&ds, true);

    app_face_frame_t closed = blink_frame();
    render_into(&closed, 0, a);
    face_dirty_state_diff(&ds, a, false);

    int count = face_dirty_count(&ds.cur);
    CHECK(count > 0);
    CHECK(count < BANDS);
    /* No mouth/battery band (bands 20+) may be dirty. */
    for (int band = 0; band < BANDS; ++band) {
        if (ds.cur.x0[band] < ds.cur.x1[band]) {
            CHECK(band < 20);
        }
    }
    check_matches_true_diff("blink", b, a, &ds.cur, false);
}

static void test_renderer_palette_change_is_full(void)
{
    static uint16_t a[W * H];
    static uint16_t b[W * H];
    face_dirty_state_t ds;
    face_dirty_state_init(&ds);
    ds.prev = b;
    ds.have_frame = true;

    app_face_frame_t f1 = base_frame();
    render_into(&f1, 0, a);
    memcpy(b, a, sizeof(a));
    face_dirty_state_commit(&ds, true);

    app_face_frame_t f2 = dark_frame();
    render_into(&f2, 0, a);
    /* Palette switch: every band differs. */
    face_dirty_state_diff(&ds, a, false);
    CHECK(face_dirty_count(&ds.cur) == BANDS);
    check_matches_true_diff("palette", b, a, &ds.cur, false);
}

static void test_renderer_toast_marks_low_bands(void)
{
    static uint16_t a[W * H];
    static uint16_t b[W * H];
    face_dirty_state_t ds;
    face_dirty_state_init(&ds);
    ds.prev = b;
    ds.have_frame = true;

    app_face_frame_t f1 = base_frame();
    render_into(&f1, 0, a);
    memcpy(b, a, sizeof(a));
    face_dirty_state_commit(&ds, true);

    app_face_frame_t f2 = toast_frame();
    render_into(&f2, 0, a);
    face_dirty_state_diff(&ds, a, false);
    /* The toast sits at the bottom of the canvas. */
    bool bottom = false;
    for (int band = 24; band < BANDS; ++band) {
        if (ds.cur.x0[band] < ds.cur.x1[band]) bottom = true;
    }
    CHECK(bottom);
    CHECK(face_dirty_count(&ds.cur) < BANDS);
    check_matches_true_diff("toast", b, a, &ds.cur, false);
}

static void test_renderer_blit_failure_forces_full(void)
{
    static uint16_t a[W * H];
    static uint16_t b[W * H];
    face_dirty_state_t ds;
    face_dirty_state_init(&ds);
    ds.prev = b;
    ds.have_frame = true;

    app_face_frame_t f = base_frame();
    render_into(&f, 0, a);
    memcpy(b, a, sizeof(a));
    face_dirty_state_commit(&ds, true);

    /* A failed blit invalidates the LCD state: the next frame must be full. */
    face_dirty_state_commit(&ds, false);
    CHECK(face_dirty_state_needs_full(&ds));
    face_dirty_t spans;
    face_dirty_state_spans(&ds, &spans);
    CHECK(face_dirty_is_full(&spans));

    face_dirty_state_commit(&ds, true);
    CHECK(!face_dirty_state_needs_full(&ds));
}

static void test_renderer_camera_exit_forces_full(void)
{
    static uint16_t a[W * H];
    static uint16_t b[W * H];
    face_dirty_state_t ds;
    face_dirty_state_init(&ds);
    ds.prev = b;
    ds.have_frame = true;

    app_face_frame_t f = base_frame();
    render_into(&f, 0, a);
    memcpy(b, a, sizeof(a));
    face_dirty_state_commit(&ds, true);

    /* Camera preview overwrote the LCD: force a full blit on the next frame. */
    face_dirty_state_invalidate(&ds);
    CHECK(face_dirty_state_needs_full(&ds));
    CHECK(ds.force_full);
    face_dirty_t spans;
    face_dirty_state_spans(&ds, &spans);
    CHECK(face_dirty_is_full(&spans));
    face_dirty_state_commit(&ds, true);
    CHECK(!face_dirty_state_needs_full(&ds));
}

/* --- DirtyBands-style helper tests (mirrors the Rust unit tests) ------- */

static void test_span_and_rect(void)
{
    face_dirty_t d;
    face_dirty_reset(&d);
    CHECK(face_dirty_is_empty(&d));

    /* Rows 19..41 with x in (30,70) -> bands 2..5 (8-row bands). */
    face_dirty_mark_rect(&d, 30, 19, 40, 23);
    CHECK(d.x0[2] == 30 && d.x1[2] == 70);
    CHECK(d.x0[3] == 30 && d.x1[3] == 70);
    CHECK(d.x0[4] == 30 && d.x1[4] == 70);
    CHECK(d.x0[5] == 30 && d.x1[5] == 70);
    CHECK(d.x0[1] >= d.x1[1]);
    CHECK(d.x0[6] >= d.x1[6]);

    /* Span widening: a narrower run in the same band does not shrink it. */
    face_dirty_mark_span(&d, 40, 50, 20);
    CHECK(d.x0[2] == 30 && d.x1[2] == 70);
    /* A wider run widens it. */
    face_dirty_mark_span(&d, 10, 90, 30);
    CHECK(d.x0[3] == 10 && d.x1[3] == 90);
}

static void test_span_clipping(void)
{
    face_dirty_t d;
    face_dirty_reset(&d);
    face_dirty_mark_span(&d, -20, 20, 0);
    CHECK(d.x0[0] == 0 && d.x1[0] == 20);
    face_dirty_reset(&d);
    face_dirty_mark_span(&d, W, W + 20, 0);
    CHECK(face_dirty_is_empty(&d));
    face_dirty_reset(&d);
    face_dirty_mark_span(&d, 0, W, H);
    CHECK(face_dirty_is_empty(&d)); /* row out of canvas */
    face_dirty_reset(&d);
    face_dirty_mark_span(&d, 0, 0, 5);
    CHECK(face_dirty_is_empty(&d));
}

static void test_mark_rect_edges(void)
{
    face_dirty_t d;
    face_dirty_reset(&d);
    face_dirty_mark_rect(&d, -5, -5, 330, 250);
    CHECK(face_dirty_is_full(&d));
    CHECK(face_dirty_count(&d) == BANDS);

    face_dirty_reset(&d);
    face_dirty_mark_rect(&d, 0, 0, 0, 20);
    CHECK(face_dirty_is_empty(&d));
    face_dirty_mark_rect(&d, 0, 0, 20, 0);
    CHECK(face_dirty_is_empty(&d));
}

static void test_union_independent_bands(void)
{
    face_dirty_t a, b, out;
    face_dirty_reset(&a);
    face_dirty_reset(&b);
    face_dirty_mark_span(&a, 10, 40, 8);
    face_dirty_mark_span(&b, 100, 200, 160);
    face_dirty_union(&out, &a, &b);
    CHECK(out.x0[1] == 10 && out.x1[1] == 40);
    CHECK(out.x0[20] == 100 && out.x1[20] == 200);
    CHECK(out.x0[2] >= out.x1[2]);
    /* Sparse bands do not widen to the bounding box. */
    CHECK(out.x0[11] >= out.x1[11]);
}

static void test_count_and_band(void)
{
    face_dirty_t d;
    face_dirty_reset(&d);
    face_dirty_mark_span(&d, 5, 6, 0);
    face_dirty_mark_span(&d, 5, 7, 9);
    CHECK(face_dirty_count(&d) == 2);
    uint16_t x0, x1;
    CHECK(face_dirty_band(&d, 0, &x0, &x1) && x0 == 5 && x1 == 6);
    CHECK(face_dirty_band(&d, 1, &x0, &x1) && x0 == 5 && x1 == 7);
    CHECK(!face_dirty_band(&d, 2, &x0, &x1));
    CHECK(!face_dirty_band(&d, -1, &x0, &x1));
    CHECK(!face_dirty_band(&d, BANDS, &x0, &x1));
    CHECK(!face_dirty_band(&d, BANDS - 1, &x0, &x1));
}

int main(void)
{
    test_span_and_rect();
    test_span_clipping();
    test_mark_rect_edges();
    test_union_independent_bands();
    test_count_and_band();

    test_renderer_first_frame_full();
    test_renderer_static_is_empty();
    test_renderer_blink_only_eye_bands();
    test_renderer_palette_change_is_full();
    test_renderer_toast_marks_low_bands();
    test_renderer_blit_failure_forces_full();
    test_renderer_camera_exit_forces_full();

    if (g_failures == 0) {
        printf("face_dirty: all tests passed\n");
        return 0;
    }
    fprintf(stderr, "face_dirty: %d failures\n", g_failures);
    return 1;
}
