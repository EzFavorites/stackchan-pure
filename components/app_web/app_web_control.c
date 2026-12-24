#include "app_web_internal.h"

/* Everyday control routes: audio, emotion expression, motion, look-at,
 * palette/geometry/mood, toast, listen/pair/sleep/wake. All non-destructive:
 * no bearer token required even when one is configured. */

/* --- shared error mappings ------------------------------------------ */
static esp_err_t audio_persist_reply(httpd_req_t *req, esp_err_t err)
{
    if (err == ESP_OK) return web_send_204(req);
    if (err == ESP_ERR_INVALID_ARG) {
        return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    }
    if (err == ESP_ERR_INVALID_STATE) {
        return web_send_text_status(req, "503 Service Unavailable", "no SD card mounted\n");
    }
    return web_send_text_status(req, "500 Internal Server Error", "config write failed\n");
}

static esp_err_t behavior_persist_reply(httpd_req_t *req, esp_err_t err,
                                        const char *field)
{
    if (err == ESP_OK) {
        app_core_apply_settings();
        /* servo_enabled, led_enabled, lcd_enabled and camera_follow_enabled
         * take effect immediately (app_core_apply_settings); the other flags
         * are read at boot. */
        bool reboot = field == NULL ||
                      (strcmp(field, "servo_enabled") != 0 &&
                       strcmp(field, "led_enabled") != 0 &&
                       strcmp(field, "lcd_enabled") != 0 &&
                       strcmp(field, "camera_follow_enabled") != 0);
        return web_send_json_status(req, "200 OK",
                                    reboot ? "{\"reboot_required\":true}\n"
                                           : "{\"reboot_required\":false}\n");
    }
    if (err == ESP_ERR_INVALID_ARG) {
        return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    }
    if (err == ESP_ERR_INVALID_STATE) {
        return web_send_text_status(req, "503 Service Unavailable", "no SD card mounted\n");
    }
    return web_send_text_status(req, "500 Internal Server Error", "config write failed\n");
}

/* --- POST /volume, /mute --------------------------------------------- */
esp_err_t h_volume(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);
    esp_err_t rc;
    cJSON *root = web_read_json_obj(req, 512, &rc);
    if (root == NULL) return web_send_read_err(req, rc, "invalid request body\n");
    uint32_t level = 0;
    perr_t e = {0};
    bool ok = web_parse_volume_obj(root, &level, &e);
    cJSON_Delete(root);
    if (!ok) return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    return audio_persist_reply(req, app_core_set_volume((int)level));
}

esp_err_t h_mute(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);
    esp_err_t rc;
    cJSON *root = web_read_json_obj(req, 512, &rc);
    if (root == NULL) return web_send_read_err(req, rc, "invalid request body\n");
    bool muted = false;
    perr_t e = {0};
    bool ok = web_parse_mute_obj(root, &muted, &e);
    cJSON_Delete(root);
    if (!ok) return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    return audio_persist_reply(req, app_core_set_muted(muted));
}

/* --- POST /speak ----------------------------------------------------- */
esp_err_t h_speak(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);
    esp_err_t rc;
    cJSON *root = web_read_json_obj(req, 1024, &rc);
    if (root == NULL) return web_send_read_err(req, rc, "invalid request body\n");
    char phrase[32], locale[16];
    perr_t e = {0};
    bool ok = web_parse_speak_obj(root, phrase, sizeof(phrase), locale, sizeof(locale), &e);
    cJSON_Delete(root);
    if (!ok) return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    esp_err_t err = app_audio_play_phrase(phrase, locale);
    if (err == ESP_ERR_NOT_FOUND) {
        return web_send_text_status(req, "400 Bad Request", "invalid request body: unknown phrase or locale\n");
    }
    if (err != ESP_OK) {
        return web_send_text_status(req, "500 Internal Server Error", "playback failed\n");
    }
    return web_send_204(req);
}

/* --- POST /emotion --------------------------------------------------- */
esp_err_t h_emotion(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);
    esp_err_t rc;
    cJSON *root = web_read_json_obj(req, 512, &rc);
    if (root == NULL) return web_send_read_err(req, rc, "invalid request body\n");
    char emotion[24];
    uint32_t hold_ms = APP_EMOTION_HOLD_DEFAULT_MS;
    perr_t e = {0};
    bool ok = web_parse_emotion_obj(root, emotion, sizeof(emotion), &hold_ms, &e);
    cJSON_Delete(root);
    if (!ok) return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    if (app_core_set_emotion(emotion, hold_ms) != ESP_OK) {
        return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    }
    return web_send_204(req);
}

/* --- POST /look-at, /look-at-point, /face-target --------------------- */
esp_err_t h_look_at(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);
    esp_err_t rc;
    cJSON *root = web_read_json_obj(req, 512, &rc);
    if (root == NULL) return web_send_read_err(req, rc, "invalid request body\n");
    float pan = 0, tilt = 0;
    uint32_t hold_ms = APP_EMOTION_HOLD_DEFAULT_MS;
    perr_t e = {0};
    bool ok = web_parse_look_at_obj(root, &pan, &tilt, &hold_ms, &e);
    cJSON_Delete(root);
    if (!ok) return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    if (app_core_look_at(pan, tilt, hold_ms) != ESP_OK) {
        return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    }
    return web_send_204(req);
}

esp_err_t h_look_at_point(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);
    esp_err_t rc;
    cJSON *root = web_read_json_obj(req, 512, &rc);
    if (root == NULL) return web_send_read_err(req, rc, "invalid request body\n");
    float x = 0, y = 0, z = 0;
    uint32_t hold_ms = APP_EMOTION_HOLD_DEFAULT_MS;
    perr_t e = {0};
    bool ok = web_parse_look_at_point_obj(root, &x, &y, &z, &hold_ms, &e);
    cJSON_Delete(root);
    if (!ok) return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    if (app_core_look_at_point(x, y, z, hold_ms) != ESP_OK) {
        return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    }
    return web_send_204(req);
}

esp_err_t h_face_target(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);
    esp_err_t rc;
    cJSON *root = web_read_json_obj(req, 512, &rc);
    if (root == NULL) return web_send_read_err(req, rc, "invalid request body\n");
    float x = 0, y = 0;
    uint32_t hold_ms = APP_EMOTION_HOLD_DEFAULT_MS;
    perr_t e = {0};
    bool ok = web_parse_face_target_obj(root, &x, &y, &hold_ms, &e);
    cJSON_Delete(root);
    if (!ok) return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    if (app_core_face_target(x, y, hold_ms) != ESP_OK) {
        return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    }
    return web_send_204(req);
}

/* --- POST /mood, /palette, /face-geometry ---------------------------- */
esp_err_t h_mood(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);
    esp_err_t rc;
    cJSON *root = web_read_json_obj(req, 512, &rc);
    if (root == NULL) return web_send_read_err(req, rc, "invalid request body\n");
    static const char *const keys[] = {"mood"};
    char mood[24] = "";
    perr_t e = {0};
    bool ok = web_only_keys(root, keys, 1, &e) && web_get_str(root, "mood", true, NULL, mood, sizeof(mood), &e);
    cJSON_Delete(root);
    if (!ok) return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    if (app_core_set_mood(mood) != ESP_OK) {
        return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    }
    return web_send_204(req);
}

esp_err_t h_palette(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);
    esp_err_t rc;
    cJSON *root = web_read_json_obj(req, 512, &rc);
    if (root == NULL) return web_send_read_err(req, rc, "invalid request body\n");
    static const char *const keys[] = {"palette"};
    char palette[24] = "";
    perr_t e = {0};
    bool ok = web_only_keys(root, keys, 1, &e) &&
              web_get_str(root, "palette", true, NULL, palette, sizeof(palette), &e);
    cJSON_Delete(root);
    if (!ok) return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    if (app_core_set_palette(palette) != ESP_OK) {
        return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    }
    return web_send_204(req);
}

esp_err_t h_face_geometry(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);
    esp_err_t rc;
    cJSON *root = web_read_json_obj(req, 512, &rc);
    if (root == NULL) return web_send_read_err(req, rc, "invalid request body\n");
    static const char *const keys[] = {"geometry"};
    char geometry[24] = "";
    perr_t e = {0};
    bool ok = web_only_keys(root, keys, 1, &e) &&
              web_get_str(root, "geometry", true, NULL, geometry, sizeof(geometry), &e);
    cJSON_Delete(root);
    if (!ok) return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    if (app_core_set_geometry(geometry) != ESP_OK) {
        return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    }
    return web_send_204(req);
}

/* --- POST /behavior -------------------------------------------------- */
esp_err_t h_behavior(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);
    esp_err_t rc;
    cJSON *root = web_read_json_obj(req, 512, &rc);
    if (root == NULL) return web_send_read_err(req, rc, "invalid request body\n");
    char field[48];
    bool value = false;
    perr_t e = {0};
    bool ok = web_parse_behavior_obj(root, field, sizeof(field), &value, &e);
    cJSON_Delete(root);
    if (!ok) return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    return behavior_persist_reply(req, app_settings_set_behavior_flag(field, value), field);
}

/* --- POST /motion, /dance -------------------------------------------- */
esp_err_t h_motion(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);
    esp_err_t rc;
    cJSON *root = web_read_json_obj(req, 512, &rc);
    if (root == NULL) return web_send_read_err(req, rc, "invalid request body\n");
    char motion[16];
    perr_t e = {0};
    bool ok = web_parse_motion_obj(root, motion, sizeof(motion), &e);
    cJSON_Delete(root);
    if (!ok) {
        return web_send_text_status(req, "400 Bad Request", "invalid motion\n");
    }
    if (app_core_play_motion(motion) != ESP_OK) {
        return web_send_text_status(req, "400 Bad Request", "invalid motion\n");
    }
    return web_send_204(req);
}

esp_err_t h_dance(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);
    char *body = NULL;
    esp_err_t rc = web_read_body_alloc(req, APP_DANCE_MAX_BYTES, &body);
    if (rc != ESP_OK) return web_send_read_err(req, rc, "invalid dance script\n");
    esp_err_t err = app_core_play_dance_json(body);
    free(body);
    if (err == ESP_OK) return web_send_204(req);
    if (err == ESP_ERR_NO_MEM) {
        return web_send_text_status(req, "500 Internal Server Error", "out of memory\n");
    }
    return web_send_text_status(req, "400 Bad Request", "invalid dance script\n");
}

/* --- zero-body control routes ---------------------------------------- */
esp_err_t h_reset(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);
    app_core_reset();
    return web_send_204(req);
}

esp_err_t h_listen(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);
    uint32_t duration = APP_LISTEN_DEFAULT_MS;
    if (req->content_len > 0) {
        esp_err_t rc;
        cJSON *root = web_read_json_obj(req, 512, &rc);
        if (root == NULL) return web_send_read_err(req, rc, "invalid request body\n");
        perr_t e = {0};
        bool ok = web_parse_single_u32_obj(root, "duration_ms", APP_LISTEN_DEFAULT_MS, &duration, &e);
        cJSON_Delete(root);
        if (!ok) return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    }
    app_core_listen(duration);
    return web_send_204(req);
}

esp_err_t h_pair(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);
    uint32_t duration = APP_PAIR_DEFAULT_MS;
    if (req->content_len > 0) {
        esp_err_t rc;
        cJSON *root = web_read_json_obj(req, 512, &rc);
        if (root == NULL) return web_send_read_err(req, rc, "invalid request body\n");
        perr_t e = {0};
        bool ok = web_parse_single_u32_obj(root, "duration_ms", APP_PAIR_DEFAULT_MS, &duration, &e);
        cJSON_Delete(root);
        if (!ok) return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    }
    app_core_pair(duration);
    return web_send_204(req);
}

esp_err_t h_sleep(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);
    app_core_sleep();
    return web_send_204(req);
}

esp_err_t h_wake(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);
    app_core_wake();
    return web_send_204(req);
}

esp_err_t h_toast(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);
    esp_err_t rc;
    cJSON *root = web_read_json_obj(req, 1024, &rc);
    if (root == NULL) return web_send_read_err(req, rc, "invalid toast\n");
    char level[16], message[96];
    perr_t e = {0};
    bool ok = web_parse_toast_obj(root, level, sizeof(level), message, sizeof(message), &e);
    cJSON_Delete(root);
    if (!ok) return web_send_text_status(req, "400 Bad Request", "invalid toast\n");
    if (strcmp(level, "info") != 0 && strcmp(level, "warn") != 0 &&
        strcmp(level, "error") != 0) {
        return web_send_text_status(req, "400 Bad Request",
                                "level must be \"info\", \"warn\", or \"error\"\n");
    }
    app_core_push_toast(level, message);
    return web_send_204(req);
}

/* --- POST /head/offsets ---------------------------------------------- */
esp_err_t h_head_offsets_post(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);
    esp_err_t rc;
    cJSON *root = web_read_json_obj(req, 512, &rc);
    if (root == NULL) return web_send_read_err(req, rc, "invalid request body\n");
    float yaw = 0, tilt = 0;
    perr_t e = {0};
    bool ok = web_parse_head_offsets_obj(root, &yaw, &tilt, &e);
    cJSON_Delete(root);
    if (!ok) return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    if (app_core_set_head_offsets(yaw, tilt) != ESP_OK) {
        return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    }
    return web_send_204(req);
}
