#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Switchable hardware trace ("who touched which device, with what
 * arguments, and what happened").
 *
 * Two independent switches:
 *
 *   1. Compile time — CONFIG_STACKCHAN_HW_TRACE (Kconfig, default y).
 *      When set to n the macros expand to nothing: zero output, zero
 *      stack cost, nothing to strip later.
 *   2. Runtime — hw_trace_set_enabled() / `hwlog on|off|status` from the
 *      console, or app_trace_hwlog_*() from code. Default ON so a new
 *      board can be diagnosed before the operator knows to toggle it.
 *
 * Every line is prefixed `[hw]` through the single `hw` ESP_LOG tag, so a
 * log capture can be filtered with `grep ' hw:'` / `grep 'hw\['`.
 *
 * Use it for *hardware operations only*: servo power/torque/pose, LED,
 * LCD blit, camera stream, codec open/close, sensor read failures,
 * tracker overlay output. Never for network, HTTP, or pure software
 * state — those already log through ESP_LOG with their own tags.
 */

/* Default to enabled when the Kconfig header is unavailable (host tests
 * that include this header directly, or a stale sdkconfig). */
#if !defined(CONFIG_STACKCHAN_HW_TRACE)
#define CONFIG_STACKCHAN_HW_TRACE 1
#endif
#define HW_TRACE_COMPILE_ENABLED CONFIG_STACKCHAN_HW_TRACE

#if CONFIG_STACKCHAN_HW_TRACE

void hw_trace_emit(char level, const char *tag, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

void hw_trace_set_enabled(bool enabled);
bool hw_trace_enabled(void);

/* level: 'I' or 'W'. tag: short subsystem name ("py32", "servo", "head"). */
#define HW_LOGI(tag, fmt, ...) \
    hw_trace_emit('I', (tag), (fmt), ##__VA_ARGS__)
#define HW_LOGW(tag, fmt, ...) \
    hw_trace_emit('W', (tag), (fmt), ##__VA_ARGS__)

#else /* CONFIG_STACKCHAN_HW_TRACE not set: strip entirely */

#define HW_LOGI(tag, fmt, ...) ((void)0)
#define HW_LOGW(tag, fmt, ...) ((void)0)
#define CONFIG_STACKCHAN_HW_TRACE_ON_AT_BUILD 0

static inline void hw_trace_set_enabled(bool enabled) { (void)enabled; }
static inline bool hw_trace_enabled(void) { return true; }

#endif

#ifdef __cplusplus
}
#endif
