/* Host-side test for bsp_display_band_copy (the dirty-band blit copy).
 *
 * Regression test for the owner-reported screen corruption: blit_spans() used
 * to copy one band with a single flat read/write over
 * `rows * (bx1-bx0)` pixels. The source frame stride is BSP_LCD_WIDTH, but the
 * band buffer handed to esp_lcd_panel_draw_bitmap is tightly packed with
 * stride (bx1-bx0), so every row after row 0 read the leftover tail of the
 * previous source row. /state showed display_blit {bands:1, bytes:2816} =
 * 176 px * 8 rows, i.e. exactly the partial-span path.
 *
 * Here each source pixel is its own identity, so any cross-row read shows up
 * as a mismatched pixel. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Host build has no IDF: only the panel geometry is needed. */
#define BSP_LCD_WIDTH   320
#define BSP_LCD_HEIGHT  240

#include "bsp_display_band.h"

static int failures;

static void check(uint16_t got, uint16_t want, const char *what, size_t y,
                 size_t x)
{
    if (got != want) {
        failures++;
        fprintf(stderr, "%s failed at band[%zu][%zu]: got 0x%04x want 0x%04x\n",
                what, y, x, got, want);
    }
}

static uint16_t src_at(const uint16_t *frame, int y, int x)
{
    return frame[(size_t)y * BSP_LCD_WIDTH + (size_t)x];
}

int main(void)
{
    static uint16_t frame[BSP_LCD_WIDTH * BSP_LCD_HEIGHT];
    static uint16_t band[BSP_LCD_WIDTH * BSP_BAND_ROWS];

    for (size_t i = 0; i < sizeof(frame) / sizeof(frame[0]); ++i) {
        frame[i] = (uint16_t)(0x1000u | (i & 0x0FFFu));
    }

    /* Partial span: 40 <= x < 216 (176 px, the /state shape). */
    int bx0 = 40, bx1 = 216, y0 = BSP_BAND_ROWS * 3, rows = BSP_BAND_ROWS;
    size_t span = (size_t)(bx1 - bx0);

    /* native-LE canvas -> BE wire swap */
    memset(band, 0xA5, sizeof(band));
    bsp_display_band_copy(band, frame, BSP_LCD_WIDTH, y0, rows, bx0, bx1,
                          false);
    for (size_t y = 0; y < (size_t)rows; ++y) {
        for (size_t x = 0; x < span; ++x) {
            check(band[y * span + x],
                  bsp_display_swap16(src_at(frame, y0 + (int)y, bx0 + (int)x)),
                  "swap", y, x);
        }
    }

    /* be_copy: camera wire-order bytes, memcpy path. */
    memset(band, 0xA5, sizeof(band));
    bsp_display_band_copy(band, frame, BSP_LCD_WIDTH, y0, rows, bx0, bx1,
                          true);
    for (size_t y = 0; y < (size_t)rows; ++y) {
        for (size_t x = 0; x < span; ++x) {
            check(band[y * span + x], src_at(frame, y0 + (int)y, bx0 + (int)x),
                  "be_copy", y, x);
        }
    }

    /* Full-width band must still be bit-exact (no stride change). */
    y0 = 0;
    memset(band, 0xA5, sizeof(band));
    bsp_display_band_copy(band, frame, BSP_LCD_WIDTH, y0, rows, 0,
                          BSP_LCD_WIDTH, false);
    for (size_t y = 0; y < (size_t)rows; ++y) {
        for (size_t x = 0; x < (size_t)BSP_LCD_WIDTH; ++x) {
            check(band[y * BSP_LCD_WIDTH + x],
                  bsp_display_swap16(src_at(frame, y0 + (int)y, (int)x)),
                  "full width", y, x);
        }
    }

    /* 1-px span and a non-zero base row. */
    y0 = 232;
    memset(band, 0xA5, sizeof(band));
    bsp_display_band_copy(band, frame, BSP_LCD_WIDTH, y0, BSP_BAND_ROWS,
                          319, 320, false);
    for (size_t y = 0; y < (size_t)BSP_BAND_ROWS; ++y) {
        check(band[y], bsp_display_swap16(src_at(frame, y0 + (int)y, 319)),
              "1px span", y, 0);
    }

    if (failures == 0) {
        printf("display_band: all band-copy checks passed\n");
        return 0;
    }
    fprintf(stderr, "display_band: %d failure(s)\n", failures);
    return 1;
}
