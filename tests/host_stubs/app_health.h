#pragma once
/* Minimal app_health.h stub for host-side app_head tests. */
#include <stdbool.h>

typedef enum {
    APP_CH_AUDIO = 0,
    APP_CH_HEAD = 1,
    APP_CH_COUNT = 2,
} app_health_channel_t;

typedef enum {
    APP_EVENT_CONTROL = 0,
    APP_EVENT_CAMERA = 1,
} app_event_kind_t;

void app_health_beat(app_health_channel_t ch);
void app_health_record(app_event_kind_t kind, const char *message);
char *app_health_tasks_json(void);
char *app_health_events_json(void);
