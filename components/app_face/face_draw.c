#include "face_prim.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Palette / geometry / style tables                                    */
/* ------------------------------------------------------------------ */
typedef struct {
    uint16_t bg, eye, mouth, cheek;
} pal_t;

static pal_t palette_for(const char *name)
{
    if (name != NULL) {
        if (strcmp(name, "dark") == 0)
            return (pal_t){P565(0, 0, 0), P565(28, 56, 28), P565(31, 32, 20), P565(31, 32, 20)};
        if (strcmp(name, "cute") == 0)
            return (pal_t){P565(31, 50, 22), P565(28, 16, 14), P565(31, 63, 31), P565(30, 32, 16)};
        if (strcmp(name, "dog") == 0)
            return (pal_t){P565(28, 48, 14), P565(10, 14, 4), P565(30, 32, 16), P565(30, 32, 16)};
    }
    return (pal_t){P565(31, 63, 31), P565(0, 0, 0), P565(30, 32, 16), P565(30, 32, 16)};
}

typedef struct {
    int lx, ly, lrx, lry, rx, ry, rrx, rry, mx, my, mrx, mry;
} geom_t;

static geom_t geometry_for(const char *name)
{
    if (name != NULL) {
        if (strcmp(name, "chibi") == 0)
            return (geom_t){105, 115, 32, 32, 215, 115, 32, 32, 160, 195, 18, 6};
        if (strcmp(name, "wide") == 0)
            return (geom_t){85, 105, 22, 22, 235, 105, 22, 22, 160, 180, 44, 12};
        if (strcmp(name, "sleepy") == 0)
            return (geom_t){100, 125, 22, 14, 220, 125, 22, 14, 160, 188, 24, 6};
    }
    return (geom_t){100, 110, 20, 20, 220, 110, 20, 20, 160, 180, 32, 10};
}


/* ------------------------------------------------------------------ */
/* Face elements                                                        */
/* ------------------------------------------------------------------ */
static int scale_radius(int radius, int scale)
{
    return (int)((int64_t)radius * scale / SCALE_DEFAULT);
}

static int scaled_height(int radius_y, int weight)
{
    int full = radius_y * 2;
    int scaled = (int)((int64_t)full * weight / 100);
    return scaled > full ? full : scaled;
}

static uint16_t blend_blush(int blush, uint16_t from, uint16_t to)
{
    int t = blush;
    if (t < 0) t = 0;
    if (t > 255) t = 255;
    int fr = (from >> 11) & 0x1F, fg = (from >> 5) & 0x3F, fb = from & 0x1F;
    int tr = (to >> 11) & 0x1F, tg = (to >> 5) & 0x3F, tb = to & 0x1F;
    int r, g, bl;
    {
        int delta = tr > fr ? tr - fr : fr - tr;
        int shift = delta * t / 255;
        r = tr >= fr ? fr + shift : fr - shift;
    }
    {
        int delta = tg > fg ? tg - fg : fg - tg;
        int shift = delta * t / 255;
        g = tg >= fg ? fg + shift : fg - shift;
    }
    {
        int delta = tb > fb ? tb - fb : fb - tb;
        int shift = delta * t / 255;
        bl = tb >= fb ? fb + shift : fb - shift;
    }
    return P565(r, g, bl);
}

static void parabolic_arc(face_canvas_t *c, int cx, int cy, int half_w, int sag,
                          int stroke_w, uint16_t color)
{
    if (stroke_w <= 0) return;
    int half_stroke = stroke_w / 2;
    int64_t n_sq = (int64_t)half_w * half_w;
    for (int dx = -half_w; dx <= half_w; ++dx) {
        int y = n_sq == 0 ? cy : cy + (int)((int64_t)sag * (n_sq - (int64_t)dx * dx) / n_sq);
        fp_fill_rect(c, cx + dx, y - half_stroke, 1, stroke_w, color);
    }
}

static void draw_cheek(face_canvas_t *c, int cx, int cy, int radius_y, const face_style_t *st,
                       const pal_t *pal)
{
    int scaled_ry = scale_radius(radius_y, st->eye_scale);
    int cheek_top = cy + scaled_ry + 6;
    int halo_blush = st->cheek_blush * 50 / 100;
    fp_fill_circle(c, cx - 11, cheek_top, 22, blend_blush(halo_blush, pal->bg, pal->cheek));
    fp_fill_circle(c, cx - 6, cheek_top + 5, 12, blend_blush(st->cheek_blush, pal->bg, pal->cheek));
}

static void draw_eye(face_canvas_t *c, int cx, int cy, int radius_x, int radius_y,
                     const face_style_t *st, int weight, bool closed, uint16_t color)
{
    int srx = scale_radius(radius_x, st->eye_scale);
    int sry = scale_radius(radius_y, st->eye_scale);
    int height = scaled_height(sry, weight);

    if (closed || height == 0) {
        int sag = -(sry) / 2;
        parabolic_arc(c, cx, cy, srx, sag, 5, color);
        return;
    }
    if (st->eye_curve == 0) {
        int w = srx * 2;
        int corner_x = srx / 2;
        int corner_y = corner_x;
        if (corner_y > height / 2) corner_y = height / 2;
        if (corner_x > height / 2) corner_x = height / 2;
        fp_fill_rounded_rect(c, cx - w / 2, cy - height / 2, w, height,
                          corner_x, corner_y, color);
        return;
    }
    int sag = -(int)((int64_t)st->eye_curve * sry / 100);
    parabolic_arc(c, cx, cy, srx, sag, 5, color);
}

static int audio_open_height(float mouth_open)
{
    float clamped;
    if (isnan(mouth_open) || mouth_open <= 0.0f) clamped = 0.0f;
    else if (mouth_open >= 1.0f) clamped = 1.0f;
    else clamped = mouth_open;
    return (int)(clamped * 40.0f);
}

static void draw_open_ellipse(face_canvas_t *c, int center_x, int center_y,
                              int radius_x, int height, uint16_t color)
{
    int width = radius_x * 2;
    fp_fill_ellipse(c, center_x - radius_x, center_y - height / 2, width, height, color);
}

static void draw_mouth(face_canvas_t *c, int cx, int cy, int radius_x, int radius_y,
                       const face_style_t *st, int mouth_weight, float mouth_open,
                       uint16_t color)
{
    int audio_h = audio_open_height(mouth_open);
    if (st->mouth_curve != 0) {
        if (audio_h > 0) draw_open_ellipse(c, cx, cy, radius_x, audio_h, color);
        int sag = (int)((int64_t)st->mouth_curve * radius_y / 100);
        parabolic_arc(c, cx, cy, radius_x, sag, 3, color);
        return;
    }
    int weight_h = scaled_height(radius_y, mouth_weight);
    int height = weight_h > audio_h ? weight_h : audio_h;
    if (height == 0) {
        fp_fill_rect(c, cx - radius_x, cy - 1, radius_x * 2 + 1, 3, color);
        return;
    }
    draw_open_ellipse(c, cx, cy, radius_x, height, color);
}

/* ------------------------------------------------------------------ */
/* Decorators                                                           */
/* ------------------------------------------------------------------ */
enum {
    DEC_NONE = 0, DEC_HEART, DEC_SWEAT, DEC_DIZZY, DEC_EAR,
    DEC_PAIRING, DEC_ANGRY, DEC_SHY, DEC_THINKING,
};

static int decorator_for(const char *name)
{
    if (name == NULL || name[0] == '\0') return DEC_NONE;
    if (strcmp(name, "heart") == 0) return DEC_HEART;
    if (strcmp(name, "sweat") == 0) return DEC_SWEAT;
    if (strcmp(name, "dizzy") == 0) return DEC_DIZZY;
    if (strcmp(name, "ear") == 0) return DEC_EAR;
    if (strcmp(name, "pairing") == 0) return DEC_PAIRING;
    if (strcmp(name, "angry") == 0) return DEC_ANGRY;
    if (strcmp(name, "shy") == 0) return DEC_SHY;
    if (strcmp(name, "thinking") == 0) return DEC_THINKING;
    return DEC_NONE;
}

static void draw_decorator(face_canvas_t *c, int dec)
{
    switch (dec) {
    case DEC_HEART:
        /* Two 12-px lobes (centres 266,56 and 274,56) + bottom triangle.
         * The triangle base is aligned with the lobe silhouette at y=59
         * (x 261..278) instead of the upstream 21-px base at y=61, which
         * stuck out 2-3 px beyond the narrowed lobe bottoms and read as a
         * misaligned/overlaid lower half. Apex stays at the same bottom
         * (y=74, centred on the 269.5 union centre). */
        fp_fill_circle(c, 260, 50, 12, C_HEART);
        fp_fill_circle(c, 268, 50, 12, C_HEART);
        fp_fill_triangle(c, 261, 59, 278, 59, 269, 74, C_HEART);
        break;
    case DEC_SWEAT:
        fp_fill_ellipse(c, 264, 46, 12, 18, C_SWEAT);
        fp_fill_triangle(c, 266, 46, 274, 46, 270, 40, C_SWEAT);
        break;
    case DEC_DIZZY:
        fp_fill_circle(c, 130 - 4, 30 - 4, 8, C_BLACK);
        fp_fill_circle(c, 160 - 4, 34 - 4, 8, C_BLACK);
        fp_fill_circle(c, 190 - 4, 30 - 4, 8, C_BLACK);
        break;
    case DEC_EAR:
        fp_fill_circle(c, 39, 39, 22, C_EAR);
        fp_fill_circle(c, 44, 44, 12, C_WHITE);
        break;
    case DEC_PAIRING:
        fp_fill_circle(c, 157, 27, 6, C_PAIRING);
        fp_circle_stroke(c, 152, 22, 16, 2, C_PAIRING);
        fp_circle_stroke(c, 147, 17, 26, 2, C_PAIRING);
        break;
    case DEC_ANGRY:
        fp_fill_rect(c, 41, 43, 18, 3, C_ANGRY);
        fp_fill_rect(c, 41, 51, 18, 3, C_ANGRY);
        fp_fill_rect(c, 45, 39, 3, 18, C_ANGRY);
        fp_fill_rect(c, 53, 39, 3, 18, C_ANGRY);
        break;
    case DEC_SHY: {
        for (int a = 0; a < 2; ++a) {
            int ax = a == 0 ? 80 : 240;
            for (int i = -1; i <= 1; ++i) {
                fp_fill_rect(c, ax - 6, 175 + i * 4, 12, 2, C_EAR);
            }
        }
        break;
    }
    case DEC_THINKING:
        fp_circle_stroke(c, 261, 13, 18, 2, C_THINKING);
        fp_fill_circle(c, 258 - 3, 38 - 3, 6, C_THINKING);
        fp_fill_circle(c, 248 - 1, 50 - 1, 3, C_THINKING);
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Bubble / battery                                                     */
/* ------------------------------------------------------------------ */
#define BUBBLE_MAX_CHARS 29

static void draw_bubble(face_canvas_t *c, const char *text)
{
    if (text == NULL) return;
    int n = 0;
    while (n < BUBBLE_MAX_CHARS && text[n] != '\0') ++n;
    int chars = n == 0 ? 1 : n;
    int raw_text_w = chars * 10;
    int max_text_w = 320 - 2 * 4 - 2 * 8;
    int text_w = raw_text_w > max_text_w ? max_text_w : raw_text_w;
    int total_w = text_w + 2 * 8;
    int total_h = 20 + 2 * 6;
    int x = (320 - total_w) / 2;
    int y = 4;

    fp_fill_rect(c, x, y, total_w, total_h, C_BUBBLE_FILL);
    fp_stroke_rect(c, x, y, total_w, total_h, 2, C_BLACK);
    fp_draw_text(c, x + total_w / 2, y + 6 + 10, text, n, true, C_BLACK);
}

enum { BAT_CRITICAL = 0, BAT_LOW, BAT_MEDIUM, BAT_HIGH, BAT_FULL };

static void draw_battery(face_canvas_t *c, int pct, bool charging)
{
    if (pct < 0) return;
    if (pct > 100) pct = 100;
    int bucket;
    if (pct <= 9) bucket = 0;
    else if (pct <= 24) bucket = 1;
    else if (pct <= 49) bucket = 2;
    else if (pct <= 74) bucket = 3;
    else bucket = 4;

    if (bucket == BAT_CRITICAL) fp_fill_rect(c, 8, 8, 28, 12, C_BAT_CRITICAL);
    fp_stroke_rect(c, 8, 8, 28, 12, 2, C_BLACK);
    fp_fill_rect(c, 36, 11, 3, 6, C_BLACK);

    int segments = bucket;
    if (segments > 0) {
        int inner_w = 24;
        int seg_w = (inner_w - 3) / 4;
        if (seg_w < 1) seg_w = 1;
        for (int i = 0; i < segments; ++i) {
            fp_fill_rect(c, 10 + i * (seg_w + 1), 10, seg_w, 8, C_BLACK);
        }
    }
    if (charging) {
        /* Vertical line x=22, y=10..18, stroke width 2 (offsets 0,+1). */
        fp_fill_rect(c, 22, 10, 2, 9, C_BAT_CHARGING);
    }
}

/* ------------------------------------------------------------------ */
/* Public draw                                                          */
/* ------------------------------------------------------------------ */
void face_draw(face_canvas_t *c, const face_model_t *m)
{
    if (c == NULL || c->pixels == NULL || m == NULL) return;
    pal_t pal = palette_for(m->palette);
    geom_t geo = geometry_for(m->geometry);
    face_style_t st = {0};
    st.eye_curve = m->eye_curve;
    st.mouth_curve = m->mouth_curve;
    st.cheek_blush = m->cheek_blush;
    st.eye_scale = m->eye_scale > 0 ? m->eye_scale : SCALE_DEFAULT;

    fp_fill_rect(c, 0, 0, c->width, c->height, pal.bg);

    int lx = geo.lx + m->eye_dx, ly = geo.ly + m->eye_dy;
    int rx = geo.rx + m->eye_dx, ry = geo.ry + m->eye_dy;
    int mx = geo.mx + m->mouth_dx, my = geo.my + m->mouth_dy;

    if (st.cheek_blush > 0) {
        draw_cheek(c, lx, ly, geo.lry, &st, &pal);
        draw_cheek(c, rx, ry, geo.rry, &st, &pal);
    }
    draw_eye(c, lx, ly, geo.lrx, geo.lry, &st, m->left_weight, m->left_closed, pal.eye);
    draw_eye(c, rx, ry, geo.rrx, geo.rry, &st, m->right_weight, m->right_closed, pal.eye);
    draw_mouth(c, mx, my, geo.mrx, geo.mry, &st, m->mouth_weight, m->mouth_open, pal.mouth);
    if (m->decorator != NULL && m->decorator[0] != '\0') {
        draw_decorator(c, decorator_for(m->decorator));
    }
    if (m->bubble != NULL) draw_bubble(c, m->bubble);
    draw_battery(c, m->battery_percent, m->battery_charging);
}

void face_draw_toast(face_canvas_t *c, const char *level, const char *text)
{
    if (c == NULL || text == NULL) return;
    uint16_t bg = C_TOAST_INFO;
    if (level != NULL) {
        if (strcmp(level, "warn") == 0) bg = C_TOAST_WARN;
        else if (strcmp(level, "error") == 0) bg = C_TOAST_ERROR;
    }
    int top_y = c->height - 24;
    fp_fill_rect(c, 0, top_y, c->width, 24, bg);
    int n = (int)strlen(text);
    fp_draw_text(c, c->width / 2, top_y + 18, text, n, false, C_WHITE);
}

void face_draw_passkey(face_canvas_t *c, unsigned passkey)
{
    if (c == NULL) return;
    fp_fill_rect(c, 0, 0, c->width, 32, C_BLACK);
    char buf[8];
    int n = 0;
    unsigned v = passkey % 1000000u;
    char digits[6];
    for (int i = 5; i >= 0; --i) {
        digits[i] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    for (int i = 0; i < 6; ++i) buf[n++] = digits[i];
    buf[n] = '\0';
    fp_draw_text(c, c->width / 2, 22, buf, 6, false, C_WHITE);
}

void face_apply_sleep(face_model_t *m)
{
    if (m == NULL) return;
    m->left_closed = true;
    m->right_closed = true;
    m->left_weight = 0;
    m->right_weight = 0;
    m->mouth_weight = 0;
    m->mouth_open = 0.0f;
    m->eye_curve = 0;
    m->mouth_curve = 0;
    m->cheek_blush = 0;
    m->decorator = NULL;
    m->bubble = NULL;
}
