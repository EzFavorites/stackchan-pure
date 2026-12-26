#include "app_health.h"

#include "esp_attr.h"
#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <stdio.h>
#include <string.h>

/* Mirrors crates/stackchan-firmware/src/watchdog.rs and event_log.rs:
 * 2 s rolling window split into twenty 100 ms buckets; 64-entry event
 * ring with a monotonic total counter. */

#define WINDOW_MS 2000
#define BUCKETS 20
#define BUCKET_MS (WINDOW_MS / BUCKETS)
#define EVENT_CAP 64
#define EVENT_MSG_CAP 96
/* Bounded lock waits: a health call must never be able to wedge a caller
 * (httpd, supervisor, sensor task) if another task died mid-record. */
#define HEALTH_LOCK_WAIT_MS 50

typedef struct {
    const char *name;
    uint32_t min_per_window;
    uint32_t buckets[BUCKETS];
    int head;
    uint32_t last_ms;
} channel_t;

typedef struct {
    uint32_t at_ms;
    app_event_kind_t kind;
    char message[EVENT_MSG_CAP];
} event_t;

static const char *TAG = "app/health";
static SemaphoreHandle_t s_lock;

/* Event-driven channels (audio, audio_tx, head) have min=0: idle is
 * healthy. Periodic sensor channels keep Rust's cadence-derived minima
 * so a wedged I2C poll turns stale. */
static channel_t s_ch[APP_CH_COUNT] = {
    {"audio",     0,  {0}, 0, 0},
    {"audio_tx",  0,  {0}, 0, 0},
    {"imu",       40, {0}, 0, 0},
    {"ambient",   2,  {0}, 0, 0},
    {"power",     1,  {0}, 0, 0},
    {"head",      25, {0}, 0, 0},
    /* Liveness only: the avatar loop can block for a whole LVGL frame /
     * battery read during boot, so 8 beats per 2 s (4 Hz) was a false
     * alarm that rebooted a perfectly healthy device. */
    {"avatar",    2,  {0}, 0, 0},
    {"input",     20, {0}, 0, 0},
    {"time",      2,  {0}, 0, 0},
    {"mdns",      1,  {0}, 0, 0},
};

static event_t s_events[EVENT_CAP] EXT_RAM_BSS_ATTR;
static int s_event_head;      /* next write slot */
static int s_event_count;     /* valid entries in ring */
static uint32_t s_event_total;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

static void roll(channel_t *ch, uint32_t now)
{
    if (ch->last_ms == 0) {
        ch->last_ms = now;
        return;
    }
    uint32_t steps = (now - ch->last_ms) / BUCKET_MS;
    if (steps >= BUCKETS) {
        memset(ch->buckets, 0, sizeof(ch->buckets));
        ch->head = 0;
        ch->last_ms = now;
        return;
    }
    for (uint32_t i = 0; i < steps; ++i) {
        ch->head = (ch->head + 1) % BUCKETS;
        ch->buckets[ch->head] = 0;
    }
    ch->last_ms += steps * BUCKET_MS;
}

esp_err_t app_health_init(void)
{
    if (s_lock != NULL) return ESP_OK;
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) return ESP_ERR_NO_MEM;
    uint32_t t = now_ms();
    for (int i = 0; i < APP_CH_COUNT; ++i) s_ch[i].last_ms = t;
    ESP_LOGI(TAG, "health monitor ready (window=%d ms, %d event slots)", WINDOW_MS, EVENT_CAP);
    return ESP_OK;
}

void app_health_beat(app_health_channel_t ch)
{
    if (s_lock == NULL || ch < 0 || ch >= APP_CH_COUNT) return;
    uint32_t t = now_ms();
    /* Non-blocking: a hiccup in the monitor must never stall a sensor
     * or audio poll. */
    if (xSemaphoreTake(s_lock, 0) != pdTRUE) return;
    channel_t *c = &s_ch[ch];
    roll(c, t);
    c->buckets[c->head]++;
    xSemaphoreGive(s_lock);
}

void app_health_disable_channel(app_health_channel_t ch)
{
    if (s_lock == NULL || ch < 0 || ch >= APP_CH_COUNT) return;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(HEALTH_LOCK_WAIT_MS)) != pdTRUE) return;
    s_ch[ch].min_per_window = 0;
    xSemaphoreGive(s_lock);
}

void app_health_record(app_event_kind_t kind, const char *message)
{
    if (s_lock == NULL || message == NULL) return;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(HEALTH_LOCK_WAIT_MS)) != pdTRUE) return;
    event_t *e = &s_events[s_event_head];
    e->at_ms = now_ms();
    e->kind = kind;
    strlcpy(e->message, message, sizeof(e->message));
    s_event_head = (s_event_head + 1) % EVENT_CAP;
    if (s_event_count < EVENT_CAP) s_event_count++;
    s_event_total++;
    xSemaphoreGive(s_lock);
}

char *app_health_tasks_json(void)
{
    if (s_lock == NULL) return NULL;
    uint32_t t = now_ms();
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "window_ms", WINDOW_MS);
    cJSON *arr = cJSON_CreateArray();

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(HEALTH_LOCK_WAIT_MS)) != pdTRUE) {
        cJSON_AddStringToObject(root, "error", "health lock busy");
        cJSON_AddItemToObject(root, "channels", arr);
        char *json = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return json;
    }
    for (int i = 0; i < APP_CH_COUNT; ++i) {
        channel_t *ch = &s_ch[i];
        roll(ch, t);
        uint32_t delta = 0;
        for (int b = 0; b < BUCKETS; ++b) delta += ch->buckets[b];
        cJSON *row = cJSON_CreateObject();
        cJSON_AddStringToObject(row, "name", ch->name);
        cJSON_AddNumberToObject(row, "delta", delta);
        cJSON_AddNumberToObject(row, "min_per_window", ch->min_per_window);
        cJSON_AddBoolToObject(row, "stale", delta < ch->min_per_window);
        cJSON_AddItemToArray(arr, row);
    }
    xSemaphoreGive(s_lock);

    cJSON_AddItemToObject(root, "channels", arr);

    /* Stack headroom per monitored task (bytes): catches tasks creeping
     * toward the kind of overflow that took app_time down. */
    static const char *const k_tasks[] = {
        "app_sup", "app_avatar", "app_head", "app_input", "app_ir",
        "app_mdns", "app_time", "chime", "sensors", "audio_play",
        "audio_rx", "wake_word", "sidecar",
        "reminders", "console", "ota_trial", "httpd", "ws_state",
        "net_watch", "web_guard", "rescue", "camera",
    };
    cJSON *stacks = cJSON_CreateArray();
    for (size_t i = 0; i < sizeof(k_tasks) / sizeof(k_tasks[0]); ++i) {
        TaskHandle_t th = xTaskGetHandle(k_tasks[i]);
        if (th == NULL) continue;
        cJSON *row = cJSON_CreateObject();
        cJSON_AddStringToObject(row, "name", k_tasks[i]);
        cJSON_AddNumberToObject(row, "free_bytes",
                                (double)uxTaskGetStackHighWaterMark(th) * sizeof(StackType_t));
        cJSON_AddItemToArray(stacks, row);
    }
    cJSON_AddItemToObject(root, "task_stacks", stacks);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

bool app_health_poll_window(char *stale_names, size_t cap)
{
    if (s_lock == NULL) return false;
    uint32_t t = now_ms();
    bool any = false;
    if (stale_names != NULL && cap > 0) stale_names[0] = '\0';

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(HEALTH_LOCK_WAIT_MS)) != pdTRUE) return false;
    for (int i = 0; i < APP_CH_COUNT; ++i) {
        channel_t *ch = &s_ch[i];
        roll(ch, t);
        uint32_t delta = 0;
        for (int b = 0; b < BUCKETS; ++b) delta += ch->buckets[b];
        if (delta < ch->min_per_window) {
            any = true;
            if (stale_names != NULL && cap > 0) {
                size_t used = strlen(stale_names);
                if (used + 1 < cap) {
                    snprintf(stale_names + used, cap - used, "%s%s",
                             used > 0 ? "," : "", ch->name);
                }
            }
        }
    }
    xSemaphoreGive(s_lock);
    return any;
}

char *app_health_events_json(void)
{
    if (s_lock == NULL) return NULL;
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(HEALTH_LOCK_WAIT_MS)) != pdTRUE) {
        cJSON_AddNumberToObject(root, "total", 0);
        cJSON_AddItemToObject(root, "events", arr);
        cJSON_AddStringToObject(root, "error", "health lock busy");
        char *json = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return json;
    }
    cJSON_AddNumberToObject(root, "total", s_event_total);
    for (int i = 0; i < s_event_count; ++i) {
        int idx = (s_event_head - s_event_count + i + EVENT_CAP) % EVENT_CAP;
        const event_t *e = &s_events[idx];
        cJSON *row = cJSON_CreateObject();
        cJSON_AddNumberToObject(row, "at_ms", e->at_ms);
        cJSON_AddStringToObject(row, "kind",
                                e->kind == APP_EVENT_LIFECYCLE ? "lifecycle" :
                                e->kind == APP_EVENT_CONTROL ? "control" : "warn");
        cJSON_AddStringToObject(row, "message", e->message);
        cJSON_AddItemToArray(arr, row);
    }
    xSemaphoreGive(s_lock);

    cJSON_AddItemToObject(root, "events", arr);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}
