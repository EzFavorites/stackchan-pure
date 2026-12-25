#pragma once
/* Minimal app_health.h stub for host-side app_head tests. */
#include <stdbool.h>

typedef enum {
    APP_CH_AUDIO = 0,
    APP_CH_HEAD = 1,
    APP_CH_COUNT = 2,
} app_health_channel_t;

void app_health_beat(app_health_channel_t ch);
