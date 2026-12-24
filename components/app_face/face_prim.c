#include "face_prim.h"
#include "face_font10x20.h"

#include <stddef.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Canvas primitives                                                    */
/* ------------------------------------------------------------------ */
static void put_run(face_canvas_t *c, int x0, int x1, int y, uint16_t color)
{
    if (y < 0 || y >= c->height) return;
    if (x0 < 0) x0 = 0;
    if (x1 > c->width) x1 = c->width;
    uint16_t *row = c->pixels + (size_t)y * (size_t)c->width;
    for (int x = x0; x < x1; ++x) row[x] = color;
}

void fp_fill_rect(face_canvas_t *c, int x, int y, int w, int h, uint16_t color)
{
    if (w <= 0 || h <= 0) return;
    int x0 = x < 0 ? 0 : x;
    int x1 = x + w > c->width ? c->width : x + w;
    int y0 = y < 0 ? 0 : y;
    int y1 = y + h > c->height ? c->height : y + h;
    for (int yy = y0; yy < y1; ++yy) put_run(c, x0, x1, yy, color);
}

/* Rectangle::into_styled(stroke(color, width)) (Center alignment). */
void fp_stroke_rect(face_canvas_t *c, int x, int y, int w, int h,
                        int stroke_w, uint16_t color)
{
    if (w <= 0 || h <= 0 || stroke_w <= 0) return;
    int outside = stroke_w / 2;
    int inside = (stroke_w + 1) / 2;
    int sx = x - outside, sy = y - outside;
    int sw = w + 2 * outside, sh = h + 2 * outside;
    int top_h = stroke_w < sh / 2 ? stroke_w : sh / 2;
    fp_fill_rect(c, sx, sy, sw, top_h, color);
    int bottom_w = stroke_w < (sh - top_h) ? stroke_w : (sh - top_h);
    fp_fill_rect(c, sx, sy + (sh - bottom_w), sw, bottom_w, color);
    int fill_h = h - 2 * inside;
    if (fill_h > 0) {
        int lw = (stroke_w * 2 < sw + 1 ? stroke_w * 2 : sw + 1) / 2;
        int fx = sx;
        int fy = sy + top_h;
        fp_fill_rect(c, fx, fy, lw, fill_h, color);
        fp_fill_rect(c, fx + (sw - lw), fy, lw, fill_h, color);
    }
}

/* EllipseContains::new(size) + contains(point relative to centre*2). */
typedef struct {
    int64_t a, b, threshold;
} ellipse_contains_t;

static ellipse_contains_t ellipse_contains_new(int w, int h)
{
    ellipse_contains_t e;
    e.a = (int64_t)w * w;
    e.b = (int64_t)h * h;
    if (w == h) {
        uint32_t d = (uint32_t)w;
        uint32_t t = d <= 4 ? d * d - d / 2 : d * d;
        e.threshold = t;
    } else {
        e.threshold = e.b * e.a;
    }
    return e;
}

static bool ellipse_contains(const ellipse_contains_t *e, int x, int y)
{
    int64_t xx = (int64_t)x * x;
    int64_t yy = (int64_t)y * y;
    if (e->a == e->b) return xx + yy < e->threshold;
    return e->b * xx + e->a * yy < e->threshold;
}

/* Ellipse::points() fill. Top-left + size, matching embedded-graphics. */
void fp_fill_ellipse(face_canvas_t *c, int top_left_x, int top_left_y, int w, int h,
                         uint16_t color)
{
    if (w <= 0 || h <= 0) return;
    ellipse_contains_t ec = ellipse_contains_new(w, h);
    int c2x = (2 * top_left_x) + (w - 1);
    int c2y = (2 * top_left_y) + (h - 1);
    int col_start = top_left_x, col_end = top_left_x + w;
    for (int y = top_left_y; y < top_left_y + h; ++y) {
        int scaled_y = 2 * y - c2y;
        int first = 0;
        int found = 0;
        for (int x = col_start; x < col_end; ++x) {
            if (ellipse_contains(&ec, 2 * x - c2x, scaled_y)) {
                first = x;
                found = 1;
                break;
            }
        }
        if (!found) continue;
        int end = col_end - (first - col_start);
        put_run(c, first, end, y, color);
    }
}

void fp_fill_circle(face_canvas_t *c, int top_left_x, int top_left_y, int d, uint16_t color)
{
    fp_fill_ellipse(c, top_left_x, top_left_y, d, d, color);
}

/* Circle { top_left, diameter }.offset(offset) */
static void circle_offset(int x, int y, int d, int offset, int *ox, int *oy, int *od)
{
    int nd;
    if (offset >= 0) nd = d + 2 * offset;
    else nd = d - 2 * (-offset);
    if (nd < 0) nd = 0;
    int cx = x + (d > 0 ? (d - 1) / 2 : 0);
    int cy = y + (d > 0 ? (d - 1) / 2 : 0);
    int off = nd > 0 ? (nd - 1) / 2 : 0;
    *ox = cx - off;
    *oy = cy - off;
    *od = nd;
}

/* Circle::into_styled(stroke(color, stroke_w)) (Center alignment, no fill). */
void fp_circle_stroke(face_canvas_t *c, int x, int y, int d, int stroke_w, uint16_t color)
{
    if (d <= 0 || stroke_w <= 0) return;
    int outside = stroke_w / 2;
    int inside = (stroke_w + 1) / 2;
    int sx, sy, sd, fx, fy, fd;
    circle_offset(x, y, d, outside, &sx, &sy, &sd);
    circle_offset(x, y, d, -inside, &fx, &fy, &fd);
    (void)fx;
    (void)fy;
    if (sd <= 0) return;

    ellipse_contains_t outer = ellipse_contains_new(sd, sd);
    ellipse_contains_t inner = ellipse_contains_new(fd, fd);
    int c2x = 2 * sx + (sd - 1);
    int c2y = 2 * sy + (sd - 1);
    int col_start = sx, col_end = sx + sd;

    for (int yy = sy; yy < sy + sd; ++yy) {
        int scaled_y = 2 * yy - c2y;
        int first = 0, found = 0;
        for (int xx = col_start; xx < col_end; ++xx) {
            int dx = 2 * xx - c2x;
            if (ellipse_contains(&outer, dx, scaled_y)) {
                first = xx;
                found = 1;
                break;
            }
        }
        if (!found) continue;
        int end = col_end - (first - col_start);

        int fill_start = 0, has_fill = 0;
        if (fd > 0) {
            for (int xx = first; xx < end; ++xx) {
                int dx = 2 * xx - c2x;
                if (ellipse_contains(&inner, dx, scaled_y)) {
                    fill_start = xx;
                    has_fill = 1;
                    break;
                }
            }
        }
        if (!has_fill) {
            put_run(c, first, end, yy, color);
        } else {
            int fill_end = end - (fill_start - first);
            put_run(c, first, fill_start, yy, color);
            put_run(c, fill_end, end, yy, color);
        }
    }
}

/* ------------------------------------------------------------------ */
/* RoundedRectangle fill (embedded-graphics scanline rules)             */
/* ------------------------------------------------------------------ */
typedef struct {
    int rx, ry;
} radius_t;

typedef struct {
    int x, y, w, h; /* bounding box */
    int c2x, c2y;   /* centre * 2 */
    ellipse_contains_t ec;
} quadrant_t;

typedef struct {
    int rx0, ry0, rx1, ry1; /* rect rows/cols */
    int sl_start, sl_end;
    int sr_start, sr_end;
    quadrant_t tl, tr, bl, br;
} rr_contains_t;

static void quadrant_init(quadrant_t *q, int box_x, int box_y, radius_t r,
                          int centre_2x_x, int centre_2x_y)
{
    q->x = box_x;
    q->y = box_y;
    q->w = r.rx;
    q->h = r.ry;
    q->c2x = centre_2x_x;
    q->c2y = centre_2x_y;
    q->ec = ellipse_contains_new(r.rx * 2, r.ry * 2);
}

static bool quadrant_contains(const quadrant_t *q, int px, int py)
{
    return ellipse_contains(&q->ec, 2 * px - q->c2x, 2 * py - q->c2y);
}

static int32_t sat_sub_u32(int32_t a, int32_t b)
{
    return a > b ? a - b : 0;
}

static void rr_init(rr_contains_t *r, int x, int y, int w, int h, int rx, int ry)
{
    /* CornerRadii::confine with all four corners equal. */
    radius_t c = {rx, ry};
    int32_t overlap = 0, size = 0, corner_size = 0;
    int32_t top = c.rx + c.rx;
    int32_t right = c.ry + c.ry;
    int32_t bottom = c.rx + c.rx;
    int32_t left = c.ry + c.ry;
    int32_t o = sat_sub_u32(top, w);
    if (o > overlap) { size = w; corner_size = top; overlap = o; }
    o = sat_sub_u32(right, h);
    if (o > overlap) { size = h; corner_size = right; overlap = o; }
    o = sat_sub_u32(bottom, w);
    if (o > overlap) { size = w; corner_size = bottom; overlap = o; }
    o = sat_sub_u32(left, h);
    if (o > overlap) { size = h; corner_size = left; overlap = o; }
    if (overlap > 0 && corner_size > 0) {
        c.rx = (int)((int32_t)c.rx * size / corner_size);
        c.ry = (int)((int32_t)c.ry * size / corner_size);
    }

    r->rx0 = x;
    r->ry0 = y;
    r->rx1 = x + w;
    r->ry1 = y + h;

    /* TL: top_left = (x,y), ellipse_top_left = (x,y) */
    quadrant_init(&r->tl, x, y, c, 2 * x + 2 * c.rx - 1, 2 * y + 2 * c.ry - 1);
    /* TR: box top_left = (x+w-rx, y), ellipse_top_left = (x+w-2rx, y) */
    quadrant_init(&r->tr, x + w - c.rx, y, c,
                  2 * x + 2 * w - 2 * c.rx - 1, 2 * y + 2 * c.ry - 1);
    /* BL: box top_left = (x, y+h-ry), ellipse_top_left = (x, y+h-2ry) */
    quadrant_init(&r->bl, x, y + h - c.ry, c,
                  2 * x + 2 * c.rx - 1, 2 * y + 2 * h - 2 * c.ry - 1);
    /* BR: box top_left = (x+w-rx, y+h-ry), ellipse_top_left = (x+w-2rx, y+h-2ry) */
    quadrant_init(&r->br, x + w - c.rx, y + h - c.ry, c,
                  2 * x + 2 * w - 2 * c.rx - 1, 2 * y + 2 * h - 2 * c.ry - 1);

    r->sl_start = y + r->tl.h;
    r->sl_end = y + h - r->bl.h;
    r->sr_start = y + r->tr.h;
    r->sr_end = y + h - r->br.h;
}

static bool rr_contains(const rr_contains_t *r, int x, int y)
{
    if (!(y >= r->ry0 && y < r->ry1 && x >= r->rx0 && x < r->rx1)) return false;
    if (y < r->sl_start && x < r->tl.x + r->tl.w) return quadrant_contains(&r->tl, x, y);
    if (y < r->sr_start && x >= r->tr.x) return quadrant_contains(&r->tr, x, y);
    if (y >= r->sl_end && x < r->bl.x + r->bl.w) return quadrant_contains(&r->bl, x, y);
    if (y >= r->sr_end && x >= r->br.x) return quadrant_contains(&r->br, x, y);
    return true;
}

void fp_fill_rounded_rect(face_canvas_t *c, int x, int y, int w, int h,
                              int corner_x, int corner_y, uint16_t color)
{
    if (w <= 0 || h <= 0) return;
    rr_contains_t rr;
    rr_init(&rr, x, y, w, h, corner_x, corner_y);
    int col_start = x, col_end = x + w;
    for (int yy = y; yy < y + h; ++yy) {
        int x_start = col_start;
        int x_end = col_end;
        int found = 0;
        for (int xx = col_start; xx < col_end; ++xx) {
            if (rr_contains(&rr, xx, yy)) { x_start = xx; found = 1; break; }
        }
        if (!found) continue;
        for (int xx = col_end - 1; xx >= x_start; --xx) {
            if (rr_contains(&rr, xx, yy)) { x_end = xx + 1; break; }
        }
        put_run(c, x_start, x_end, yy, color);
    }
}

/* ------------------------------------------------------------------ */
/* Triangle fill (no stroke)                                            */
/* ------------------------------------------------------------------ */
static int area_doubled(int x1, int y1, int x2, int y2, int x3, int y3)
{
    return -y2 * x3 + y1 * (x3 - x2) + x1 * (y2 - y3) + x2 * y3;
}

typedef struct {
    int x, y;
} ipoint_t;

static void sort_two_yx(ipoint_t *a, ipoint_t *b)
{
    if (b->y < a->y || (b->y == a->y && b->x < a->x)) {
        ipoint_t t = *a;
        *a = *b;
        *b = t;
    }
}

static void sort_yx(ipoint_t v[3])
{
    sort_two_yx(&v[0], &v[1]);
    sort_two_yx(&v[2], &v[0]);
    sort_two_yx(&v[1], &v[2]);
}

/* Extend scanline range [min,max] with bresenham points of line at row y. */
static void bresenham_extend(int x1, int y1, int x2, int y2, int row_y,
                             int *min_x, int *max_x, int *has)
{
    int dx = x2 - x1, dy = y2 - y1;
    int dir_x = dx >= 0 ? 1 : -1;
    int dir_y = dy >= 0 ? 1 : -1;
    int adx = dx >= 0 ? dx : -dx;
    int ady = dy >= 0 ? dy : -dy;
    int major, minor;
    int step_mx, step_my, step_nx, step_ny;
    if (ady >= adx) {
        major = ady; minor = adx;
        step_mx = 0; step_my = dir_y;
        step_nx = dir_x; step_ny = 0;
    } else {
        major = adx; minor = ady;
        step_mx = dir_x; step_my = 0;
        step_nx = 0; step_ny = dir_y;
    }
    int threshold = major;
    int step_major = 2 * minor;
    int step_minor = 2 * major;
    int len = major + 1;
    int px = x1, py = y1, err = 0;
    for (int i = 0; i < len; ++i) {
        if (err > threshold) {
            px += step_nx; py += step_ny;
            err -= step_minor;
        }
        int rx = px, ry = py;
        if (ry == row_y) {
            if (!*has) { *min_x = *max_x = rx; *has = 1; }
            else { if (rx < *min_x) *min_x = rx; if (rx > *max_x) *max_x = rx; }
        }
        px += step_mx; py += step_my;
        err += step_major;
    }
}

void fp_fill_triangle(face_canvas_t *c, int ax, int ay, int bx, int by, int cx, int cy,
                          uint16_t color)
{
    /* sorted_clockwise: swap first two vertices when CCW. */
    if (area_doubled(ax, ay, bx, by, cx, cy) < 0) {
        int tx = ax, ty = ay;
        ax = bx; ay = by; bx = tx; by = ty;
    }
    ipoint_t v[3] = {{ax, ay}, {bx, by}, {cx, cy}};
    int is_colinear = area_doubled(v[0].x, v[0].y, v[1].x, v[1].y, v[2].x, v[2].y) == 0;
    sort_yx(v);

    int min_y = v[0].y, max_y = v[0].y;
    for (int i = 1; i < 3; ++i) {
        if (v[i].y < min_y) min_y = v[i].y;
        if (v[i].y > max_y) max_y = v[i].y;
    }
    for (int y = min_y; y <= max_y; ++y) {
        int min_x = 0, max_x = 0, has = 0;
        if (is_colinear) {
            bresenham_extend(v[0].x, v[0].y, v[2].x, v[2].y, y, &min_x, &max_x, &has);
        } else {
            bresenham_extend(v[0].x, v[0].y, v[1].x, v[1].y, y, &min_x, &max_x, &has);
            bresenham_extend(v[0].x, v[0].y, v[2].x, v[2].y, y, &min_x, &max_x, &has);
            bresenham_extend(v[1].x, v[1].y, v[2].x, v[2].y, y, &min_x, &max_x, &has);
        }
        if (has) put_run(c, min_x, max_x + 1, y, color);
    }
}

/* ------------------------------------------------------------------ */
/* Text (FONT_10X20, Alignment::Center, Middle/Alphabetic baselines)    */
/* ------------------------------------------------------------------ */
void fp_draw_text(face_canvas_t *c, int center_x, int baseline_y, const char *text,
                      int n_chars, bool middle_baseline, uint16_t fg)
{
    if (text == NULL || n_chars <= 0) return;
    int baseline_offset = middle_baseline ? 9 : 15;
    int p_x = center_x - (n_chars * FACE_FONT10_W - 1) / 2;
    int p_y = baseline_y - baseline_offset;
    for (int i = 0; i < n_chars; ++i) {
        unsigned char ch = (unsigned char)text[i];
        if (ch < FACE_FONT10_FIRST || ch > FACE_FONT10_LAST) ch = '?';
        const uint16_t *glyph = face_font10x20[ch - FACE_FONT10_FIRST];
        int gx = p_x + i * FACE_FONT10_W;
        for (int gy = 0; gy < FACE_FONT10_H; ++gy) {
            uint16_t bits = glyph[gy];
            if (bits == 0) continue;
            int y = p_y + gy;
            if (y < 0 || y >= c->height) continue;
            uint16_t *row = c->pixels + (size_t)y * (size_t)c->width;
            for (int px = 0; px < FACE_FONT10_W; ++px) {
                if (!(bits & (1u << (FACE_FONT10_W - 1 - px)))) continue;
                int x = gx + px;
                if (x >= 0 && x < c->width) row[x] = fg;
            }
        }
    }
}

