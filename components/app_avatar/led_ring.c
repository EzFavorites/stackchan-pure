/*
 * LED ring colour + brightness math (pure C, host-testable).
 *
 * Split out of app_avatar.c so the brightness-scaling arithmetic can be
 * unit-tested on the host: every LED output path (steady-state emotion
 * ring, listen override, dance RGB keyframes) scales its 0..255 channel
 * through `led_scale_channel` with the runtime peak, and the breath
 * envelope keeps the legacy 0.6x trough ratio.
 */
#include "led_ring.h"

#include <string.h>

uint32_t led_palette_for(const char *e)
{
    if (e == NULL) return 0xFFFFE8u;
    if (strcmp(e, "neutral") == 0)    return 0xFFFFE8u;
    if (strcmp(e, "happy") == 0)      return 0xFFB020u;
    if (strcmp(e, "sad") == 0)        return 0x1530A0u;
    if (strcmp(e, "sleepy") == 0)    return 0x301440u;
    if (strcmp(e, "surprised") == 0)  return 0x300FFFu;
    if (strcmp(e, "angry") == 0)      return 0xFF2020u;
    if (strcmp(e, "doubt") == 0)      return 0x805090u;
    if (strcmp(e, "boring") == 0)    return 0x505040u;
    if (strcmp(e, "hi") == 0)        return 0xFFE040u;
    if (strcmp(e, "loved") == 0)     return 0xFF60A0u;
    if (strcmp(e, "curious") == 0)   return 0x40D080u;
    if (strcmp(e, "confused") == 0)  return 0xA0A030u;
    if (strcmp(e, "mad") == 0)       return 0xFF4010u;
    return 0xFFFFE8u;
}

/* RGB565 big-endian wire order, matching `bsp_py32_set_leds` payloads. */
uint16_t led_rgb_to_565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)((((uint16_t)(r & 0xF8)) << 8) | (((uint16_t)(g & 0xFC)) << 3) |
                     ((b & 0xF8) >> 3));
}

/* Runtime peak from a 0..100 percent setting; clamps and rounds. */
uint8_t led_peak_from_percent(uint8_t pct)
{
    if (pct > 100u) pct = 100u;
    return (uint8_t)(((uint32_t)pct * 255u + 50u) / 100u);
}
/* Scale one 0..255 channel against `mul` (the brightness envelope). */
uint8_t led_scale_channel(uint8_t ch, uint8_t mul)
{
    return (uint8_t)((uint32_t)ch * (uint32_t)mul / 255u);
}

/* Triangle breath envelope 0..255 over LED_BREATH_CYCLE_MS, stretched to
 * [trough, peak] where trough keeps the legacy 0.6x ratio. `peak` is the
 * runtime brightness (round(pct * 255 / 100)); 0 keeps the ring dark. */
uint8_t led_breath_channel(uint8_t peak, uint32_t now)
{
    uint32_t phase = now % LED_BREATH_CYCLE_MS;
    uint32_t half = LED_BREATH_CYCLE_MS / 2;
    uint32_t within = phase < half ? phase : (LED_BREATH_CYCLE_MS - phase);
    uint32_t t = within * 255u / half;
    uint32_t p = peak;
    uint32_t trough = p * LED_BREATH_TROUGH_NUM / LED_BREATH_TROUGH_DEN;
    return (uint8_t)(trough + (p - trough) * t / 255u);
}
