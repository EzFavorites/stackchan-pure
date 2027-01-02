#include "app_core.h"
#include "app_audio.h"
#include "app_avatar.h"
#include "app_boot.h"
#include "app_ota.h"
#include "app_head.h"
#include "app_health.h"
#include "app_runtime.h"
#include "app_sensors.h"
#include "app_settings.h"
#include "app_sidecar.h"
#include "app_time.h"
#include "bsp_cores3.h"

#include <cJSON.h>
#include <esp_app_desc.h>
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "app/core";

static bool s_net_connected;
static char s_net_ip[16] = "0.0.0.0";
static uint32_t s_reply_seq;

/* --- reminders ------------------------------------------------------- */
#define REMINDER_MAX 16
#define REMINDER_HORIZON_SECS 432000u
typedef struct {
    bool used;
    uint32_t id;
    uint32_t deadline_ms;
    bool is_motion;
    char payload[32];
} reminder_t;

static reminder_t s_reminders[REMINDER_MAX];
static uint32_t s_next_reminder_id = 1;

static void reminder_task(void *arg)
{
    (void)arg;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(200));
        uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
        for (int i = 0; i < REMINDER_MAX; ++i) {
            if (!s_reminders[i].used) continue;
            if ((int32_t)(now - s_reminders[i].deadline_ms) < 0) continue;
            reminder_t r = s_reminders[i];
            s_reminders[i].used = false;
            if (r.is_motion) {
                app_avatar_play_motion(r.payload);
            } else {
                char loc[16] = "en";
                app_settings_t cfg;
                if (app_settings_get(&cfg) == ESP_OK && cfg.speech_locale[0] != '\0') {
                    strlcpy(loc, cfg.speech_locale, sizeof(loc));
                }
                app_audio_play_phrase(r.payload, loc);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Vocabulary validation                                               */
/* ------------------------------------------------------------------ */
bool app_core_valid_emotion(const char *v)
{
    if (v == NULL) return false;
    static const char *const k[] = {
        "neutral", "happy", "sad", "sleepy", "surprised", "angry", "doubt",
        "boring", "hi", "loved", "curious", "confused", "mad",
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i) {
        if (strcmp(v, k[i]) == 0) return true;
    }
    return false;
}

bool app_core_valid_decorator(const char *v)
{
    if (v == NULL) return false;
    static const char *const k[] = {
        "heart", "sweat", "dizzy", "ear", "pairing", "angry", "shy", "thinking",
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i) {
        if (strcmp(v, k[i]) == 0) return true;
    }
    return false;
}

bool app_core_valid_motion(const char *v)
{
    return v != NULL && (strcmp(v, "greet") == 0 || strcmp(v, "nod") == 0 ||
                         strcmp(v, "shake") == 0 || strcmp(v, "laugh") == 0);
}

/* Apply the persisted LCD / backlight / camera-follow controls. The LCD
 * enable edge is handled inside app_avatar_set_lcd_enabled (dirty invalidation);
 * the backlight write here keeps the AXP2101 regulator in sync with the
 * LCD switch. */
static void apply_display_controls(const app_settings_t *cfg)
{
    app_avatar_set_lcd_enabled(cfg->lcd_enabled);
    app_avatar_set_camera_follow(cfg->camera_follow_enabled);
    int bl = cfg->lcd_backlight;
    if (bl < 0) bl = 0;
    if (bl > 100) bl = 100;
    /* lcd_enabled=false must leave the panel dark. */
    bsp_power_set_backlight(cfg->lcd_enabled ? (uint8_t)bl : 0);
}

static void on_body_touch(uint8_t left, uint8_t centre, uint8_t right)
{
    (void)left;
    (void)centre;
    (void)right;
    if (app_avatar_is_sleeping()) {
        app_core_wake();
    }
}

esp_err_t app_core_init(void)
{
    app_settings_t cfg;
    if (app_settings_loaded() && app_settings_get(&cfg) == ESP_OK) {
        app_head_set_auto_torque_release_ms(cfg.auto_torque_release_ms);
        bsp_servo_set_trims(cfg.pan_trim_deg, cfg.tilt_trim_deg);
        app_head_set_enabled(cfg.servo_enabled);
        apply_display_controls(&cfg);
    }
    app_runtime_state_t rt;
    app_runtime_get(&rt);
    app_head_set_offsets(rt.yaw_offset_deg, rt.tilt_offset_deg);
    app_avatar_reload_flags();
    app_sensors_set_body_touch_cb(on_body_touch);
    app_sidecar_set_reply_cb(app_core_set_last_reply);
    memset(s_reminders, 0, sizeof(s_reminders));
    /* Stack to PSRAM (fallback INTERNAL) so BLE's 56 KiB boot reserve holds:
     * reminder playback goes through audio/avatar, no flash write. */
    if (xTaskCreatePinnedToCoreWithCaps(reminder_task, "reminders", 4096, NULL, 3, NULL,
                                        tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (xTaskCreatePinnedToCoreWithCaps(reminder_task, "reminders", 4096, NULL, 3, NULL,
                                            tskNO_AFFINITY,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            ESP_LOGW(TAG, "reminder task failed to start");
        }
    }
    return ESP_OK;
}

void app_core_set_net_state(bool connected, const char *ip)
{
    s_net_connected = connected;
    if (ip != NULL && ip[0] != '\0') strlcpy(s_net_ip, ip, sizeof(s_net_ip));
    else strlcpy(s_net_ip, "0.0.0.0", sizeof(s_net_ip));
}

/* ------------------------------------------------------------------ */
/* Commands                                                            */
/* ------------------------------------------------------------------ */
esp_err_t app_core_set_audio(int volume_pct, bool muted)
{
    if (volume_pct < 0 || volume_pct > 100) return ESP_ERR_INVALID_ARG;
    return app_settings_set_audio(volume_pct, muted);
}

esp_err_t app_core_set_volume(int volume_pct)
{
    app_settings_t cfg;
    if (app_settings_get(&cfg) != ESP_OK) return ESP_ERR_INVALID_STATE;
    return app_core_set_audio(volume_pct, cfg.muted);
}

esp_err_t app_core_set_muted(bool muted)
{
    app_settings_t cfg;
    if (app_settings_get(&cfg) != ESP_OK) return ESP_ERR_INVALID_STATE;
    return app_core_set_audio(cfg.volume_pct, muted);
}

esp_err_t app_core_set_emotion(const char *emotion, uint32_t hold_ms)
{
    if (!app_core_valid_emotion(emotion)) return ESP_ERR_INVALID_ARG;
    app_avatar_set_emotion(emotion, hold_ms);
    return ESP_OK;
}

esp_err_t app_core_look_at(float pan_deg, float tilt_deg, uint32_t hold_ms)
{
    if (!isfinite(pan_deg) || !isfinite(tilt_deg)) return ESP_ERR_INVALID_ARG;
    app_head_look_at(pan_deg, tilt_deg, hold_ms);
    return ESP_OK;
}

esp_err_t app_core_look_at_point(float x, float y, float z, uint32_t hold_ms)
{
    if (!isfinite(x) || !isfinite(y) || !isfinite(z)) return ESP_ERR_INVALID_ARG;
    float planar_sq = x * x + z * z;
    float radial_sq = planar_sq + y * y;
    if (radial_sq < 1e-6f) return ESP_ERR_INVALID_ARG;
    const float rad2deg = 57.29577951308232f;
    float pan = atan2f(x, z) * rad2deg;
    float tilt = atan2f(y, sqrtf(planar_sq)) * rad2deg;
    app_head_look_at(pan, tilt, hold_ms);
    return ESP_OK;
}

esp_err_t app_core_face_target(float x, float y, uint32_t hold_ms)
{
    if (!isfinite(x) || !isfinite(y)) return ESP_ERR_INVALID_ARG;
    if (x < -1.0f || x > 1.0f || y < -1.0f || y > 1.0f) return ESP_ERR_INVALID_ARG;
    /* HALF_FOV_H_DEG=31.0 / HALF_FOV_V_DEG=24.5 from stackchan-core::perception. */
    float pan = x * 31.0f;
    float tilt = -y * 24.5f;
    app_head_look_at(pan, tilt, hold_ms);
    return ESP_OK;
}

esp_err_t app_core_set_mood(const char *mood)
{
    if (!app_runtime_valid_mood(mood)) return ESP_ERR_INVALID_ARG;
    app_runtime_set_mood(mood);
    app_avatar_set_mood(mood);
    return ESP_OK;
}

esp_err_t app_core_set_palette(const char *palette)
{
    if (!app_runtime_valid_palette(palette)) return ESP_ERR_INVALID_ARG;
    app_runtime_set_palette(palette);
    app_avatar_set_palette(palette);
    return ESP_OK;
}

esp_err_t app_core_set_geometry(const char *geometry)
{
    if (!app_runtime_valid_face_geometry(geometry)) return ESP_ERR_INVALID_ARG;
    app_runtime_set_face_geometry(geometry);
    app_avatar_set_geometry(geometry);
    return ESP_OK;
}

esp_err_t app_core_set_head_offsets(float yaw_offset_deg, float tilt_offset_deg)
{
    if (!isfinite(yaw_offset_deg) || !isfinite(tilt_offset_deg)) return ESP_ERR_INVALID_ARG;
    if (fabsf(yaw_offset_deg) > APP_HEAD_OFFSET_LIMIT_DEG ||
        fabsf(tilt_offset_deg) > APP_HEAD_OFFSET_LIMIT_DEG) {
        return ESP_ERR_INVALID_ARG;
    }
    app_runtime_set_head_offsets(yaw_offset_deg, tilt_offset_deg);
    app_head_set_offsets(yaw_offset_deg, tilt_offset_deg);
    return ESP_OK;
}

esp_err_t app_core_play_motion(const char *motion)
{
    if (!app_core_valid_motion(motion)) return ESP_ERR_INVALID_ARG;
    return app_avatar_play_motion(motion) ? ESP_OK : ESP_FAIL;
}

esp_err_t app_core_play_dance(const app_dance_kf_t *frames, size_t count)
{
    return app_avatar_play_dance(frames, count);
}

/* --- POST /dance + MCP play_dance JSON parser ------------------------ */
static bool only_keys(const cJSON *obj, const char *const *allowed, size_t n)
{
    const cJSON *it = NULL;
    cJSON_ArrayForEach(it, obj) {
        if (it->string == NULL) return false;
        bool ok = false;
        for (size_t i = 0; i < n; ++i) {
            if (strcmp(it->string, allowed[i]) == 0) { ok = true; break; }
        }
        if (!ok) return false;
    }
    return true;
}

esp_err_t app_core_play_dance_json(const char *body)
{
    if (body == NULL) return ESP_ERR_INVALID_ARG;
    cJSON *root = cJSON_Parse(body);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }
    static const char *const top_keys[] = {"keyframes"};
    if (!only_keys(root, top_keys, 1)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "keyframes");
    if (!cJSON_IsArray(arr)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }
    int n = cJSON_GetArraySize(arr);
    if (n <= 0 || n > APP_DANCE_MAX_KEYFRAMES) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }
    app_dance_kf_t *frames = calloc((size_t)n, sizeof(app_dance_kf_t));
    if (frames == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    static const char *const kf_keys[] = {
        "at_ms", "pan_deg", "tilt_deg", "emotion", "decorator", "r", "g", "b",
    };
    bool ok = true;
    int32_t prev_at = -1;
    for (int i = 0; i < n && ok; ++i) {
        cJSON *kf = cJSON_GetArrayItem(arr, i);
        if (!cJSON_IsObject(kf) || !only_keys(kf, kf_keys, sizeof(kf_keys) / sizeof(kf_keys[0]))) {
            ok = false;
            break;
        }
        app_dance_kf_t *out = &frames[i];
        cJSON *at = cJSON_GetObjectItemCaseSensitive(kf, "at_ms");
        if (!cJSON_IsNumber(at) || at->valuedouble < 0 || at->valuedouble > 4294967295.0) {
            ok = false;
            break;
        }
        out->at_ms = (uint32_t)at->valuedouble;
        if (prev_at >= 0 && (int32_t)out->at_ms < prev_at) { ok = false; break; }
        prev_at = (int32_t)out->at_ms;

        cJSON *pan = cJSON_GetObjectItemCaseSensitive(kf, "pan_deg");
        if (pan != NULL) {
            if (!cJSON_IsNumber(pan) || !isfinite(pan->valuedouble)) { ok = false; break; }
            out->has_pan = 1;
            out->pan_deg = (float)pan->valuedouble;
        }
        cJSON *tilt = cJSON_GetObjectItemCaseSensitive(kf, "tilt_deg");
        if (tilt != NULL) {
            if (!cJSON_IsNumber(tilt) || !isfinite(tilt->valuedouble)) { ok = false; break; }
            out->has_tilt = 1;
            out->tilt_deg = (float)tilt->valuedouble;
        }
        cJSON *emo = cJSON_GetObjectItemCaseSensitive(kf, "emotion");
        if (emo != NULL) {
            if (!cJSON_IsString(emo) || !app_core_valid_emotion(emo->valuestring)) { ok = false; break; }
            out->has_emotion = 1;
            strlcpy(out->emotion, emo->valuestring, sizeof(out->emotion));
        }
        cJSON *dec = cJSON_GetObjectItemCaseSensitive(kf, "decorator");
        if (dec != NULL) {
            if (!cJSON_IsString(dec) || !app_core_valid_decorator(dec->valuestring)) { ok = false; break; }
            out->has_decorator = 1;
            strlcpy(out->decorator, dec->valuestring, sizeof(out->decorator));
        }
        cJSON *r = cJSON_GetObjectItemCaseSensitive(kf, "r");
        cJSON *g = cJSON_GetObjectItemCaseSensitive(kf, "g");
        cJSON *b = cJSON_GetObjectItemCaseSensitive(kf, "b");
        bool any_rgb = r != NULL || g != NULL || b != NULL;
        bool all_rgb = r != NULL && g != NULL && b != NULL;
        if (any_rgb && !all_rgb) { ok = false; break; }
        if (all_rgb) {
            if (!cJSON_IsNumber(r) || !cJSON_IsNumber(g) || !cJSON_IsNumber(b) ||
                r->valuedouble < 0 || r->valuedouble > 255 ||
                g->valuedouble < 0 || g->valuedouble > 255 ||
                b->valuedouble < 0 || b->valuedouble > 255) {
                ok = false;
                break;
            }
            out->has_rgb = 1;
            out->r = (uint8_t)r->valuedouble;
            out->g = (uint8_t)g->valuedouble;
            out->b = (uint8_t)b->valuedouble;
        }
    }
    cJSON_Delete(root);
    if (!ok) {
        free(frames);
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = app_avatar_play_dance(frames, (size_t)n);
    free(frames);
    return err;
}
esp_err_t app_core_apply_settings(void)
{
    app_settings_t cfg;
    if (app_settings_loaded() && app_settings_get(&cfg) == ESP_OK) {
        app_head_set_auto_torque_release_ms(cfg.auto_torque_release_ms);
        bsp_servo_set_trims(cfg.pan_trim_deg, cfg.tilt_trim_deg);
        app_head_set_enabled(cfg.servo_enabled);
        apply_display_controls(&cfg);
    }
    app_avatar_reload_flags();
    app_time_on_settings_changed();
    return ESP_OK;
}

esp_err_t app_core_sleep(void)
{
    app_audio_stop();
    app_avatar_set_sleeping(true);
    app_head_set_sleeping(true);
    uint16_t zeros[BSP_PY32_LED_COUNT] = {0};
    bsp_py32_set_leds(zeros, BSP_PY32_LED_COUNT);
    app_health_record(APP_EVENT_CONTROL, "sleep");
    return ESP_OK;
}

esp_err_t app_core_wake(void)
{
    app_avatar_set_sleeping(false);
    app_head_set_sleeping(false);
    app_head_set_torque(true);
    app_health_record(APP_EVENT_CONTROL, "wake");
    return ESP_OK;
}

esp_err_t app_core_reset(void)
{
    app_avatar_reset_holds();
    return ESP_OK;
}

esp_err_t app_core_push_toast(const char *level, const char *message)
{
    if (level == NULL) return ESP_ERR_INVALID_ARG;
    if (strcmp(level, "info") != 0 && strcmp(level, "warn") != 0 &&
        strcmp(level, "error") != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    app_avatar_push_toast(level, message ? message : "");
    return ESP_OK;
}

esp_err_t app_core_set_camera_mode(bool enabled)
{
    bool prev = app_avatar_camera_mode();
    app_avatar_set_camera_mode(enabled);
    if (prev != enabled) {
        /* Mirror Rust: the entered/exited chirp plays on the mode edge. */
        app_audio_play_phrase(enabled ? "camera_mode_entered_chirp"
                                      : "camera_mode_exited_chirp", "en");
    }
    app_health_record(APP_EVENT_CONTROL, enabled ? "camera mode on" : "camera mode off");
    return ESP_OK;
}

esp_err_t app_core_listen(uint32_t duration_ms)
{
    app_avatar_start_listen(duration_ms);
    app_audio_play_phrase("wake_chirp", "en");
    app_sidecar_trigger_listen(duration_ms);
    return ESP_OK;
}

esp_err_t app_core_pair(uint32_t duration_ms)
{
    app_avatar_enter_pairing(duration_ms);
    return ESP_OK;
}

esp_err_t app_core_enter_thinking(uint32_t hold_ms)
{
    app_avatar_enter_thinking(hold_ms);
    return ESP_OK;
}

esp_err_t app_core_exit_thinking(void)
{
    app_avatar_exit_thinking();
    return ESP_OK;
}

void app_core_set_last_reply(bool ok, const char *text)
{
    s_reply_seq++;
    app_avatar_set_last_reply(ok, s_reply_seq, text ? text : "");
}

bool app_core_valid_phrase(const char *v)
{
    return v != NULL &&
           (strcmp(v, "greeting") == 0 || strcmp(v, "acknowledge_name") == 0 ||
            strcmp(v, "battery_low") == 0);
}

static esp_err_t reminder_add(uint32_t fire_in_secs, bool is_motion, const char *payload,
                              uint32_t *out_id)
{
    if (fire_in_secs < 1 || fire_in_secs > REMINDER_HORIZON_SECS) return ESP_ERR_INVALID_ARG;
    for (int i = 0; i < REMINDER_MAX; ++i) {
        if (s_reminders[i].used) continue;
        s_reminders[i].used = true;
        s_reminders[i].id = s_next_reminder_id++;
        s_reminders[i].deadline_ms = (uint32_t)(esp_timer_get_time() / 1000) + fire_in_secs * 1000u;
        s_reminders[i].is_motion = is_motion;
        strlcpy(s_reminders[i].payload, payload, sizeof(s_reminders[i].payload));
        if (out_id != NULL) *out_id = s_reminders[i].id;
        return ESP_OK;
    }
    return ESP_ERR_NO_MEM;
}

esp_err_t app_core_reminder_add_phrase(uint32_t fire_in_secs, const char *phrase, uint32_t *out_id)
{
    if (!app_core_valid_phrase(phrase)) return ESP_ERR_INVALID_ARG;
    return reminder_add(fire_in_secs, false, phrase, out_id);
}

esp_err_t app_core_reminder_add_motion(uint32_t fire_in_secs, const char *motion, uint32_t *out_id)
{
    if (!app_core_valid_motion(motion)) return ESP_ERR_INVALID_ARG;
    return reminder_add(fire_in_secs, true, motion, out_id);
}

bool app_core_reminder_cancel(uint32_t id)
{
    for (int i = 0; i < REMINDER_MAX; ++i) {
        if (s_reminders[i].used && s_reminders[i].id == id) {
            s_reminders[i].used = false;
            return true;
        }
    }
    return false;
}

char *app_core_reminders_json(void)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < REMINDER_MAX; ++i) {
        if (!s_reminders[i].used) continue;
        cJSON *e = cJSON_CreateObject();
        int32_t remaining = (int32_t)(s_reminders[i].deadline_ms - now);
        cJSON_AddNumberToObject(e, "id", s_reminders[i].id);
        cJSON_AddNumberToObject(e, "fire_in_secs", remaining > 0 ? remaining / 1000 : 0);
        if (s_reminders[i].is_motion) {
            cJSON_AddStringToObject(e, "motion", s_reminders[i].payload);
        } else {
            cJSON_AddStringToObject(e, "phrase", s_reminders[i].payload);
        }
        cJSON_AddItemToArray(arr, e);
    }
    cJSON_AddItemToObject(root, "reminders", arr);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

/* ------------------------------------------------------------------ */
/* JSON body builders                                                  */
/* ------------------------------------------------------------------ */
static uint32_t uptime_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

char *app_core_state_json(void)
{
    app_avatar_snapshot_t av;
    app_avatar_get(&av);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "emotion", av.emotion);
    cJSON_AddStringToObject(root, "mood", av.mood);
    cJSON_AddStringToObject(root, "face_geometry", av.face_geometry);
    if (av.decorator[0] != '\0') cJSON_AddStringToObject(root, "decorator", av.decorator);
    else cJSON_AddNullToObject(root, "decorator");

    float pan = 0.0f, tilt = 0.0f;
    app_head_get_target(&pan, &tilt);
    cJSON *pose = cJSON_CreateObject();
    cJSON_AddNumberToObject(pose, "pan_deg", roundf(pan * 100.0f) / 100.0f);
    cJSON_AddNumberToObject(pose, "tilt_deg", roundf(tilt * 100.0f) / 100.0f);
    cJSON_AddItemToObject(root, "head_pose", pose);

    bool actual_valid = false;
    float actual_pan = 0.0f, actual_tilt = 0.0f;
    app_head_get_actual(&actual_valid, &actual_pan, &actual_tilt);
    if (actual_valid) {
        cJSON *actual = cJSON_CreateObject();
        cJSON_AddNumberToObject(actual, "pan_deg",
                                roundf(actual_pan * 100.0f) / 100.0f);
        cJSON_AddNumberToObject(actual, "tilt_deg",
                                roundf(actual_tilt * 100.0f) / 100.0f);
        cJSON_AddItemToObject(root, "head_actual", actual);
    } else {
        cJSON_AddNullToObject(root, "head_actual");
    }

    cJSON *battery = cJSON_CreateObject();
    int pct = app_sensors_battery_percent();
    if (pct >= 0) cJSON_AddNumberToObject(battery, "percent", pct);
    else cJSON_AddNullToObject(battery, "percent");
    /* AXP2101 VBAT ADC (1 mV/LSB, REG 0x34/0x35); -1 means no valid
     * reading cached yet, so report null instead of inventing a source. */
    int mv = app_sensors_battery_voltage_mv();
    if (mv >= 0) cJSON_AddNumberToObject(battery, "voltage_mv", mv);
    else cJSON_AddNullToObject(battery, "voltage_mv");
    cJSON_AddItemToObject(root, "battery", battery);

    cJSON *wifi = cJSON_CreateObject();
    cJSON_AddBoolToObject(wifi, "connected", s_net_connected);
    if (strcmp(s_net_ip, "0.0.0.0") != 0) cJSON_AddStringToObject(wifi, "ip", s_net_ip);
    else cJSON_AddNullToObject(wifi, "ip");
    cJSON_AddItemToObject(root, "wifi", wifi);

    cJSON *audio = cJSON_CreateObject();
    cJSON_AddNumberToObject(audio, "volume_pct", bsp_audio_volume_pct());
    cJSON_AddBoolToObject(audio, "muted", bsp_audio_muted());
    cJSON_AddItemToObject(root, "audio", audio);

    cJSON_AddBoolToObject(root, "camera_mode", av.camera_mode);
    if (av.has_last_reply) {
        cJSON *lr = cJSON_CreateObject();
        cJSON_AddBoolToObject(lr, "ok", av.last_reply_ok);
        cJSON_AddNumberToObject(lr, "seq", av.last_reply_seq);
        cJSON_AddStringToObject(lr, "text", av.last_reply_text);
        cJSON_AddItemToObject(root, "last_reply", lr);
    } else {
        cJSON_AddNullToObject(root, "last_reply");
    }

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

char *app_core_health_json(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "uptime_ms", (double)uptime_ms());
    const esp_app_desc_t *desc = esp_app_get_description();
    cJSON_AddStringToObject(root, "version", desc != NULL ? desc->version : "unknown");
    cJSON_AddNumberToObject(root, "free_heap_bytes", (double)esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "internal_free_bytes",
                            (double)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(root, "internal_min_free_bytes",
                            (double)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(root, "crash_streak", (double)app_boot_crash_streak());
    int ota_slot = app_ota_running_slot();
    if (ota_slot >= 0) cJSON_AddNumberToObject(root, "ota_slot", ota_slot);
    else cJSON_AddNullToObject(root, "ota_slot");
    const char *img = "unknown";
    switch (app_ota_boot_image()) {
    case APP_OTA_IMG_CONFIRMED: img = "confirmed"; break;
    case APP_OTA_IMG_TRIAL: img = "trial"; break;
    default: img = "unknown"; break;
    }
    cJSON_AddStringToObject(root, "ota_image", img);
    app_avatar_blit_stats_t bs;
    app_avatar_get_blit_stats(&bs);
    if (bs.bytes > 0) {
        cJSON *blit = cJSON_CreateObject();
        cJSON_AddNumberToObject(blit, "bands", bs.bands);
        cJSON_AddNumberToObject(blit, "bytes", bs.bytes);
        cJSON_AddNumberToObject(blit, "us", bs.us);
        cJSON_AddBoolToObject(blit, "full", bs.full);
        cJSON_AddItemToObject(root, "display_blit", blit);
    }
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

static void add_sensor_fields(cJSON *root, const app_sensors_snapshot_t *s)
{
    if (s->imu_valid) {
        cJSON *imu = cJSON_CreateObject();
        cJSON_AddItemToObject(imu, "accel_g", cJSON_CreateFloatArray(s->accel_g, 3));
        cJSON_AddItemToObject(imu, "gyro_dps", cJSON_CreateFloatArray(s->gyro_dps, 3));
        cJSON_AddItemToObject(root, "imu", imu);
    } else {
        cJSON_AddNullToObject(root, "imu");
    }
    if (s->ambient_valid) cJSON_AddNumberToObject(root, "ambient_lux", s->ambient_lux);
    else cJSON_AddNullToObject(root, "ambient_lux");
    cJSON_AddNumberToObject(root, "audio_rms", s->audio_rms);
    if (s->body_touch_valid) {
        cJSON *touch = cJSON_CreateObject();
        cJSON_AddNumberToObject(touch, "left", s->body_touch[0]);
        cJSON_AddNumberToObject(touch, "centre", s->body_touch[1]);
        cJSON_AddNumberToObject(touch, "right", s->body_touch[2]);
        cJSON_AddItemToObject(root, "body_touch", touch);
    } else {
        cJSON_AddNullToObject(root, "body_touch");
    }
}

char *app_core_sensors_json(void)
{
    app_sensors_snapshot_t snap;
    if (app_sensors_get(&snap) != ESP_OK) return NULL;
    cJSON *root = cJSON_CreateObject();
    add_sensor_fields(root, &snap);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

char *app_core_sensor_history_json(void)
{
    static app_sensors_snapshot_t hist[APP_SENSOR_HISTORY_CAP] EXT_RAM_BSS_ATTR;
    static uint32_t ages[APP_SENSOR_HISTORY_CAP];
    int n = app_sensors_get_history(hist, ages, APP_SENSOR_HISTORY_CAP);

    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n; ++i) {
        cJSON *entry = cJSON_CreateObject();
        cJSON_AddNumberToObject(entry, "age_secs", ages[i]);
        add_sensor_fields(entry, &hist[i]);
        cJSON_AddItemToArray(arr, entry);
    }
    cJSON_AddItemToObject(root, "history", arr);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

char *app_core_tasks_json(void)
{
    return app_health_tasks_json();
}

char *app_core_events_json(void)
{
    return app_health_events_json();
}

char *app_core_boot_mode_json(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "mode", app_boot_is_recovery() ? "recovery" : "normal");
    cJSON_AddNumberToObject(root, "crash_streak", app_boot_crash_streak());
    cJSON_AddNumberToObject(root, "uptime_s", uptime_ms() / 1000);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

char *app_core_hardware_status_json(void)
{
    bsp_servo_power_status_t st;
    bsp_py32_get_servo_power_status(&st);
    cJSON *root = cJSON_CreateObject();
    cJSON *sp = cJSON_CreateObject();
    cJSON_AddBoolToObject(sp, "enabled", st.enabled);
    cJSON_AddNumberToObject(sp, "attempts", st.attempts);
    cJSON_AddBoolToObject(sp, "settled", st.settled);
    cJSON_AddItemToObject(root, "servo_power", sp);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

char *app_core_head_offsets_json(void)
{
    float yaw = 0.0f, tilt = 0.0f;
    app_head_get_offsets(&yaw, &tilt);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "yaw_offset_deg", roundf(yaw * 1000.0f) / 1000.0f);
    cJSON_AddNumberToObject(root, "tilt_offset_deg", roundf(tilt * 1000.0f) / 1000.0f);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}
