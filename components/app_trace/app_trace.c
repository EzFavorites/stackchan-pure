#include "hw_trace.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>

#include <esp_log.h>

/*
 * Runtime switch + a compile-time strip via the Kconfig value in
 * hw_trace.h. When CONFIG_STACKCHAN_HW_TRACE=0 the header already compiles
 * HW_LOGI/HW_LOGW to nothing and this file is a no-op shell.
 *
 * `hw` is the single ESP_LOG tag for every hardware trace line. The
 * `[hw]` prefix on each message makes `grep 'hw:'` or `grep '\[hw\]'`
 * the only filter needed to watch every hardware operation.
 */
#if CONFIG_STACKCHAN_HW_TRACE_DEFAULT
static bool s_enabled = true;
#else
static bool s_enabled = false;
#endif

static const char *TAG = "hw";

void hw_trace_set_enabled(bool enabled)
{
    s_enabled = enabled;
}

bool hw_trace_enabled(void)
{
    return s_enabled;
}

void hw_trace_emit(char level, const char *tag, const char *fmt, ...)
{
    if (!s_enabled) {
        return;
    }
    char msg[192];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if (n >= (int)sizeof(msg)) {
        msg[sizeof(msg) - 1] = '\0';
    }
    /* Prefix [hw] + the subsystem tag; single ESP_LOG call so the line is
     * atomic in a concurrent log (ESP_LOG takes the log mutex). */
    if (level == 'W') {
        ESP_LOGW(TAG, "[hw]%s %s", tag, msg);
    } else {
        ESP_LOGI(TAG, "[hw]%s %s", tag, msg);
    }
}
