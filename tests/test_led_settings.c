/*
 * Host tests for the new runtime behavior controls:
 *   - LED ring brightness math (led_ring.c): peak scaling, breath trough
 *     ratio, surprise flat peak, listen override, 0% = dark.
 *     behavior.* fields (settings_ron.c).
 */
#include "app_settings.h"
#include "led_ring.h"
#include "settings_ron.h"

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
static void check(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

/* strlcpy shim (settings_ron.c needs it; not on macOS for C11 host tests). */
#ifndef strlcpy
size_t strlcpy(char *dst, const char *src, size_t siz);
size_t strlcpy(char *dst, const char *src, size_t siz)
{
    size_t len = strlen(src);
    if (siz > 0) {
        size_t copy = len < siz - 1 ? len : siz - 1;
        memcpy(dst, src, copy);
        dst[copy] = '\0';
    }
    return len;
}
#endif

/* --- LED math ---------------------------------------------------- */

static void test_led_peak_from_percent(void)
{
    check(led_peak_from_percent(0) == 0, "pct 0 -> 0");
    check(led_peak_from_percent(35) == 89, "pct 35 -> 89");
    check(led_peak_from_percent(40) == 102, "pct 40 -> 102 (legacy peak)");
    check(led_peak_from_percent(100) == 255, "pct 100 -> 255");
    /* Clamp >100 (config overflow) to 100. */
    check(led_peak_from_percent(101) == 255, "pct 101 clamps to 255");
    check(led_peak_from_percent(255) == 255, "pct 255 clamps to 255");
    /* Boundaries: round-half-up neighbours of the rounding threshold. */
    check(led_peak_from_percent(1) == 3, "pct 1 -> 3");
    check(led_peak_from_percent(2) == 5, "pct 2 -> 5");
    check(led_peak_from_percent(99) == 252, "pct 99 -> 252");
}

static void test_led_peak_scale(void)
{
    /* round(40 * 255 / 100) == 102 — the legacy LED_BRIGHTNESS_PEAK. */
    check(led_scale_channel(255, 102) == 102, "40% peak == 102/255");
    check(led_scale_channel(255, 255) == 255, "100% peak == 255");
    check(led_scale_channel(255, 0) == 0, "0% peak == 0");
    check(led_scale_channel(128, 102) == (uint8_t)(128u * 102u / 255u), "mid channel scaled");
}

static void test_led_breath(void)
{
    /* Peak of the breath envelope == the runtime peak. */
    check(led_breath_channel(102, 0) == (uint8_t)(102 * 6 / 10), "trough == 0.6x peak");
    check(led_breath_channel(102, 3000) == 102, "mid-cycle peak == peak");
    check(led_breath_channel(102, 1500) == (uint8_t)(61 + (102 - 61) * 127 / 255),
          "quarter-cycle interpolates");
    check(led_breath_channel(0, 3000) == 0, "brightness 0 stays dark");
    /* Brightness 100 -> peak 255, trough 153. */
    check(led_breath_channel(255, 3000) == 255, "100% breath peak == 255");
    check(led_breath_channel(255, 0) == (uint8_t)(255 * 6 / 10), "100% trough == 153");
}

static void test_led_palette(void)
{
    check(led_palette_for("happy") == 0xFFB020u, "happy palette");
    check(led_palette_for(NULL) == 0xFFFFE8u, "NULL -> neutral");
    check(led_palette_for("unknown") == 0xFFFFE8u, "unknown -> neutral");
    /* Listen override palette is a distinct constant, not a palette. */
    check(LED_LISTEN_PALETTE == 0x10C0A0u, "listen palette constant");
}

static void test_led_565(void)
{
    /* RGB565: r 0xFF -> 0xF800 bits, g 0x00 -> 0x07E0 bits, b 0x00 -> 0x1F bits. */
    uint16_t white = led_rgb_to_565(0xFF, 0xFF, 0xFF);
    check((white >> 11) == 0x1F, "red 5 bits");
    check(((white >> 5) & 0x3F) == 0x3F, "green 6 bits");
    check((white & 0x1F) == 0x1F, "blue 5 bits");
    check(led_rgb_to_565(0, 0, 0) == 0, "black == 0");
}
/* End-to-end steady-ring invariant, mirroring the avatar task's chain:
 * palette -> breath envelope (at its peak, mid-cycle) -> per-channel scale
 * -> RGB565 pack. A usable brightness percentage must yield a NON-zero
 * 565 frame; otherwise the ring is dark no matter how correctly the PY32
 * is driven. 35% is the owner's reported value; 40% is the default; 0% must
 * stay dark. Guards against a future regression that silently computes a
 * black steady frame (e.g. a zeroed led_peak or a broken breath envelope). */
static uint16_t steady_frame_for_pct(uint8_t pct)
{
    uint32_t base = led_palette_for("happy");
    uint8_t r8 = (uint8_t)((base >> 16) & 0xFF);
    uint8_t g8 = (uint8_t)((base >> 8) & 0xFF);
    uint8_t b8 = (uint8_t)(base & 0xFF);
    uint8_t peak = led_peak_from_percent(pct);
    uint8_t br = led_breath_channel(peak, LED_BREATH_CYCLE_MS / 2); /* mid-cycle == peak */
    return led_rgb_to_565(led_scale_channel(r8, br),
                          led_scale_channel(g8, br),
                          led_scale_channel(b8, br));
}

static void test_led_steady_frame(void)
{
    check(steady_frame_for_pct(35) != 0, "35% -> non-zero steady frame (owner case)");
    check(steady_frame_for_pct(40) != 0, "40% default -> non-zero steady frame");
    check(steady_frame_for_pct(0) == 0, "0% -> dark steady frame");
    /* Monotone: a brighter setting never yields a darker (less-populated)
     * frame's red component. */
    check(steady_frame_for_pct(100) >= steady_frame_for_pct(35), "brighter -> brighter frame");
}

/* --- Settings RON round-trip -------------------------------------- */

static void test_defaults(void)
{
    app_settings_t c;
    settings_defaults(&c);
    check(c.led_enabled == true, "default led_enabled true");
    check(c.led_brightness == 40, "default led_brightness 40");
    check(c.lcd_enabled == true, "default lcd_enabled true");
    check(c.lcd_backlight == 60, "default lcd_backlight 60");
    check(c.camera_follow_enabled == true, "default camera_follow_enabled true");
    /* Owner hard rule: servo DISABLED by default — no default path may
     * enable it. */
    check(c.servo_enabled == false, "default servo_enabled false (owner)");
}
static void test_servo_default_off_and_explicit_on(void)
{
    /* RON with no servo_enabled field -> default off. */
    app_settings_t c;
    const char *no_servo =
        "(\n"
        "    behavior: (\n"
        "        led_enabled: true,\n"
        "    ),\n"
        ");\n";
    settings_parse_ron(no_servo, &c);
    check(c.servo_enabled == false, "RON without servo_enabled -> off");

    /* RON missing the behavior block entirely -> default off. */
    settings_parse_ron("(\n);\n", &c);
    check(c.servo_enabled == false, "empty RON -> servo off");

    /* An explicit `servo_enabled: true` is still honoured (persisted file). */
    const char *explicit_on =
        "(\n"
        "    behavior: (\n"
        "        servo_enabled: true,\n"
        "    ),\n"
        ");\n";
    settings_parse_ron(explicit_on, &c);
    check(c.servo_enabled == true, "explicit servo_enabled: true honoured");
}

static void test_roundtrip(void)
{
    app_settings_t in, out;
    settings_defaults(&in);
    in.led_enabled = false;
    in.led_brightness = 80;
    in.lcd_enabled = false;
    in.lcd_backlight = 25;
    in.camera_follow_enabled = false;

    char ron[8192];
    check(settings_render_ron(&in, ron, sizeof(ron)) == ESP_OK, "render RON");
    settings_parse_ron(ron, &out);

    check(out.led_enabled == false, "roundtrip led_enabled");
    check(out.led_brightness == 80, "roundtrip led_brightness");
    check(out.lcd_enabled == false, "roundtrip lcd_enabled");
    check(out.lcd_backlight == 25, "roundtrip lcd_backlight");
    check(out.camera_follow_enabled == false, "roundtrip camera_follow_enabled");
}

static void test_clamp(void)
{
    /* RON renderer writes clampable fields already clamped; parse clamps
     * out-of-range values read from a hand-edited file. */
    const char *ron =
        "(\n"
        "    behavior: (\n"
        "        led_enabled: true,\n"
        "        led_brightness: 999,\n"
        "        lcd_enabled: true,\n"
        "        lcd_backlight: -50,\n"
        "        camera_follow_enabled: true,\n"
        "    ),\n"
        ");\n";
    app_settings_t c;
    settings_parse_ron(ron, &c);
    check(c.led_brightness == 100, "clamp high led_brightness to 100");
    check(c.lcd_backlight == 0, "clamp low lcd_backlight to 0");
}

int main(void)
{
    test_led_peak_from_percent();
    test_led_peak_scale();
    test_led_breath();
    test_led_palette();
    test_led_565();
    test_led_steady_frame();
    test_defaults();
    test_servo_default_off_and_explicit_on();
    test_roundtrip();
    test_clamp();

    if (failures == 0) {
        printf("all led/settings host tests passed\n");
        return 0;
    }
    printf("%d failure(s)\n", failures);
    return 1;
}
