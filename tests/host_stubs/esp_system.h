#pragma once
/* Minimal ESP-IDF esp_system.h stub for host-side unit tests. */
#include <stddef.h>
#include <stdint.h>

/* Same order as ESP-IDF components/esp_system/include/esp_system.h. */
typedef enum {
    ESP_RST_UNKNOWN = 0,
    ESP_RST_POWERON,
    ESP_RST_EXT,
    ESP_RST_SW,
    ESP_RST_PANIC,
    ESP_RST_INT_WDT,
    ESP_RST_TASK_WDT,
    ESP_RST_WDT,
    ESP_RST_DEEPSLEEP,
    ESP_RST_BROWNOUT,
    ESP_RST_SDIO,
    ESP_RST_USB,
    ESP_RST_JTAG,
    ESP_RST_EFUSE,
    ESP_RST_PWR_GLITCH,
    ESP_RST_CPU_LOCKUP,
} esp_reset_reason_t;

size_t esp_get_free_heap_size(void);
uint32_t esp_get_free_internal_heap_size(void);
