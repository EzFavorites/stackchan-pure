#pragma once
/* Minimal ESP-IDF esp_app_desc.h stub for host-side unit tests. */
#include <stdint.h>

typedef struct {
    char version[32];
} esp_app_desc_t;

const esp_app_desc_t *esp_app_get_description(void);
