#pragma once

#include <stdint.h>

/* LED ring colour + brightness math. Pure C, host-testable, and shared by
 * the avatar task (steady state, listen override, dance RGB). */

/* Peak brightness in 0..255 steps; the legacy hard-coded peak was 102
 * (== round(40 * 255 / 100), the default of behavior.led_brightness). */
#define LED_BRIGHTNESS_PEAK      102
/* Breath envelope: the trough holds 0.6x the peak. */
#define LED_BREATH_TROUGH_NUM    6
#define LED_BREATH_TROUGH_DEN    10
#define LED_BREATH_CYCLE_MS      6000
/* Steady-state ring push cadence (throttled). */
#define LED_STEADY_PERIOD_MS     33
/* Listen (speech) override palette: soft cyan. */
#define LED_LISTEN_PALETTE       0x10C0A0u

/// Emotion -> LED ring palette (RGB888).
uint32_t led_palette_for(const char *e);

/// RGB888 -> RGB565 in big-endian wire order (bsp_py32_set_leds payload).
uint16_t led_rgb_to_565(uint8_t r, uint8_t g, uint8_t b);

/// Runtime peak brightness from a 0..100 percent setting. Clamps `pct` to
/// 0..100 and rounds: round(pct * 255 / 100). `pct=40` -> 102 (legacy
/// LED_BRIGHTNESS_PEAK), `pct=100` -> 255, `pct=0` -> 0.
uint8_t led_peak_from_percent(uint8_t pct);
/// Scale one 0..255 channel against the brightness envelope `mul`.
uint8_t led_scale_channel(uint8_t ch, uint8_t mul);

/// Triangle breath envelope in 0..255 steps stretched to [trough, peak].
uint8_t led_breath_channel(uint8_t peak, uint32_t now);
