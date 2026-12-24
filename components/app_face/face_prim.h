#pragma once

#include "app_face.h"

#define P565(r5, g6, b5) \
    ((uint16_t)(((uint16_t)(r5) << 11) | ((uint16_t)(g6) << 5) | (uint16_t)(b5)))

#define C_BLACK    P565(0, 0, 0)
#define C_WHITE    P565(31, 63, 31)
#define C_HEART    P565(31, 16, 12)
#define C_SWEAT    P565(8, 32, 28)
#define C_PAIRING  P565(4, 18, 31)
#define C_ANGRY    P565(31, 8, 4)
#define C_EAR      P565(31, 50, 22)
#define C_THINKING P565(15, 32, 18)
#define C_BUBBLE_FILL   P565(28, 56, 28)
#define C_BAT_CRITICAL  P565(31, 8, 4)
#define C_BAT_CHARGING  P565(4, 50, 8)
#define C_TOAST_INFO    P565(0, 40, 16)
#define C_TOAST_WARN    P565(31, 40, 0)
#define C_TOAST_ERROR   P565(31, 8, 4)


/* Low-level raster primitives (embedded-graphics compatible). */
void fp_fill_rect(face_canvas_t *c, int x, int y, int w, int h, uint16_t color);
void fp_stroke_rect(face_canvas_t *c, int x, int y, int w, int h, int stroke_w, uint16_t color);
void fp_fill_ellipse(face_canvas_t *c, int top_left_x, int top_left_y, int w, int h, uint16_t color);
void fp_fill_circle(face_canvas_t *c, int top_left_x, int top_left_y, int d, uint16_t color);
void fp_circle_stroke(face_canvas_t *c, int x, int y, int d, int stroke_w, uint16_t color);
void fp_fill_rounded_rect(face_canvas_t *c, int x, int y, int w, int h, int corner_x, int corner_y, uint16_t color);
void fp_fill_triangle(face_canvas_t *c, int ax, int ay, int bx, int by, int cx, int cy, uint16_t color);
void fp_draw_text(face_canvas_t *c, int center_x, int baseline_y, const char *text,
                  int n_chars, bool middle_baseline, uint16_t fg);
