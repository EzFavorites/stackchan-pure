#pragma once
/* Minimal ESP-IDF esp_heap_caps.h stub for host-side unit tests. */
#include <stddef.h>
#include <stdint.h>

typedef enum {
    MALLOC_CAP_INTERNAL = 1 << 0,
    MALLOC_CAP_DMA      = 1 << 1,
    MALLOC_CAP_8BIT     = 1 << 2,
    MALLOC_CAP_SPIRAM   = 1 << 8,
} heap_caps_malloc_caps_t;

size_t heap_caps_get_free_size(uint32_t caps);
size_t heap_caps_get_minimum_free_size(uint32_t caps);
