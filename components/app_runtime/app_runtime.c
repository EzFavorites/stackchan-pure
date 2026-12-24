#include "app_runtime.h"
#include "app_settings.h"
#include "bsp_sd.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "app/runtime";

#define RUNTIME_BUF_SIZE 512

static app_runtime_state_t s_state;
static SemaphoreHandle_t s_lock;
static bool s_ready;

bool app_runtime_valid_palette(const char *v)
{
    return v != NULL &&
           (strcmp(v, "default") == 0 || strcmp(v, "dark") == 0 ||
            strcmp(v, "cute") == 0 || strcmp(v, "dog") == 0);
}

bool app_runtime_valid_mood(const char *v)
{
    return v != NULL &&
           (strcmp(v, "neutral") == 0 || strcmp(v, "calm") == 0 ||
            strcmp(v, "playful") == 0 || strcmp(v, "focus") == 0 ||
            strcmp(v, "sleepy") == 0);
}

bool app_runtime_valid_face_geometry(const char *v)
{
    return v != NULL &&
           (strcmp(v, "default") == 0 || strcmp(v, "chibi") == 0 ||
            strcmp(v, "wide") == 0 || strcmp(v, "sleepy") == 0);
}

static void defaults(app_runtime_state_t *s)
{
    memset(s, 0, sizeof(*s));
    strlcpy(s->palette, "default", sizeof(s->palette));
    strlcpy(s->mood, "neutral", sizeof(s->mood));
    strlcpy(s->face_geometry, "default", sizeof(s->face_geometry));
    s->yaw_offset_deg = 0.0f;
    s->tilt_offset_deg = 0.0f;
}

/* Tolerant parser: unknown keys skipped, bad values fall back. */
static void parse_runtime(const char *text, app_runtime_state_t *s)
{
    char line[RUNTIME_BUF_SIZE];
    const char *p = text;
    while (*p != '\0') {
        const char *nl = strchr(p, '\n');
        size_t len = nl != NULL ? (size_t)(nl - p) : strlen(p);
        if (len >= sizeof(line)) len = sizeof(line) - 1;
        memcpy(line, p, len);
        line[len] = '\0';
        p = nl != NULL ? nl + 1 : p + strlen(p);

        char *semi = line;
        while (*semi == ' ' || *semi == '\t' || *semi == '\r') semi++;
        char *eq = strchr(semi, '=');
        if (eq == NULL) continue;
        *eq = '\0';
        char *key = semi;
        char *val = eq + 1;
        /* trim key end and value */
        char *ke = key + strlen(key);
        while (ke > key && (ke[-1] == ' ' || ke[-1] == '\t')) *--ke = '\0';
        while (*val == ' ' || *val == '\t') val++;
        char *ve = val + strlen(val);
        while (ve > val && (ve[-1] == ' ' || ve[-1] == '\t' || ve[-1] == '\r')) *--ve = '\0';

        if (strcmp(key, "palette") == 0 && app_runtime_valid_palette(val)) {
            strlcpy(s->palette, val, sizeof(s->palette));
        } else if (strcmp(key, "mood") == 0 && app_runtime_valid_mood(val)) {
            strlcpy(s->mood, val, sizeof(s->mood));
        } else if (strcmp(key, "face_geometry") == 0 && app_runtime_valid_face_geometry(val)) {
            strlcpy(s->face_geometry, val, sizeof(s->face_geometry));
        } else if (strcmp(key, "head_yaw_offset") == 0) {
            char *end = NULL;
            float v = strtof(val, &end);
            if (end != val) s->yaw_offset_deg = v;
        } else if (strcmp(key, "head_tilt_offset") == 0) {
            char *end = NULL;
            float v = strtof(val, &end);
            if (end != val) s->tilt_offset_deg = v;
        }
    }
}

static bool persist_locked(void)
{
    if (!bsp_sd_mounted()) {
        if (bsp_sd_mount() != ESP_OK) {
            ESP_LOGI(TAG, "no SD mounted — runtime change is RAM-only");
            return false;
        }
    }
    char buf[RUNTIME_BUF_SIZE];
    snprintf(buf, sizeof(buf),
             "palette=%s\nmood=%s\nface_geometry=%s\n"
             "head_yaw_offset=%.2f\nhead_tilt_offset=%.2f\n",
             s_state.palette, s_state.mood, s_state.face_geometry,
             s_state.yaw_offset_deg, s_state.tilt_offset_deg);
    esp_err_t err = bsp_sd_write_text_atomic(BSP_SD_RUNTIME_PATH, buf);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "runtime write failed: %s (cache updated, not persisted)",
                 esp_err_to_name(err));
        return false;
    }
    return true;
}

esp_err_t app_runtime_init(void)
{
    if (s_lock != NULL) return ESP_OK;
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) return ESP_ERR_NO_MEM;

    defaults(&s_state);
    char *text = calloc(1, RUNTIME_BUF_SIZE);
    if (text == NULL) return ESP_ERR_NO_MEM;

    esp_err_t err = bsp_sd_read_text(BSP_SD_RUNTIME_PATH, text, RUNTIME_BUF_SIZE, NULL);
    if (err == ESP_OK) {
        parse_runtime(text, &s_state);
        ESP_LOGI(TAG, "loaded %s (palette=%s mood=%s geometry=%s offsets=%.2f/%.2f)",
                 BSP_SD_RUNTIME_PATH, s_state.palette, s_state.mood,
                 s_state.face_geometry, s_state.yaw_offset_deg, s_state.tilt_offset_deg);
    } else {
        /* Seed appearance from STACKCHAN.RON; mood/offsets stay default. */
        app_settings_t cfg;
        if (app_settings_get(&cfg) == ESP_OK) {
            if (app_runtime_valid_palette(cfg.palette)) {
                strlcpy(s_state.palette, cfg.palette, sizeof(s_state.palette));
            }
            if (app_runtime_valid_face_geometry(cfg.face_geometry)) {
                strlcpy(s_state.face_geometry, cfg.face_geometry, sizeof(s_state.face_geometry));
            }
        }
        ESP_LOGI(TAG, "no %s — seeded from boot config (palette=%s geometry=%s)",
                 BSP_SD_RUNTIME_PATH, s_state.palette, s_state.face_geometry);
    }
    free(text);
    s_ready = true;
    return ESP_OK;
}

void app_runtime_get(app_runtime_state_t *out)
{
    if (out == NULL) return;
    if (s_lock == NULL) {
        defaults(out);
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_state;
    xSemaphoreGive(s_lock);
}

bool app_runtime_set_palette(const char *palette)
{
    if (!s_ready || !app_runtime_valid_palette(palette)) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_state.palette, palette, sizeof(s_state.palette));
    bool ok = persist_locked();
    xSemaphoreGive(s_lock);
    return ok;
}

bool app_runtime_set_mood(const char *mood)
{
    if (!s_ready || !app_runtime_valid_mood(mood)) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_state.mood, mood, sizeof(s_state.mood));
    bool ok = persist_locked();
    xSemaphoreGive(s_lock);
    return ok;
}

bool app_runtime_set_face_geometry(const char *geometry)
{
    if (!s_ready || !app_runtime_valid_face_geometry(geometry)) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_state.face_geometry, geometry, sizeof(s_state.face_geometry));
    bool ok = persist_locked();
    xSemaphoreGive(s_lock);
    return ok;
}

bool app_runtime_set_head_offsets(float yaw_offset_deg, float tilt_offset_deg)
{
    if (!s_ready) return false;
    if (yaw_offset_deg != yaw_offset_deg || tilt_offset_deg != tilt_offset_deg) return false;
    if (yaw_offset_deg < -30.0f || yaw_offset_deg > 30.0f) return false;
    if (tilt_offset_deg < -30.0f || tilt_offset_deg > 30.0f) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.yaw_offset_deg = yaw_offset_deg;
    s_state.tilt_offset_deg = tilt_offset_deg;
    bool ok = persist_locked();
    xSemaphoreGive(s_lock);
    return ok;
}
