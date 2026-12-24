#include "app_mcp.h"
#include "app_web.h"
#include "app_web_http.h"
#include "app_audio.h"
#include "app_camera.h"
#include "app_core.h"
#include "app_health.h"
#include "app_settings.h"
#include "bsp_cores3.h"
#include "bsp_sd.h"
#include "mcp_catalog.h"

#include <cJSON.h>
#include <errno.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *TAG = "app/mcp";

/* --- MCP JSON-RPC 2.0 ------------------------------------------------ */
static const char *mcp_code_message(int code)
{
    switch (code) {
    case -32700: return "Parse error";
    case -32600: return "Invalid Request";
    case -32601: return "Method not found";
    case -32602: return "Invalid params";
    case -32603: return "Internal error";
    default: return "Error";
    }
}

static char *mcp_render_success(long long id, const char *result_json)
{
    if (result_json == NULL) return NULL;
    size_t cap = strlen(result_json) + 128;
    char *out = malloc(cap);
    if (out == NULL) return NULL;
    snprintf(out, cap, "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":%s}", id, result_json);
    return out;
}

static char *mcp_render_error(bool has_id, long long id, int code, const char *detail)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) return NULL;
    cJSON_AddStringToObject(root, "jsonrpc", "2.0");
    if (has_id) cJSON_AddNumberToObject(root, "id", (double)id);
    else cJSON_AddNullToObject(root, "id");
    cJSON *err = cJSON_CreateObject();
    cJSON_AddNumberToObject(err, "code", code);
    cJSON_AddStringToObject(err, "message", mcp_code_message(code));
    cJSON *data = cJSON_CreateObject();
    cJSON_AddStringToObject(data, "detail", detail != NULL ? detail : "");
    cJSON_AddItemToObject(err, "data", data);
    cJSON_AddItemToObject(root, "error", err);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

static char *mcp_tool_result(const char *text)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) return NULL;
    cJSON *arr = cJSON_CreateArray();
    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "type", "text");
    cJSON_AddStringToObject(item, "text", text != NULL ? text : "");
    cJSON_AddItemToArray(arr, item);
    cJSON_AddItemToObject(root, "content", arr);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

static char *mcp_ok_text(long long id, const char *text)
{
    char *res = mcp_tool_result(text);
    if (res == NULL) return NULL;
    char *out = mcp_render_success(id, res);
    free(res);
    return out;
}

static char *mcp_invalid(long long id, const char *detail)
{
    return mcp_render_error(true, id, -32602, detail != NULL ? detail : "invalid arguments");
}

static char *mcp_internal(long long id, const char *detail)
{
    return mcp_render_error(true, id, -32603, detail);
}

static char *reminder_result(long long id, esp_err_t err, uint32_t rem_id)
{
    if (err == ESP_OK) {
        char body[32];
        snprintf(body, sizeof(body), "{\"id\":%u}", (unsigned)rem_id);
        return mcp_ok_text(id, body);
    }
    if (err == ESP_ERR_NO_MEM) return mcp_invalid(id, "reminder list is full");
    return mcp_invalid(id, "invalid reminder request");
}

/* Tool dispatch table (kept as one readable function). */
static char *mcp_call_tool(long long id, const char *tool, const cJSON *args)
{
    perr_t e = {0};
    char buf[128];

    if (strcmp(tool, "set_emotion") == 0) {
        char emotion[24];
        uint32_t hold = APP_EMOTION_HOLD_DEFAULT_MS;
        if (!web_parse_emotion_obj(args, emotion, sizeof(emotion), &hold, &e)) {
            return mcp_invalid(id, e.detail);
        }
        if (app_core_set_emotion(emotion, hold) != ESP_OK) return mcp_invalid(id, "unknown emotion");
        return mcp_ok_text(id, "emotion enqueued");
    }
    if (strcmp(tool, "set_mood") == 0) {
        static const char *const keys[] = {"mood"};
        if (!web_only_keys(args, keys, 1, &e) ||
            !web_get_str(args, "mood", true, NULL, buf, sizeof(buf), &e)) {
            return mcp_invalid(id, e.detail);
        }
        if (app_core_set_mood(buf) != ESP_OK) return mcp_invalid(id, "unknown mood");
        return mcp_ok_text(id, "mood enqueued");
    }
    if (strcmp(tool, "set_face_geometry") == 0) {
        static const char *const keys[] = {"geometry"};
        if (!web_only_keys(args, keys, 1, &e) ||
            !web_get_str(args, "geometry", true, NULL, buf, sizeof(buf), &e)) {
            return mcp_invalid(id, e.detail);
        }
        if (app_core_set_geometry(buf) != ESP_OK) {
            return mcp_invalid(id, "unknown face geometry");
        }
        return mcp_ok_text(id, "face geometry enqueued");
    }
    if (strcmp(tool, "look_at") == 0) {
        float pan, tilt;
        uint32_t hold;
        if (!web_parse_look_at_obj(args, &pan, &tilt, &hold, &e)) return mcp_invalid(id, e.detail);
        if (app_core_look_at(pan, tilt, hold) != ESP_OK) return mcp_invalid(id, e.detail);
        return mcp_ok_text(id, "look-at enqueued");
    }
    if (strcmp(tool, "look_at_point") == 0) {
        float x, y, z;
        uint32_t hold;
        if (!web_parse_look_at_point_obj(args, &x, &y, &z, &hold, &e)) {
            return mcp_invalid(id, e.detail);
        }
        if (app_core_look_at_point(x, y, z, hold) != ESP_OK) return mcp_invalid(id, e.detail);
        return mcp_ok_text(id, "look-at-point enqueued");
    }
    if (strcmp(tool, "speak") == 0) {
        char phrase[32], locale[16];
        if (!web_parse_speak_obj(args, phrase, sizeof(phrase), locale, sizeof(locale), &e)) {
            return mcp_invalid(id, e.detail);
        }
        esp_err_t err = app_audio_play_phrase(phrase, locale);
        if (err == ESP_ERR_NOT_FOUND) return mcp_invalid(id, "unknown phrase or locale");
        if (err != ESP_OK) return mcp_internal(id, "playback failed");
        return mcp_ok_text(id, "phrase enqueued");
    }
    if (strcmp(tool, "play_motion") == 0) {
        char motion[16];
        if (!web_parse_motion_obj(args, motion, sizeof(motion), &e)) return mcp_invalid(id, e.detail);
        if (app_core_play_motion(motion) != ESP_OK) return mcp_invalid(id, "unknown motion");
        return mcp_ok_text(id, "motion enqueued");
    }
    if (strcmp(tool, "push_toast") == 0) {
        char level[16], message[96];
        if (!web_parse_toast_obj(args, level, sizeof(level), message, sizeof(message), &e)) {
            return mcp_invalid(id, e.detail);
        }
        if (strcmp(level, "info") != 0 && strcmp(level, "warn") != 0 &&
            strcmp(level, "error") != 0) {
            return mcp_invalid(id, "level must be \"info\", \"warn\", or \"error\"");
        }
        app_core_push_toast(level, message);
        return mcp_ok_text(id, "toast pushed");
    }
    if (strcmp(tool, "start_listen") == 0) {
        uint32_t duration = APP_LISTEN_DEFAULT_MS;
        if (!web_parse_single_u32_obj(args, "duration_ms", APP_LISTEN_DEFAULT_MS, &duration, &e)) {
            return mcp_invalid(id, e.detail);
        }
        app_core_listen(duration);
        return mcp_ok_text(id, "listen window opened");
    }
    if (strcmp(tool, "enter_pairing") == 0) {
        uint32_t duration = APP_PAIR_DEFAULT_MS;
        if (!web_parse_single_u32_obj(args, "duration_ms", APP_PAIR_DEFAULT_MS, &duration, &e)) {
            return mcp_invalid(id, e.detail);
        }
        app_core_pair(duration);
        return mcp_ok_text(id, "pairing window opened");
    }
    if (strcmp(tool, "enter_thinking") == 0) {
        uint32_t hold = APP_THINKING_DEFAULT_MS;
        if (!web_parse_single_u32_obj(args, "hold_ms", APP_THINKING_DEFAULT_MS, &hold, &e)) {
            return mcp_invalid(id, e.detail);
        }
        app_core_enter_thinking(hold);
        return mcp_ok_text(id, "thinking window opened");
    }
    if (strcmp(tool, "exit_thinking") == 0) {
        if (!web_parse_no_args(args, &e)) return mcp_invalid(id, e.detail);
        app_core_exit_thinking();
        return mcp_ok_text(id, "thinking hold released");
    }
    if (strcmp(tool, "reset") == 0) {
        if (!web_parse_no_args(args, &e)) return mcp_invalid(id, e.detail);
        app_core_reset();
        return mcp_ok_text(id, "holds released");
    }
    if (strcmp(tool, "set_volume") == 0) {
        uint32_t level = 0;
        if (!web_parse_volume_obj(args, &level, &e)) return mcp_invalid(id, e.detail);
        esp_err_t err = app_core_set_volume((int)level);
        if (err == ESP_OK) return mcp_ok_text(id, "volume persisted");
        if (err == ESP_ERR_INVALID_ARG) return mcp_invalid(id, "level out of range");
        return mcp_internal(id, err == ESP_ERR_INVALID_STATE ? "no SD card mounted"
                                                             : "config write failed");
    }
    if (strcmp(tool, "set_mute") == 0) {
        bool muted = false;
        if (!web_parse_mute_obj(args, &muted, &e)) return mcp_invalid(id, e.detail);
        esp_err_t err = app_core_set_muted(muted);
        if (err == ESP_OK) return mcp_ok_text(id, "mute persisted");
        if (err == ESP_ERR_INVALID_ARG) return mcp_invalid(id, e.detail);
        return mcp_internal(id, err == ESP_ERR_INVALID_STATE ? "no SD card mounted"
                                                             : "config write failed");
    }
    if (strcmp(tool, "create_reminder") == 0) {
        static const char *const keys[] = {"fire_in_secs", "phrase"};
        char phrase[32];
        uint32_t secs = 0;
        if (!web_only_keys(args, keys, 2, &e) ||
            !web_get_u32(args, "fire_in_secs", true, 0, &secs, &e) ||
            !web_get_str(args, "phrase", true, NULL, phrase, sizeof(phrase), &e)) {
            return mcp_invalid(id, e.detail);
        }
        if (!app_core_valid_phrase(phrase)) return mcp_invalid(id, "unknown phrase");
        if (secs == 0) return mcp_invalid(id, "fire_in_secs must be > 0");
        if (secs > 432000u) return mcp_invalid(id, "fire_in_secs exceeds the 5-day horizon");
        uint32_t rid = 0;
        return reminder_result(id, app_core_reminder_add_phrase(secs, phrase, &rid), rid);
    }
    if (strcmp(tool, "schedule_motion") == 0) {
        static const char *const keys[] = {"fire_in_secs", "motion"};
        char motion[16];
        uint32_t secs = 0;
        if (!web_only_keys(args, keys, 2, &e) ||
            !web_get_u32(args, "fire_in_secs", true, 0, &secs, &e) ||
            !web_get_str(args, "motion", true, NULL, motion, sizeof(motion), &e)) {
            return mcp_invalid(id, e.detail);
        }
        if (!app_core_valid_motion(motion)) return mcp_invalid(id, "unknown motion");
        if (secs == 0) return mcp_invalid(id, "fire_in_secs must be > 0");
        if (secs > 432000u) return mcp_invalid(id, "fire_in_secs exceeds the 5-day horizon");
        uint32_t rid = 0;
        return reminder_result(id, app_core_reminder_add_motion(secs, motion, &rid), rid);
    }
    if (strcmp(tool, "list_reminders") == 0) {
        if (!web_parse_no_args(args, &e)) return mcp_invalid(id, e.detail);
        char *json = app_core_reminders_json();
        char *out = mcp_ok_text(id, json != NULL ? json : "{\"reminders\":[]}");
        free(json);
        return out;
    }
    if (strcmp(tool, "cancel_reminder") == 0) {
        static const char *const keys[] = {"id"};
        uint32_t rid = 0;
        if (!web_only_keys(args, keys, 1, &e) ||
            !web_get_u32(args, "id", true, 0, &rid, &e)) {
            return mcp_invalid(id, e.detail);
        }
        if (!app_core_reminder_cancel(rid)) return mcp_invalid(id, "no reminder with that id");
        return mcp_ok_text(id, "reminder cancelled");
    }
    if (strcmp(tool, "take_photo") == 0) {
        if (!web_parse_no_args(args, &e)) return mcp_invalid(id, e.detail);
        app_camera_request_capture();
        app_health_record(APP_EVENT_CONTROL, "camera capture requested");
        return mcp_ok_text(id,
            "{\"url\":\"/camera/snapshot\",\"format\":\"rgb565be\",\"width\":320,"
            "\"height\":240,\"note\":\"available within ~500ms\"}");
    }
    if (strcmp(tool, "sleep") == 0) {
        if (!web_parse_no_args(args, &e)) return mcp_invalid(id, e.detail);
        app_core_sleep();
        return mcp_ok_text(id, "entering sleep");
    }
    if (strcmp(tool, "wake") == 0) {
        if (!web_parse_no_args(args, &e)) return mcp_invalid(id, e.detail);
        app_core_wake();
        return mcp_ok_text(id, "exiting sleep");
    }
    if (strcmp(tool, "get_state") == 0) {
        char *json = app_core_state_json();
        char *out = mcp_ok_text(id, json);
        free(json);
        return out;
    }
    if (strcmp(tool, "get_health") == 0) {
        char *json = app_core_health_json();
        char *out = mcp_ok_text(id, json);
        free(json);
        return out;
    }
    if (strcmp(tool, "get_sensors") == 0) {
        char *json = app_core_sensors_json();
        char *out = json != NULL ? mcp_ok_text(id, json)
                                 : mcp_internal(id, "sensor snapshot unavailable");
        free(json);
        return out;
    }
    if (strcmp(tool, "get_sensor_history") == 0) {
        char *json = app_core_sensor_history_json();
        char *out = mcp_ok_text(id, json);
        free(json);
        return out;
    }
    if (strcmp(tool, "get_tasks") == 0) {
        char *json = app_core_tasks_json();
        char *out = mcp_ok_text(id, json);
        free(json);
        return out;
    }
    if (strcmp(tool, "get_events") == 0) {
        char *json = app_core_events_json();
        char *out = mcp_ok_text(id, json);
        free(json);
        return out;
    }
    if (strcmp(tool, "get_crash") == 0) {
        char *text = NULL;
        esp_err_t err = web_read_crash_text(&text);
        if (err == ESP_OK) {
            char *out = mcp_ok_text(id, text);
            free(text);
            return out;
        }
        if (err == ESP_ERR_NOT_FOUND) return mcp_ok_text(id, "");
        if (err == ESP_ERR_INVALID_STATE) return mcp_internal(id, "no SD card mounted");
        return mcp_internal(id, "crash log read failed");
    }
    if (strcmp(tool, "set_palette") == 0) {
        static const char *const keys[] = {"palette"};
        if (!web_only_keys(args, keys, 1, &e) ||
            !web_get_str(args, "palette", true, NULL, buf, sizeof(buf), &e)) {
            return mcp_invalid(id, e.detail);
        }
        if (app_core_set_palette(buf) != ESP_OK) return mcp_invalid(id, "unknown palette");
        return mcp_ok_text(id, "palette enqueued");
    }
    if (strcmp(tool, "set_face_target") == 0) {
        float x, y;
        uint32_t hold;
        if (!web_parse_face_target_obj(args, &x, &y, &hold, &e)) return mcp_invalid(id, e.detail);
        if (app_core_face_target(x, y, hold) != ESP_OK) return mcp_invalid(id, e.detail);
        return mcp_ok_text(id, "face target enqueued");
    }
    if (strcmp(tool, "set_camera_mode") == 0) {
        bool enabled = false;
        if (!web_parse_camera_mode_obj(args, &enabled, &e)) return mcp_invalid(id, e.detail);
        app_core_set_camera_mode(enabled);
        return mcp_ok_text(id, "camera mode enqueued");
    }
    if (strcmp(tool, "get_head_offsets") == 0) {
        char *json = app_core_head_offsets_json();
        char *out = mcp_ok_text(id, json);
        free(json);
        return out;
    }
    if (strcmp(tool, "set_head_offsets") == 0) {
        float yaw, tilt;
        if (!web_parse_head_offsets_obj(args, &yaw, &tilt, &e)) return mcp_invalid(id, e.detail);
        if (app_core_set_head_offsets(yaw, tilt) != ESP_OK) return mcp_invalid(id, e.detail);
        return mcp_ok_text(id, "head offsets enqueued");
    }
    if (strcmp(tool, "set_behavior_flag") == 0) {
        char field[48];
        bool value = false;
        if (!web_parse_behavior_obj(args, field, sizeof(field), &value, &e)) {
            return mcp_invalid(id, e.detail);
        }
        esp_err_t err = app_settings_set_behavior_flag(field, value);
        if (err == ESP_OK) {
            app_core_apply_settings();
            if (strcmp(field, "servo_enabled") == 0 ||
                strcmp(field, "led_enabled") == 0 ||
                strcmp(field, "lcd_enabled") == 0 ||
                strcmp(field, "camera_follow_enabled") == 0) {
                return mcp_ok_text(id,
                    "{\"reboot_required\":false,\"detail\":\"applied immediately\"}");
            }
            return mcp_ok_text(id,
                "{\"reboot_required\":true,\"detail\":\"behavior flag persisted; reboot to apply\"}");
        }
        if (err == ESP_ERR_INVALID_ARG) return mcp_invalid(id, "unknown behavior flag");
        if (err == ESP_ERR_INVALID_STATE) return mcp_internal(id, "no SD card mounted");
        return mcp_internal(id, "config write failed");
    }
    if (strcmp(tool, "clear_crash") == 0) {
        if (!web_parse_no_args(args, &e)) return mcp_invalid(id, e.detail);
        if (!bsp_sd_mounted()) return mcp_internal(id, "no SD card mounted");
        bsp_sd_bus_begin();
        int rc = unlink(BSP_SD_CRASH_PATH);
        int saved_errno = errno;
        bsp_sd_bus_end();
        if (rc != 0 && saved_errno != ENOENT) {
            return mcp_internal(id, "crash log delete failed");
        }
        return mcp_ok_text(id, "crash log cleared");
    }
    if (strcmp(tool, "play_dance") == 0) {
        char *body = cJSON_PrintUnformatted(args);
        if (body == NULL) return mcp_internal(id, "out of memory");
        esp_err_t err = app_core_play_dance_json(body);
        free(body);
        if (err == ESP_OK) return mcp_ok_text(id, "dance script enqueued");
        if (err == ESP_ERR_NO_MEM) return mcp_internal(id, "out of memory");
        return mcp_invalid(id, "invalid dance script");
    }
    return mcp_render_error(true, id, -32601, "unknown tool");
}

esp_err_t h_mcp(httpd_req_t *req)
{
    if (!web_authorize(req, false, true)) return web_send_401(req);

    char *body = NULL;
    esp_err_t rc = web_read_body_alloc(req, APP_DANCE_MAX_BYTES, &body);
    if (rc != ESP_OK) {
        char *r = mcp_render_error(false, 0, -32700, "expected JSON object");
        esp_err_t err = web_send_json_status(req, "400 Bad Request", r);
        free(r);
        return err;
    }
    cJSON *root = cJSON_Parse(body);
    free(body);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        char *r = mcp_render_error(false, 0, -32700, "expected JSON object");
        esp_err_t err = web_send_json_status(req, "400 Bad Request", r);
        free(r);
        return err;
    }

    /* Validate the closed JSON-RPC 2.0 envelope. */
    static const char *const env_keys[] = {"jsonrpc", "id", "method", "params"};
    perr_t e = {0};
    const cJSON *jr = cJSON_GetObjectItemCaseSensitive(root, "jsonrpc");
    const cJSON *id_item = cJSON_GetObjectItemCaseSensitive(root, "id");
    const cJSON *method_item = cJSON_GetObjectItemCaseSensitive(root, "method");
    const cJSON *params = cJSON_GetObjectItemCaseSensitive(root, "params");

    const char *env_err = NULL;
    if (!web_only_keys(root, env_keys, 4, &e)) env_err = e.detail;
    else if (jr == NULL) env_err = "missing 'jsonrpc' field";
    else if (!cJSON_IsString(jr) || strcmp(jr->valuestring, "2.0") != 0) {
        env_err = "jsonrpc field must equal \"2.0\"";
    } else if (id_item == NULL) env_err = "missing 'id' field";
    else if (!cJSON_IsNumber(id_item) || floor(id_item->valuedouble) != id_item->valuedouble ||
             id_item->valuedouble < -9.0e15 || id_item->valuedouble > 9.0e15) {
        env_err = "id must be an integer";
    } else if (method_item == NULL) env_err = "missing 'method' field";
    else if (!cJSON_IsString(method_item)) env_err = "method must be a string";

    if (env_err != NULL) {
        cJSON_Delete(root);
        char *r = mcp_render_error(false, 0, -32600, env_err);
        esp_err_t err = web_send_json_status(req, "400 Bad Request", r);
        free(r);
        return err;
    }

    long long id = (long long)id_item->valuedouble;
    const char *method = method_item->valuestring;
    char *resp = NULL;

    if (strcmp(method, "initialize") == 0) {
        resp = mcp_render_success(id, MCP_INITIALIZE_RESULT_JSON);
    } else if (strcmp(method, "tools/list") == 0) {
        resp = mcp_render_success(id, MCP_TOOLS_LIST_RESULT_JSON);
    } else if (strcmp(method, "tools/call") == 0) {
        if (params == NULL) {
            resp = mcp_render_error(true, id, -32602, "tools/call requires params");
        } else if (!cJSON_IsObject(params)) {
            resp = mcp_render_error(true, id, -32602, "params is not an object");
        } else {
            const cJSON *name = cJSON_GetObjectItemCaseSensitive(params, "name");
            if (name == NULL) {
                resp = mcp_render_error(true, id, -32602, "missing 'name' field");
            } else if (!cJSON_IsString(name)) {
                resp = mcp_render_error(true, id, -32602, "name must be a string");
            } else {
                const cJSON *arguments = cJSON_GetObjectItemCaseSensitive(params, "arguments");
                cJSON *empty = NULL;
                if (arguments == NULL) {
                    empty = cJSON_CreateObject();
                    arguments = empty;
                }
                if (!cJSON_IsObject(arguments)) {
                    resp = mcp_render_error(true, id, -32602, "arguments is not an object");
                } else {
                    resp = mcp_call_tool(id, name->valuestring, arguments);
                }
                cJSON_Delete(empty);
            }
        }
    } else {
        resp = mcp_render_error(true, id, -32601, "unknown JSON-RPC method");
    }

    cJSON_Delete(root);
    if (resp == NULL) {
        return web_send_text_status(req, "500 Internal Server Error", "out of memory\n");
    }
    esp_err_t err = web_send_json_status(req, "200 OK", resp);
    free(resp);
    return err;
}

esp_err_t app_mcp_init(void)
{
    static const httpd_uri_t route = {
        .uri = "/mcp",
        .method = HTTP_POST,
        .handler = h_mcp,
    };
    esp_err_t err = app_web_register_uri(&route);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "MCP route registration failed: %s", esp_err_to_name(err));
    }
    return err;
}
