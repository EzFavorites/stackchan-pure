#pragma once
/* Host-side hw_trace.h stub: app_head.c includes it and emits HW_LOGI from
 * the head task; trace output is irrelevant to the state assertions. */
#include <stdbool.h>

#define HW_LOGI(tag, fmt, ...) ((void)0)
#define HW_LOGW(tag, fmt, ...) ((void)0)

static inline void hw_trace_set_enabled(bool enabled) { (void)enabled; }
static inline bool hw_trace_enabled(void) { return true; }
