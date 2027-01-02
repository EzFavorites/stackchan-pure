/*
 * Crash-streak accounting test (app_boot.h pure helpers).
 *
 * The wrapped panic handler counts every panic it latches; the boot-time
 * increment must only cover resets that never reached the hook, so a
 * CorePanic is counted exactly once and WDT/brownout resets are counted
 * once, while operator resets (power-on / software / USB / JTAG) are not.
 */
#include "app_boot.h"

#include <stdio.h>

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            failures++;                                                      \
        }                                                                    \
    } while (0)

int main(void)
{
    /* Panic with a valid latch: the panic hook already incremented. */
    CHECK(!app_boot_reset_counts_streak(ESP_RST_PANIC, true));
    CHECK(app_boot_streak_after_reset(2, ESP_RST_PANIC, true) == 2);

    /* Panic without a latch: uncounted crash (hook could not run). */
    CHECK(app_boot_reset_counts_streak(ESP_RST_PANIC, false));
    CHECK(app_boot_streak_after_reset(0, ESP_RST_PANIC, false) == 1);
    CHECK(app_boot_streak_after_reset(2, ESP_RST_PANIC, false) == 3);

    /* Task WDT abort goes through the panic handler on IDF 5.5
     * (task_wdt.c sets the hint, then aborts into esp_panic_handler), so
     * a valid latch means it is already counted; no latch means a
     * hardware/stage reset that never panicked. */
    CHECK(!app_boot_reset_counts_streak(ESP_RST_TASK_WDT, true));
    CHECK(app_boot_reset_counts_streak(ESP_RST_TASK_WDT, false));

    /* WDTs / brownout / lockup never run the hook: always counted. */
    CHECK(app_boot_reset_counts_streak(ESP_RST_INT_WDT, false));
    CHECK(app_boot_reset_counts_streak(ESP_RST_WDT, false));
    CHECK(app_boot_reset_counts_streak(ESP_RST_BROWNOUT, false));
    CHECK(app_boot_reset_counts_streak(ESP_RST_CPU_LOCKUP, false));

    /* Operator / benign resets: never counted, latch or not. */
    const esp_reset_reason_t benign[] = {
        ESP_RST_UNKNOWN, ESP_RST_POWERON, ESP_RST_EXT, ESP_RST_SW,
        ESP_RST_DEEPSLEEP, ESP_RST_SDIO, ESP_RST_USB, ESP_RST_JTAG,
        ESP_RST_EFUSE, ESP_RST_PWR_GLITCH,
    };
    for (size_t i = 0; i < sizeof(benign) / sizeof(benign[0]); ++i) {
        CHECK(!app_boot_reset_counts_streak(benign[i], false));
        CHECK(!app_boot_reset_counts_streak(benign[i], true));
        CHECK(app_boot_streak_after_reset(5, benign[i], false) == 5);
    }

    /* Saturating at 255. */
    CHECK(app_boot_streak_after_reset(255, ESP_RST_PANIC, false) == 255);
    CHECK(app_boot_streak_after_reset(254, ESP_RST_WDT, false) == 255);

    if (failures) {
        printf("boot_streak: %d FAILURES\n", failures);
        return 1;
    }
    printf("boot_streak: all assertions passed\n");
    return 0;
}
