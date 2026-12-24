#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Per-band horizontal blit-band dirty tracking for the 320x240 LCD canvas.
 *
 * The render task blits the framebuffer to the LCD in horizontal bands (8
 * rows, 30 bands — the C-side band geometry; the Rust reference uses 20
 * rows / 12 bands, but the 8-row geometry already established by
 * bsp_display wins). Tracking dirtiness at the same band granularity — one
 * half-open x-span per band — lets the blit skip bands that contain no
 * changed pixels, even when changed regions sit in distant parts of the
 * canvas (e.g. eyes near the top and a mouth near the bottom, whose single
 * bounding box would cover almost the whole face).
 *
 * The C renderer repaints the canvas background before every frame, so a
 * tracker that records write activity would mark every element region on
 * every frame. Instead the freshly rendered canvas is compared with the
 * previous frame's contents: `cur` then holds exactly the pixels that
 * differ, so a static frame marks nothing and a blink marks only the eye
 * bands. The comparison needs one shadow copy of the frame; the render
 * task owns it.
 *
 * `face_dirty_t` / `face_dirty_state_t` are pure integer data with no HAL
 * dependencies, so the firmware render task and the host tests share the
 * same logic.
 */

#define FACE_DIRTY_CANVAS_W 320
#define FACE_DIRTY_CANVAS_H 240
#define FACE_DIRTY_BAND_ROWS 8
#define FACE_DIRTY_BANDS 30

/*
 * Per-band dirty x-spans. `x0[i]`/`x1[i]` form the half-open span
 * `[x0[i], x1[i])` for band `i`; a band is clean when `x0[i] >= x1[i]`.
 * Parallel arrays (not a struct array) so the spans can be passed straight
 * to `bsp_display_blit_bands`.
 */
typedef struct {
    uint16_t x0[FACE_DIRTY_BANDS];
    uint16_t x1[FACE_DIRTY_BANDS];
} face_dirty_t;

/*
 * Frame-to-frame blit decision state for one render task. The render task
 * renders one frame, calls `face_dirty_state_diff` to record it, reads
 * `needs_full` / `spans` to choose the blit target, then `commit` with the
 * outcome. `prev` is the shadow copy of the previous frame's pixels; NULL
 * forces a full blit.
 */
typedef struct {
    face_dirty_t cur;  /* marks of this frame's diff */
    uint16_t *prev;    /* previous frame's pixels, or NULL */
    bool have_frame;   /* one successful blit (LCD == buffer) */
    bool force_full;   /* next frame must blit full-frame */
} face_dirty_state_t;

/* Reset every band span to empty. */
void face_dirty_reset(face_dirty_t *d);

/* True when no band is dirty. */
bool face_dirty_is_empty(const face_dirty_t *d);

/* True when every band is the full canvas width. */
bool face_dirty_is_full(const face_dirty_t *d);

/* Number of bands with a non-empty span. */
int face_dirty_count(const face_dirty_t *d);

/* Span of `band` as a half-open `(x0, x1)` pair, or false when clean/out of
 * range. */
bool face_dirty_band(const face_dirty_t *d, int band, uint16_t *x0, uint16_t *x1);

/* Widen the band containing row `y` to include the clipped `[x0, x1)`. */
void face_dirty_mark_span(face_dirty_t *d, int x0, int x1, int y);

/* Record a rectangle as dirty, clipping it to the canvas. Every band
 * overlapping the rectangle's y-range widens its x-span to cover the
 * rectangle's clipped x-range. */
void face_dirty_mark_rect(face_dirty_t *d, int x, int y, int w, int h);

/* Mark every band as full-width. */
void face_dirty_mark_full(face_dirty_t *d);

/* Per-band union of two dirty sets (`out` may alias `a` or `b`). */
void face_dirty_union(face_dirty_t *out, const face_dirty_t *a, const face_dirty_t *b);

/* --- blit-decision state machine ------------------------------------ */

void face_dirty_state_init(face_dirty_state_t *st);

/* Diff the freshly rendered canvas against the previous frame's contents
 * (stored in `prev`), widening `cur` over every changed pixel. `force_full`
 * records a full-frame change (boot, palette change, camera exit, previous
 * blit failure) so the caller blits all 30 bands. The caller copies the
 * canvas into `prev` afterwards to install it as the next reference. */
void face_dirty_state_diff(face_dirty_state_t *st, const uint16_t *canvas,
                           bool force_full);

/* External writer took over the LCD (camera preview) or the previous blit
 * failed: the LCD no longer matches the buffer, so the next frame must
 * blit full-frame. */
void face_dirty_state_invalidate(face_dirty_state_t *st);

/* True when this frame must be blitted full-frame (boot / camera exit /
 * previous blit failure). */
bool face_dirty_state_needs_full(const face_dirty_state_t *st);

/* Spans to blit: full-frame -> all full-width; else this frame's `cur`. */
void face_dirty_state_spans(const face_dirty_state_t *st, face_dirty_t *out);

/* Record the blit outcome: success -> the LCD matches the buffer; failure ->
 * the LCD state is unknown, so the next frame forces a full blit. */
void face_dirty_state_commit(face_dirty_state_t *st, bool blit_ok);

#ifdef __cplusplus
}
#endif
