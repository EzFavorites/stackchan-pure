#pragma once

#include <cJSON.h>
#include <esp_err.h>
#include <esp_http_server.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Shared HTTP response/body/auth/JSON helpers extracted from app_web.c.
 * Used by the app_web route modules and by the separate app_mcp component. */

typedef struct {
    const char *detail;
} perr_t;

esp_err_t web_send_401(httpd_req_t *req);
esp_err_t web_send_204(httpd_req_t *req);
esp_err_t web_send_text_status(httpd_req_t *req, const char *status, const char *text);
esp_err_t web_send_json_status(httpd_req_t *req, const char *status, const char *json);
esp_err_t web_send_json_owned(httpd_req_t *req, const char *status, char *json);

esp_err_t web_read_body_alloc(httpd_req_t *req, size_t max, char **out);
esp_err_t web_send_read_err(httpd_req_t *req, esp_err_t rc, const char *what);
cJSON *web_read_json_obj(httpd_req_t *req, size_t max, esp_err_t *rc);

bool web_current_token(char *out, size_t cap);
bool web_authorize(httpd_req_t *req);
bool web_authorize_quiet(httpd_req_t *req);

/* Stable request-method name ("GET"/"POST"/"PUT"/"DELETE"/"PATCH"), used
 * both for the auth decision and the event-ring record line. */
const char *web_method_name(httpd_method_t m);

bool web_jfail(perr_t *e, const char *d);
bool web_only_keys(const cJSON *obj, const char *const *allowed, size_t n, perr_t *e);
bool web_get_f32(const cJSON *o, const char *key, bool required, float def, float *out, perr_t *e);
bool web_get_u32(const cJSON *o, const char *key, bool required, uint32_t def, uint32_t *out, perr_t *e);
bool web_get_bool(const cJSON *o, const char *key, bool required, bool def, bool *out, perr_t *e);
bool web_get_str(const cJSON *o, const char *key, bool required, const char *def,
                 char *out, size_t cap, perr_t *e);

bool web_parse_emotion_obj(const cJSON *o, char *emotion, size_t cap, uint32_t *hold_ms, perr_t *e);
bool web_parse_look_at_obj(const cJSON *o, float *pan, float *tilt, uint32_t *hold_ms, perr_t *e);
bool web_parse_look_at_point_obj(const cJSON *o, float *x, float *y, float *z,
                                 uint32_t *hold_ms, perr_t *e);
bool web_parse_face_target_obj(const cJSON *o, float *x, float *y, uint32_t *hold_ms, perr_t *e);
bool web_parse_single_u32_obj(const cJSON *o, const char *key, uint32_t def,
                              uint32_t *out, perr_t *e);
bool web_parse_motion_obj(const cJSON *o, char *motion, size_t cap, perr_t *e);
bool web_parse_volume_obj(const cJSON *o, uint32_t *level, perr_t *e);
bool web_parse_mute_obj(const cJSON *o, bool *muted, perr_t *e);
bool web_parse_camera_mode_obj(const cJSON *o, bool *enabled, perr_t *e);
bool web_parse_toast_obj(const cJSON *o, char *level, size_t lcap,
                         char *message, size_t mcap, perr_t *e);
bool web_parse_behavior_obj(const cJSON *o, char *field, size_t fcap, bool *value, perr_t *e);
bool web_parse_head_offsets_obj(const cJSON *o, float *yaw, float *tilt, perr_t *e);
bool web_parse_speak_obj(const cJSON *o, char *phrase, size_t pcap,
                         char *locale, size_t lcap, perr_t *e);
bool web_parse_no_args(const cJSON *o, perr_t *e);

esp_err_t web_read_crash_text(char **out);
bool web_body_confirms_erase(const char *body);

#ifdef __cplusplus
}
#endif
