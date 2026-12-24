/*
 * Panic hook: intercept IDF's panic handler so every panic lands in the
 * RTC crash latch before the default handler prints the backtrace and
 * reboots. Uses the linker --wrap=esp_panic_handler mechanism (set up in
 * this component's CMakeLists.txt); __real_esp_panic_handler is the
 * original esp_system implementation.
 */
#include "app_boot.h"

#include <esp_private/panic_internal.h>
#include <stdint.h>

extern void __real_esp_panic_handler(panic_info_t *info);

void __wrap_esp_panic_handler(panic_info_t *info)
{
    const char *msg = NULL;
    if (g_panic_abort && g_panic_abort_details != NULL) {
        msg = g_panic_abort_details;
    } else if (info != NULL && info->description != NULL) {
        msg = info->description;
    } else if (info != NULL && info->reason != NULL) {
        msg = info->reason;
    } else {
        msg = "panic";
    }
    app_boot_panic_record(msg, "", 0);
    __real_esp_panic_handler(info);
}
