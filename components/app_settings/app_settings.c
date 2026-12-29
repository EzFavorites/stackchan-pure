#include "app_settings.h"
#include "settings_ron.h"
#include "bsp_cores3.h"
#include "bsp_sd.h"

#include <cJSON.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "app/settings";
#define REDACTED "***"
#define RON_BUF_SIZE 4096
#define JSON_BUF_SIZE 4096
/* Transient SD mount/read retry at boot (M2): a single flaky read must not
 * permanently disable the head. A genuinely-absent card still fails every
 * attempt and falls through to the boot fail-safe. */
#define SETTINGS_READ_RETRIES    3
#define SETTINGS_RETRY_DELAY_MS  100

static app_settings_t s_cfg;
static SemaphoreHandle_t s_lock;
static bool s_loaded;

static cJSON *json_render(const app_settings_t *c, bool redact)
{
    cJSON *root = cJSON_CreateObject();

    cJSON *wifi = cJSON_CreateObject();
    cJSON_AddStringToObject(wifi, "ssid", c->ssid);
    cJSON_AddStringToObject(wifi, "psk", redact && c->psk[0] ? REDACTED : c->psk);
    cJSON_AddStringToObject(wifi, "country", c->country);
    cJSON_AddItemToObject(root, "wifi", wifi);

    cJSON *mdns = cJSON_CreateObject();
    cJSON_AddStringToObject(mdns, "hostname", c->hostname);
    cJSON_AddItemToObject(root, "mdns", mdns);

    cJSON *time = cJSON_CreateObject();
    cJSON_AddStringToObject(time, "tz", c->tz);
    cJSON *servers = cJSON_CreateArray();
    for (int i = 0; i < c->sntp_count; ++i) {
        cJSON_AddItemToArray(servers, cJSON_CreateString(c->sntp_servers[i]));
    }
    cJSON_AddItemToObject(time, "sntp_servers", servers);
    cJSON_AddItemToObject(root, "time", time);

    cJSON *auth = cJSON_CreateObject();
    cJSON_AddStringToObject(auth, "token", redact && c->token[0] ? REDACTED : c->token);
    cJSON_AddItemToObject(root, "auth", auth);

    cJSON *audio = cJSON_CreateObject();
    cJSON_AddNumberToObject(audio, "volume_pct", c->volume_pct);
    cJSON_AddBoolToObject(audio, "muted", c->muted);
    cJSON_AddItemToObject(root, "audio", audio);

    cJSON *tracker = cJSON_CreateObject();
    cJSON_AddNumberToObject(tracker, "fov_h_deg", c->fov_h_deg);
    cJSON_AddNumberToObject(tracker, "fov_v_deg", c->fov_v_deg);
    cJSON_AddNumberToObject(tracker, "target_smoothing_alpha", c->target_smoothing_alpha);
    cJSON_AddBoolToObject(tracker, "flip_x", c->flip_x);
    cJSON_AddBoolToObject(tracker, "flip_y", c->flip_y);
    cJSON_AddItemToObject(root, "tracker", tracker);

    cJSON *esp = cJSON_CreateObject();
    cJSON_AddBoolToObject(esp, "enabled", c->esp_now_enabled);
    cJSON_AddStringToObject(esp, "pmk_hex", redact && c->pmk_hex[0] ? REDACTED : c->pmk_hex);
    cJSON_AddStringToObject(esp, "peer_mac", c->peer_mac);
    cJSON_AddStringToObject(esp, "lmk_hex", redact && c->lmk_hex[0] ? REDACTED : c->lmk_hex);
    if (c->esp_now_channel >= 0) cJSON_AddNumberToObject(esp, "channel", c->esp_now_channel);
    else cJSON_AddNullToObject(esp, "channel");
    cJSON_AddNumberToObject(esp, "tx_rate_hz", c->tx_rate_hz);
    cJSON_AddItemToObject(root, "esp_now", esp);

    cJSON *behavior = cJSON_CreateObject();
    cJSON_AddBoolToObject(behavior, "soliloquy_enabled", c->soliloquy_enabled);
    cJSON_AddBoolToObject(behavior, "hourly_chime_enabled", c->hourly_chime_enabled);
    cJSON_AddBoolToObject(behavior, "battery_icon_enabled", c->battery_icon_enabled);
    cJSON_AddBoolToObject(behavior, "toast_overlay_enabled", c->toast_overlay_enabled);
    cJSON_AddBoolToObject(behavior, "led_enabled", c->led_enabled);
    cJSON_AddNumberToObject(behavior, "led_brightness", c->led_brightness);
    cJSON_AddBoolToObject(behavior, "lcd_enabled", c->lcd_enabled);
    cJSON_AddNumberToObject(behavior, "lcd_backlight", c->lcd_backlight);
    cJSON_AddBoolToObject(behavior, "camera_follow_enabled", c->camera_follow_enabled);
    cJSON_AddBoolToObject(behavior, "servo_enabled", c->servo_enabled);
    cJSON_AddNumberToObject(behavior, "auto_torque_release_ms", c->auto_torque_release_ms);
    cJSON_AddStringToObject(behavior, "audio_debug_udp_target", c->audio_debug_udp_target);
    cJSON_AddStringToObject(behavior, "agent_sidecar_url", c->agent_sidecar_url);
    cJSON_AddStringToObject(behavior, "agent_sidecar_token",
                            redact && c->agent_sidecar_token[0] ? REDACTED : c->agent_sidecar_token);
    cJSON_AddStringToObject(behavior, "follower_leader_hostname", c->follower_leader_hostname);
    cJSON_AddBoolToObject(behavior, "wake_word_enabled", c->wake_word_enabled);
    cJSON_AddStringToObject(behavior, "wake_word_model", c->wake_word_model);
    cJSON_AddStringToObject(behavior, "persona_name", c->persona_name);
    cJSON_AddStringToObject(behavior, "speech_locale", c->speech_locale);
    cJSON_AddItemToObject(root, "behavior", behavior);

    cJSON *head = cJSON_CreateObject();
    cJSON_AddNumberToObject(head, "pan_trim_deg", c->pan_trim_deg);
    cJSON_AddNumberToObject(head, "tilt_trim_deg", c->tilt_trim_deg);
    cJSON_AddItemToObject(root, "head", head);

    cJSON *appearance = cJSON_CreateObject();
    cJSON_AddStringToObject(appearance, "palette", c->palette);
    cJSON_AddStringToObject(appearance, "face_geometry", c->face_geometry);
    cJSON_AddItemToObject(root, "appearance", appearance);

    return root;
}

/* ------------------------------------------------------------------ */
/* JSON -> config merge (schema v1)                                    */
/* ------------------------------------------------------------------ */
static bool get_str(cJSON *obj, const char *key, char *out, size_t cap)
{
    cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsString(it)) return false;
    strlcpy(out, it->valuestring, cap);
    return true;
}

static void opt_str(cJSON *obj, const char *key, char *out, size_t cap)
{
    (void)get_str(obj, key, out, cap);
}

static void opt_bool(cJSON *obj, const char *key, bool *out)
{
    cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsBool(it)) *out = cJSON_IsTrue(it);
}

static void opt_int(cJSON *obj, const char *key, int *out)
{
    cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsNumber(it)) *out = it->valueint;
}

static void opt_u32(cJSON *obj, const char *key, uint32_t *out)
{
    cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsNumber(it) && it->valuedouble >= 0) *out = (uint32_t)it->valuedouble;
}

static void opt_float(cJSON *obj, const char *key, float *out)
{
    cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsNumber(it)) *out = (float)it->valuedouble;
}

/* Clamp a float field from a PUT body to [lo, hi]; rejects NaN / ±inf by
 * leaving the previous value in place (a non-finite FOV or trim would
 * otherwise propagate into the servo maths and drive the head into a
 * wall). */
static void opt_float_clamped(cJSON *obj, const char *key, float *out,
                              float lo, float hi)
{
    cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsNumber(it)) return;
    float v = (float)it->valuedouble;
    if (!isfinite(v)) return;
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    *out = v;
}

static bool merge_secret(const char *incoming, const char *current, char *out, size_t cap)
{
    if (strcmp(incoming, REDACTED) == 0) {
        strlcpy(out, current, cap);
    } else {
        strlcpy(out, incoming, cap);
    }
    return true;
}

/* Returns false on malformed/missing required fields (HTTP 400).
 * `out` is heap-allocated by the caller to keep the httpd task stack small. */
static bool merge_put(cJSON *body, const app_settings_t *cur, app_settings_t *out)
{
    if (!cJSON_IsObject(body)) return false;
    *out = *cur;

    cJSON *wifi = cJSON_GetObjectItemCaseSensitive(body, "wifi");
    cJSON *mdns = cJSON_GetObjectItemCaseSensitive(body, "mdns");
    cJSON *time = cJSON_GetObjectItemCaseSensitive(body, "time");
    if (!cJSON_IsObject(wifi) || !cJSON_IsObject(mdns) || !cJSON_IsObject(time)) return false;

    char psk_in[65];
    if (!get_str(wifi, "ssid", out->ssid, sizeof(out->ssid)) ||
        !get_str(wifi, "psk", psk_in, sizeof(psk_in)) ||
        !get_str(wifi, "country", out->country, sizeof(out->country)) ||
        !get_str(mdns, "hostname", out->hostname, sizeof(out->hostname)) ||
        !get_str(time, "tz", out->tz, sizeof(out->tz))) {
        return false;
    }
    merge_secret(psk_in, cur->psk, out->psk, sizeof(out->psk));

    cJSON *servers = cJSON_GetObjectItemCaseSensitive(time, "sntp_servers");
    if (!cJSON_IsArray(servers) || cJSON_GetArraySize(servers) == 0) return false;
    out->sntp_count = 0;
    int count = cJSON_GetArraySize(servers);
    for (int i = 0; i < count && i < 4; ++i) {
        cJSON *s = cJSON_GetArrayItem(servers, i);
        if (cJSON_IsString(s)) {
            strlcpy(out->sntp_servers[out->sntp_count++], s->valuestring, 64);
        }
    }
    if (out->sntp_count == 0) return false;

    cJSON *auth = cJSON_GetObjectItemCaseSensitive(body, "auth");
    if (cJSON_IsObject(auth)) {
        char tok[128];
        if (get_str(auth, "token", tok, sizeof(tok))) {
            merge_secret(tok, cur->token, out->token, sizeof(out->token));
        }
    }

    cJSON *audio = cJSON_GetObjectItemCaseSensitive(body, "audio");
    if (cJSON_IsObject(audio)) {
        opt_int(audio, "volume_pct", &out->volume_pct);
        opt_bool(audio, "muted", &out->muted);
        if (out->volume_pct < 0) out->volume_pct = 0;
        if (out->volume_pct > 100) out->volume_pct = 100;
    }

    cJSON *tracker = cJSON_GetObjectItemCaseSensitive(body, "tracker");
    if (cJSON_IsObject(tracker)) {
        /* FOV / smoothing / trim are float fields: reject non-finite and
         * clamp into their physical ranges (docs: fov 10..170 deg,
         * smoothing alpha 0..1 = 1.0 pass-through, trim -90..+90 deg).
         * A NaN / inf here would poison the tracker + servo maths. */
        opt_float_clamped(tracker, "fov_h_deg", &out->fov_h_deg, 10.0f, 170.0f);
        opt_float_clamped(tracker, "fov_v_deg", &out->fov_v_deg, 10.0f, 170.0f);
        opt_float_clamped(tracker, "target_smoothing_alpha",
                          &out->target_smoothing_alpha, 0.01f, 1.0f);
        opt_bool(tracker, "flip_x", &out->flip_x);
        opt_bool(tracker, "flip_y", &out->flip_y);
    }

    cJSON *esp = cJSON_GetObjectItemCaseSensitive(body, "esp_now");
    if (cJSON_IsObject(esp)) {
        char pmk[65], lmk[65];
        opt_bool(esp, "enabled", &out->esp_now_enabled);
        if (get_str(esp, "pmk_hex", pmk, sizeof(pmk))) {
            merge_secret(pmk, cur->pmk_hex, out->pmk_hex, sizeof(out->pmk_hex));
        }
        opt_str(esp, "peer_mac", out->peer_mac, sizeof(out->peer_mac));
        if (get_str(esp, "lmk_hex", lmk, sizeof(lmk))) {
            merge_secret(lmk, cur->lmk_hex, out->lmk_hex, sizeof(out->lmk_hex));
        }
        cJSON *ch = cJSON_GetObjectItemCaseSensitive(esp, "channel");
        if (cJSON_IsNull(ch)) out->esp_now_channel = -1;
        else opt_int(esp, "channel", &out->esp_now_channel);
        opt_int(esp, "tx_rate_hz", &out->tx_rate_hz);
    }

    cJSON *behavior = cJSON_GetObjectItemCaseSensitive(body, "behavior");
    if (cJSON_IsObject(behavior)) {
        char tok[128];
        opt_bool(behavior, "soliloquy_enabled", &out->soliloquy_enabled);
        opt_bool(behavior, "hourly_chime_enabled", &out->hourly_chime_enabled);
        opt_bool(behavior, "battery_icon_enabled", &out->battery_icon_enabled);
        opt_bool(behavior, "toast_overlay_enabled", &out->toast_overlay_enabled);
        opt_bool(behavior, "led_enabled", &out->led_enabled);
        opt_int(behavior, "led_brightness", &out->led_brightness);
        opt_bool(behavior, "lcd_enabled", &out->lcd_enabled);
        opt_int(behavior, "lcd_backlight", &out->lcd_backlight);
        opt_bool(behavior, "camera_follow_enabled", &out->camera_follow_enabled);
        opt_bool(behavior, "servo_enabled", &out->servo_enabled);
        if (out->led_brightness < 0) out->led_brightness = 0;
        if (out->led_brightness > 100) out->led_brightness = 100;
        if (out->lcd_backlight < 0) out->lcd_backlight = 0;
        if (out->lcd_backlight > 100) out->lcd_backlight = 100;
        opt_u32(behavior, "auto_torque_release_ms", &out->auto_torque_release_ms);
        opt_str(behavior, "audio_debug_udp_target", out->audio_debug_udp_target, sizeof(out->audio_debug_udp_target));
        opt_str(behavior, "agent_sidecar_url", out->agent_sidecar_url, sizeof(out->agent_sidecar_url));
        if (get_str(behavior, "agent_sidecar_token", tok, sizeof(tok))) {
            merge_secret(tok, cur->agent_sidecar_token, out->agent_sidecar_token, sizeof(out->agent_sidecar_token));
        }
        opt_str(behavior, "follower_leader_hostname", out->follower_leader_hostname, sizeof(out->follower_leader_hostname));
        opt_bool(behavior, "wake_word_enabled", &out->wake_word_enabled);
        opt_str(behavior, "wake_word_model", out->wake_word_model, sizeof(out->wake_word_model));
        opt_str(behavior, "persona_name", out->persona_name, sizeof(out->persona_name));
        opt_str(behavior, "speech_locale", out->speech_locale, sizeof(out->speech_locale));
    }

    cJSON *head = cJSON_GetObjectItemCaseSensitive(body, "head");
    if (cJSON_IsObject(head)) {
        opt_float_clamped(head, "pan_trim_deg", &out->pan_trim_deg, -90.0f, 90.0f);
        opt_float_clamped(head, "tilt_trim_deg", &out->tilt_trim_deg, -90.0f, 90.0f);
    }

    cJSON *appearance = cJSON_GetObjectItemCaseSensitive(body, "appearance");
    if (cJSON_IsObject(appearance)) {
        opt_str(appearance, "palette", out->palette, sizeof(out->palette));
        opt_str(appearance, "face_geometry", out->face_geometry, sizeof(out->face_geometry));
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */
esp_err_t app_settings_apply_audio(void)
{
    app_settings_t *c = (app_settings_t *)malloc(sizeof(app_settings_t));
    if (c == NULL) return ESP_ERR_NO_MEM;
    esp_err_t err = app_settings_get(c);
    if (err != ESP_OK) {
        free(c);
        return err;
    }
    err = bsp_audio_set_volume_pct(c->volume_pct);
    if (err == ESP_OK) err = bsp_audio_set_muted(c->muted);
    ESP_LOGI(TAG, "applied persisted audio: volume=%d%% muted=%d (%s)", c->volume_pct, c->muted,
             esp_err_to_name(err));
    free(c);
    return err;
}

/* Read /sd/STACKCHAN.RON into the cached config. Retries a transient SD
 * mount failure a few times (a genuinely-absent card fails every attempt and
 * falls through to the boot fail-safe). Returns ESP_OK when loaded. */
static esp_err_t settings_read_into_cache(void)
{
    char *text = calloc(1, RON_BUF_SIZE);
    if (text == NULL) return ESP_ERR_NO_MEM;

    esp_err_t rerr = ESP_FAIL;
    int attempts = 0;
    for (int attempt = 0; attempt < SETTINGS_READ_RETRIES; ++attempt) {
        rerr = bsp_sd_read_text(BSP_SD_CONFIG_PATH, text, RON_BUF_SIZE, NULL);
        if (rerr == ESP_OK) break;
        attempts = attempt + 1;
        /* A mounted-but-missing config file is permanent: no point retrying. */
        if (rerr == ESP_ERR_NOT_FOUND) break;
        if (attempt + 1 < SETTINGS_READ_RETRIES) {
            vTaskDelay(pdMS_TO_TICKS(SETTINGS_RETRY_DELAY_MS));
        }
    }
    if (rerr == ESP_OK) {
        settings_parse_ron(text, &s_cfg);
        ESP_LOGI(TAG, "loaded %s (ssid='%s' hostname='%s' volume=%d%%)",
                 BSP_SD_CONFIG_PATH, s_cfg.ssid, s_cfg.hostname, s_cfg.volume_pct);
        s_loaded = true;
    } else {
        ESP_LOGW(TAG, "%s unavailable after %d attempt(s); using defaults",
                 BSP_SD_CONFIG_PATH, attempts);
        s_loaded = false;
    }
    free(text);
    return rerr;
}

esp_err_t app_settings_init(void)
{
    if (s_lock != NULL) return ESP_OK;
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) return ESP_ERR_NO_MEM;

    settings_defaults(&s_cfg);
    /* Always leave a usable cached config (defaults if the card is cold or
     * absent): a boot must not hard-fail on an unreadable RON. The read
     * outcome is reflected in app_settings_loaded() / the internal warning. */
    settings_read_into_cache();
    return ESP_OK;
}

esp_err_t app_settings_reload(void)
{
    if (s_lock == NULL) return ESP_ERR_INVALID_STATE;
    if (s_loaded) return ESP_OK;  /* already have a confirmed persisted config */
    esp_err_t err = settings_read_into_cache();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "late settings reload failed: %s", esp_err_to_name(err));
    }
    return err;
}

bool app_settings_loaded(void)
{
    return s_loaded;
}

/* A compile-time token must fit the persisted settings field; otherwise
 * strlcpy would silently truncate it and the truncated value would become
 * the real token (CONFIG_APP_WEB_TOKEN="" by default, so this never trips
 * on a normal build). */
_Static_assert(sizeof(CONFIG_APP_WEB_TOKEN) <= sizeof(((app_settings_t *)0)->token),
               "compile-time token exceeds the settings token field");

bool app_settings_current_token(char *out, size_t cap)
{
    if (out == NULL || cap == 0) return false;
    out[0] = '\0';
    if (CONFIG_APP_WEB_TOKEN[0] != '\0') {
        strlcpy(out, CONFIG_APP_WEB_TOKEN, cap);
        return true;
    }
    if (s_lock == NULL) return false;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) return false;
    bool have = s_cfg.token[0] != '\0';
    if (have) strlcpy(out, s_cfg.token, cap);
    xSemaphoreGive(s_lock);
    return have;
}

esp_err_t app_settings_get(app_settings_t *out)
{
    if (out == NULL || s_lock == NULL) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

char *app_settings_render_json(bool redact)
{
    if (s_lock == NULL) return NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    cJSON *root = json_render(&s_cfg, redact);
    xSemaphoreGive(s_lock);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

/* Compare two configs while ignoring the live-applied fields (audio and the
 * LED / LCD / camera-follow controls, all re-applied by
 * app_core_apply_settings). Operates in place on the global cache and the
 * heap-allocated candidate so no 1.4 KiB config copies land on the httpd
 * task stack. */
static bool non_audio_differs(app_settings_t *a, app_settings_t *b)
{
    int va = a->volume_pct, vb = b->volume_pct;
    bool ma = a->muted, mb = b->muted;
    int lab = a->led_brightness, lbb = b->led_brightness;
    int lac = a->lcd_backlight, lbc = b->lcd_backlight;
    bool ale = a->led_enabled, ble = b->led_enabled;
    bool alc = a->lcd_enabled, blc = b->lcd_enabled;
    bool aco = a->camera_follow_enabled, bco = b->camera_follow_enabled;
    a->volume_pct = b->volume_pct = 0;
    a->muted = b->muted = false;
    a->led_brightness = b->led_brightness = 0;
    a->lcd_backlight = b->lcd_backlight = 0;
    a->led_enabled = b->led_enabled = false;
    a->lcd_enabled = b->lcd_enabled = false;
    a->camera_follow_enabled = b->camera_follow_enabled = false;
    bool diff = memcmp(a, b, sizeof(*a)) != 0;
    a->volume_pct = va; b->volume_pct = vb;
    a->muted = ma; b->muted = mb;
    a->led_brightness = lab; b->led_brightness = lbb;
    a->lcd_backlight = lac; b->lcd_backlight = lbc;
    a->led_enabled = ale; b->led_enabled = ble;
    a->lcd_enabled = alc; b->lcd_enabled = blc;
    a->camera_follow_enabled = aco; b->camera_follow_enabled = bco;
    return diff;
}

esp_err_t app_settings_put_json(const char *body, bool *reboot_required)
{
    if (body == NULL || s_lock == NULL) return ESP_ERR_INVALID_STATE;
    cJSON *root = cJSON_Parse(body);
    if (root == NULL) return ESP_ERR_INVALID_ARG;

    app_settings_t *next = calloc(1, sizeof(app_settings_t));
    if (next == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool valid = merge_put(root, &s_cfg, next);
    cJSON_Delete(root);
    if (!valid) {
        xSemaphoreGive(s_lock);
        free(next);
        return ESP_ERR_INVALID_ARG;
    }
    ESP_LOGI(TAG, "PUT /settings merged (ssid='%s' hostname='%s')", next->ssid, next->hostname);

    char *ron = calloc(1, RON_BUF_SIZE);
    if (ron == NULL) {
        xSemaphoreGive(s_lock);
        free(next);
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = settings_render_ron(next, ron, RON_BUF_SIZE);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "PUT /settings RON rendered (%zu bytes), writing SD", strlen(ron));
        err = bsp_sd_write_text_atomic(BSP_SD_CONFIG_PATH, ron);
    }
    free(ron);
    if (err != ESP_OK) {
        xSemaphoreGive(s_lock);
        free(next);
        ESP_LOGW(TAG, "PUT /settings persistence failed: %s", esp_err_to_name(err));
        return err;
    }

    /* Audio is applied immediately; every other field (including WiFi,
     * which the C firmware does not soft-reconnect) takes effect on reboot. */
    if (reboot_required != NULL) {
        *reboot_required = non_audio_differs(&s_cfg, next);
    }

    s_cfg = *next;
    s_loaded = true;
    xSemaphoreGive(s_lock);
    free(next);
    ESP_LOGI(TAG, "PUT /settings persisted (ssid='%s' hostname='%s')",
             s_cfg.ssid, s_cfg.hostname);
    bsp_audio_set_volume_pct(s_cfg.volume_pct);
    bsp_audio_set_muted(s_cfg.muted);
    return ESP_OK;
}

esp_err_t app_settings_set_behavior_flag(const char *field, bool value)
{
    if (field == NULL || s_lock == NULL) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool *target = NULL;
    if (strcmp(field, "soliloquy_enabled") == 0) target = &s_cfg.soliloquy_enabled;
    else if (strcmp(field, "hourly_chime_enabled") == 0) target = &s_cfg.hourly_chime_enabled;
    else if (strcmp(field, "battery_icon_enabled") == 0) target = &s_cfg.battery_icon_enabled;
    else if (strcmp(field, "toast_overlay_enabled") == 0) target = &s_cfg.toast_overlay_enabled;
    else if (strcmp(field, "led_enabled") == 0) target = &s_cfg.led_enabled;
    else if (strcmp(field, "lcd_enabled") == 0) target = &s_cfg.lcd_enabled;
    else if (strcmp(field, "camera_follow_enabled") == 0) target = &s_cfg.camera_follow_enabled;
    else if (strcmp(field, "servo_enabled") == 0) target = &s_cfg.servo_enabled;
    if (target == NULL) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_ARG;
    }
    bool old = *target;
    *target = value;
    char *ron = calloc(1, RON_BUF_SIZE);
    esp_err_t err;
    if (ron == NULL) {
        err = ESP_ERR_NO_MEM;
    } else {
        err = settings_render_ron(&s_cfg, ron, RON_BUF_SIZE);
        if (err == ESP_OK) {
            if (!bsp_sd_mounted() && bsp_sd_mount() != ESP_OK) err = ESP_ERR_INVALID_STATE;
            else err = bsp_sd_write_text_atomic(BSP_SD_CONFIG_PATH, ron);
        }
        free(ron);
    }
    if (err != ESP_OK) {
        *target = old; /* rollback in-memory cache */
    }
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t app_settings_set_audio(int volume_pct, bool muted)
{
    if (s_lock == NULL) return ESP_ERR_INVALID_STATE;
    if (volume_pct < 0 || volume_pct > 100) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int old_v = s_cfg.volume_pct;
    bool old_m = s_cfg.muted;
    s_cfg.volume_pct = volume_pct;
    s_cfg.muted = muted;
    char *ron = calloc(1, RON_BUF_SIZE);
    esp_err_t err;
    if (ron == NULL) {
        err = ESP_ERR_NO_MEM;
    } else {
        err = settings_render_ron(&s_cfg, ron, RON_BUF_SIZE);
        if (err == ESP_OK) {
            if (!bsp_sd_mounted() && bsp_sd_mount() != ESP_OK) err = ESP_ERR_INVALID_STATE;
            else err = bsp_sd_write_text_atomic(BSP_SD_CONFIG_PATH, ron);
        }
        free(ron);
    }
    if (err != ESP_OK) {
        s_cfg.volume_pct = old_v;
        s_cfg.muted = old_m;
    }
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) return err;

    /* Persist-then-apply: the codec only changes once the SD write landed. */
    bsp_audio_set_volume_pct(volume_pct);
    bsp_audio_set_muted(muted);
    return ESP_OK;
}
