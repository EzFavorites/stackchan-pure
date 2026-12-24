#include "face_dirty.h"

#include <string.h>

/*
 * Pixel-exact per-band dirty tracking.
 *
 * The render task renders the full canvas (clear + all elements, exactly as
 * the plain renderer does), then calls `face_dirty_state_diff` to compare
 * the canvas with the previous frame. Because the diff is computed on the
 * rendered result, it is exact: a static frame marks nothing, a blink marks
 * only the eye bands, a cleared element's region marks the erased pixels,
 * and a palette change marks every band. The previous frame is held in a
 * shadow buffer owned by the caller (heap, not internal DRAM static).
 */

void face_dirty_reset(face_dirty_t *d)
{
    memset(d->x0, 0, sizeof(d->x0));
    memset(d->x1, 0, sizeof(d->x1));
}

bool face_dirty_is_empty(const face_dirty_t *d)
{
    for (int i = 0; i < FACE_DIRTY_BANDS; ++i) {
        if (d->x0[i] < d->x1[i]) return false;
    }
    return true;
}

bool face_dirty_is_full(const face_dirty_t *d)
{
    for (int i = 0; i < FACE_DIRTY_BANDS; ++i) {
        if (d->x0[i] != 0 || d->x1[i] != FACE_DIRTY_CANVAS_W) return false;
    }
    return true;
}

int face_dirty_count(const face_dirty_t *d)
{
    int n = 0;
    for (int i = 0; i < FACE_DIRTY_BANDS; ++i) {
        if (d->x0[i] < d->x1[i]) ++n;
    }
    return n;
}

bool face_dirty_band(const face_dirty_t *d, int band, uint16_t *x0, uint16_t *x1)
{
    if (band < 0 || band >= FACE_DIRTY_BANDS) return false;
    if (d->x0[band] >= d->x1[band]) return false;
    if (x0 != NULL) *x0 = d->x0[band];
    if (x1 != NULL) *x1 = d->x1[band];
    return true;
}

void face_dirty_mark_span(face_dirty_t *d, int x0, int x1, int y)
{
    if (x0 >= x1) return;
    if (x1 <= 0 || x0 >= FACE_DIRTY_CANVAS_W) return;
    if (x0 < 0) x0 = 0;
    if (x1 > FACE_DIRTY_CANVAS_W) x1 = FACE_DIRTY_CANVAS_W;
    if (y < 0 || y >= FACE_DIRTY_CANVAS_H) return;
    int band = y / FACE_DIRTY_BAND_ROWS;
    if (d->x0[band] >= d->x1[band]) {
        d->x0[band] = (uint16_t)x0;
        d->x1[band] = (uint16_t)x1;
    } else {
        if (x0 < d->x0[band]) d->x0[band] = (uint16_t)x0;
        if (x1 > d->x1[band]) d->x1[band] = (uint16_t)x1;
    }
}

void face_dirty_mark_rect(face_dirty_t *d, int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) return;
    int x0 = x < 0 ? 0 : x;
    int x1 = x + w > FACE_DIRTY_CANVAS_W ? FACE_DIRTY_CANVAS_W : x + w;
    int y0 = y < 0 ? 0 : y;
    int y1 = y + h > FACE_DIRTY_CANVAS_H ? FACE_DIRTY_CANVAS_H : y + h;
    if (x0 >= x1 || y0 >= y1) return;
    int first = y0 / FACE_DIRTY_BAND_ROWS;
    int last = (y1 - 1) / FACE_DIRTY_BAND_ROWS;
    for (int band = first; band <= last; ++band) {
        if (d->x0[band] >= d->x1[band]) {
            d->x0[band] = (uint16_t)x0;
            d->x1[band] = (uint16_t)x1;
        } else {
            if (x0 < d->x0[band]) d->x0[band] = (uint16_t)x0;
            if (x1 > d->x1[band]) d->x1[band] = (uint16_t)x1;
        }
    }
}

void face_dirty_mark_full(face_dirty_t *d)
{
    for (int i = 0; i < FACE_DIRTY_BANDS; ++i) {
        d->x0[i] = 0;
        d->x1[i] = FACE_DIRTY_CANVAS_W;
    }
}

void face_dirty_union(face_dirty_t *out, const face_dirty_t *a, const face_dirty_t *b)
{
    for (int i = 0; i < FACE_DIRTY_BANDS; ++i) {
        bool a_empty = a->x0[i] >= a->x1[i];
        bool b_empty = b->x0[i] >= b->x1[i];
        if (a_empty) {
            out->x0[i] = b->x0[i];
            out->x1[i] = b->x1[i];
        } else if (b_empty) {
            out->x0[i] = a->x0[i];
            out->x1[i] = a->x1[i];
        } else {
            out->x0[i] = a->x0[i] < b->x0[i] ? a->x0[i] : b->x0[i];
            out->x1[i] = a->x1[i] > b->x1[i] ? a->x1[i] : b->x1[i];
        }
    }
}

/* --- blit-decision state machine ------------------------------------ */

void face_dirty_state_init(face_dirty_state_t *st)
{
    memset(st, 0, sizeof(*st));
}

void face_dirty_state_diff(face_dirty_state_t *st, const uint16_t *canvas,
                           bool force_full)
{
    face_dirty_reset(&st->cur);
    if (force_full || st->prev == NULL) {
        face_dirty_mark_full(&st->cur);
        return;
    }
    const uint16_t *prev = st->prev;
    const int w = FACE_DIRTY_CANVAS_W;
    for (int y = 0; y < FACE_DIRTY_CANVAS_H; ++y) {
        const uint16_t *r0 = prev + (size_t)y * (size_t)w;
        const uint16_t *r1 = canvas + (size_t)y * (size_t)w;
        int band = y / FACE_DIRTY_BAND_ROWS;
        int m0 = -1, m1 = 0;
        for (int x = 0; x < w; ++x) {
            if (r0[x] == r1[x]) continue;
            if (m0 < 0) m0 = x;
            m1 = x + 1;
        }
        if (m0 >= 0) {
            if (m0 < st->cur.x0[band]) st->cur.x0[band] = (uint16_t)m0;
            if (m1 > st->cur.x1[band]) st->cur.x1[band] = (uint16_t)m1;
        }
    }
}


void face_dirty_state_invalidate(face_dirty_state_t *st)
{
    st->have_frame = false;
    st->force_full = true;
}

bool face_dirty_state_needs_full(const face_dirty_state_t *st)
{
    return st->force_full || !st->have_frame;
}

void face_dirty_state_spans(const face_dirty_state_t *st, face_dirty_t *out)
{
    if (face_dirty_state_needs_full(st)) {
        face_dirty_mark_full(out);
        return;
    }
    *out = st->cur;
}

void face_dirty_state_commit(face_dirty_state_t *st, bool blit_ok)
{
    if (blit_ok) {
        st->have_frame = true;
        st->force_full = false;
    } else {
        st->have_frame = false;
        st->force_full = true;
    }
}
