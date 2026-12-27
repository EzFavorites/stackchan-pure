#pragma once
/* Minimal ESP-IDF esp_system.h stub for host-side unit tests. */
#include <stddef.h>
#include <stdint.h>

typedef enum {
    ESP_RST_UNKNOWN = 0,
    ESP_RST_POWERON = 1,
} esp_reset_reason_t;

size_t esp_get_free_heap_size(void);
uint32_t esp_get_free_internal_heap_size(void);
