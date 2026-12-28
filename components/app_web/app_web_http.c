#include "app_web_internal.h"
#include "app_web_auth.h"

/* HTTP response/body helpers, auth gate and JSON request parsers shared by
 * every app_web route module and by app_mcp. Moved out of the old monolithic
 * app_web.c without changing behaviour. */

/* Local copy of the effective bearer token. app_settings_t.token is 128
 * bytes, so 192 can never truncate it; the compile-time assert makes a future
 * settings-field growth fail loudly instead of silently truncating the token
 * and 401-ing valid requests. */
#define WEB_TOKEN_BUF_SIZE 192
_Static_assert(sizeof(((app_settings_t *)0)->token) < WEB_TOKEN_BUF_SIZE,
               "local token buffer must hold app_settings_t.token");

static const char *const k_no_keys[1] = {0};

/* --- small response helpers ------------------------------------------ */
esp_err_t web_send_401(httpd_req_t *req)
{
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Bearer");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, "unauthorized\n", HTTPD_RESP_USE_STRLEN);
}

esp_err_t web_send_204(httpd_req_t *req)
{
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

esp_err_t web_send_text_status(httpd_req_t *req, const char *status, const char *text)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, text, HTTPD_RESP_USE_STRLEN);
}

esp_err_t web_send_json_status(httpd_req_t *req, const char *status, const char *json)
{
    if (json == NULL) {
        return web_send_text_status(req, "500 Internal Server Error", "render failed\n");
    }
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

esp_err_t web_send_json_owned(httpd_req_t *req, const char *status, char *json)
{
    esp_err_t err = web_send_json_status(req, status, json);
    free(json);
    return err;
}

/* --- request body ---------------------------------------------------- */
esp_err_t web_read_body_alloc(httpd_req_t *req, size_t max, char **out)
{
    *out = NULL;
    int total = req->content_len;
    if (total < 0) return ESP_ERR_INVALID_ARG;
    if ((size_t)total > max) return ESP_ERR_INVALID_SIZE;
    char *buf = malloc((size_t)total + 1);
    if (buf == NULL) return ESP_ERR_NO_MEM;
    int got = 0;
    int64_t start_us = esp_timer_get_time();
    while (got < total) {
        int r = httpd_req_recv(req, buf + got, total - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            /* Never wait forever on a stalled client: this runs on the
             * single httpd task, so an endless timeout loop would freeze
             * every other route (the exact "device offline" symptom). */
            if ((esp_timer_get_time() - start_us) > 10000000LL) {
                free(buf);
                return ESP_ERR_TIMEOUT;
            }
            continue;
        }
        if (r <= 0) {
            free(buf);
            return ESP_FAIL;
        }
        got += r;
    }
    buf[got] = '\0';
    *out = buf;
    return ESP_OK;
}

esp_err_t web_send_read_err(httpd_req_t *req, esp_err_t rc, const char *what)
{
    if (rc == ESP_ERR_NO_MEM) {
        return web_send_text_status(req, "500 Internal Server Error", "out of memory\n");
    }
    if (rc == ESP_ERR_INVALID_SIZE) {
        return web_send_text_status(req, "413 Payload Too Large", "request body too large\n");
    }
    if (rc == ESP_ERR_TIMEOUT) {
        return web_send_text_status(req, "408 Request Timeout", "request body timeout\n");
    }
    return web_send_text_status(req, "400 Bad Request", what);
}

/* --- auth ------------------------------------------------------------ */
bool web_current_token(char *out, size_t cap)
{
    /* Bounded 100 ms wait on the settings lock: auth must never sit behind a
     * stalled SD writer on the httpd or rescue task. */
    return app_settings_current_token(out, cap);
}

bool app_web_bearer_ok(const char *authorization_header)
{
    char token[WEB_TOKEN_BUF_SIZE];
    if (!web_current_token(token, sizeof(token))) return false;
    return web_bearer_value_matches(authorization_header, token);
}

const char *web_method_name(httpd_method_t m)
{
    switch (m) {
    case HTTP_POST: return "POST";
    case HTTP_PUT: return "PUT";
    case HTTP_DELETE: return "DELETE";
    case HTTP_PATCH: return "PATCH";
    default: return "GET";
    }
}

/* Read the Authorization header into `buf` (cap bytes). Returns NULL when
 * absent or too long to compare — the same cap the old inline compare used
 * (>= sizeof(buf) bytes -> false, so nothing larger is ever compared). */
static const char *web_auth_header_value(httpd_req_t *req, char *buf, size_t cap)
{
    size_t len = httpd_req_get_hdr_value_len(req, "Authorization");
    if (len == 0 || len >= cap) return NULL;
    if (httpd_req_get_hdr_value_str(req, "Authorization", buf, cap) != ESP_OK) {
        return NULL;
    }
    return buf;
}

/* Shared auth decision. `do_record` enables the event-ring record for
 * non-GET writes / always-auth routes (the same set the old call sites
 * recorded). `log_unconfigured` preserves the one historical ESP_LOGW for
 * POST /firmware/update when no token is configured; no other route ever
 * logged that, so it stays off for them. */
static bool web_authorize_common(httpd_req_t *req, bool do_record, bool log_unconfigured)
{
    const char *method = web_method_name(req->method);
    bool needs = web_route_needs_token(method, req->uri);

    char token[WEB_TOKEN_BUF_SIZE];
    char hdr[WEB_AUTH_HEADER_CAP];
    const char *configured_token = NULL;
    const char *header = NULL;
    if (needs) {
        if (web_current_token(token, sizeof(token))) {
            configured_token = token;
        } else if (log_unconfigured) {
            ESP_LOGW(TAG, "POST /firmware/update — auth token not configured");
        }
        if (configured_token != NULL) {
            header = web_auth_header_value(req, hdr, sizeof(hdr));
        }
    }

    /* Single source of truth: the pure decision (WEB_ALWAYS_AUTH + one
     * constant-time Bearer compare) decides allow for every route. Open
     * routes never touch the settings lock or read the header here, exactly
     * as before. */
    bool ok = web_auth_allows(method, req->uri, configured_token, header);

    /* Record rule reproduces the historical 29 call sites: every non-GET
     * write and the always-auth GET /settings/backup record once; read-only
     * GET routes don't call authorize so never reach here. */
    bool record = (req->method != HTTP_GET) || needs;
    if (ok && do_record && record) {
        char msg[128];
        snprintf(msg, sizeof(msg), "%.12s %.80s", method, req->uri);
        app_health_record(APP_EVENT_CONTROL, msg);
    }
    return ok;
}

/* Returns true when the request may proceed.
 *
 * Auth policy — single source of truth is WEB_ALWAYS_AUTH in
 * app_web_auth.c: the bearer token guards only the four always-auth
 * (destructive lifecycle) routes. Everyday controls — emotion / expression
 * animation, audio playback, volume, motion, look-at, dance, settings —
 * stay open on the LAN even when a token is configured: a token must not
 * turn every playback or animation button into a 401 prompt.
 * Always-auth routes require a configured non-empty token.
 * Successful allowed writes are recorded in the event ring. */
bool web_authorize(httpd_req_t *req)
{
    return web_authorize_common(req, true, false);
}

/* Same gate without recording an event; used only by POST /firmware/update,
 * which already records its own post-upload "POST /firmware/update %u bytes"
 * line. Preserves the historical unconfigured-token ESP_LOGW. */
bool web_authorize_quiet(httpd_req_t *req)
{
    return web_authorize_common(req, false, true);
}

/* --- JSON helpers ---------------------------------------------------- */
bool web_jfail(perr_t *e, const char *d)
{
    if (e != NULL) e->detail = d;
    return false;
}

bool web_only_keys(const cJSON *obj, const char *const *allowed, size_t n, perr_t *e)
{
    const cJSON *it = NULL;
    cJSON_ArrayForEach(it, obj) {
        if (it->string == NULL) return web_jfail(e, "non-string key");
        bool ok = false;
        for (size_t i = 0; i < n; ++i) {
            if (strcmp(it->string, allowed[i]) == 0) { ok = true; break; }
        }
        if (!ok) return web_jfail(e, "unknown key");
    }
    return true;
}

bool web_get_f32(const cJSON *o, const char *key, bool required, float def, float *out, perr_t *e)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, key);
    if (it == NULL) {
        if (required) return web_jfail(e, "missing required field");
        *out = def;
        return true;
    }
    if (!cJSON_IsNumber(it) || !isfinite(it->valuedouble)) return web_jfail(e, "bad value");
    *out = (float)it->valuedouble;
    return true;
}

bool web_get_u32(const cJSON *o, const char *key, bool required, uint32_t def, uint32_t *out, perr_t *e)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, key);
    if (it == NULL) {
        if (required) return web_jfail(e, "missing required field");
        *out = def;
        return true;
    }
    if (!cJSON_IsNumber(it)) return web_jfail(e, "bad value");
    double d = it->valuedouble;
    if (!isfinite(d) || d < 0 || d > 4294967295.0 || floor(d) != d) return web_jfail(e, "bad value");
    *out = (uint32_t)d;
    return true;
}

bool web_get_bool(const cJSON *o, const char *key, bool required, bool def, bool *out, perr_t *e)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, key);
    if (it == NULL) {
        if (required) return web_jfail(e, "missing required field");
        *out = def;
        return true;
    }
    if (!cJSON_IsBool(it)) return web_jfail(e, "bad value");
    *out = cJSON_IsTrue(it);
    return true;
}

bool web_get_str(const cJSON *o, const char *key, bool required, const char *def,
                    char *out, size_t cap, perr_t *e)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, key);
    if (it == NULL) {
        if (required) return web_jfail(e, "missing required field");
        if (def != NULL) strlcpy(out, def, cap);
        else out[0] = '\0';
        return true;
    }
    if (!cJSON_IsString(it) || it->valuestring == NULL) return web_jfail(e, "bad value");
    if (strlen(it->valuestring) >= cap) return web_jfail(e, "value too long");
    strlcpy(out, it->valuestring, cap);
    return true;
}

/* Parsers shared by HTTP handlers and MCP tools. */

bool web_parse_emotion_obj(const cJSON *o, char *emotion, size_t cap, uint32_t *hold_ms, perr_t *e)
{
    static const char *const keys[] = {"emotion", "hold_ms"};
    if (!web_only_keys(o, keys, 2, e)) return false;
    if (!web_get_str(o, "emotion", true, NULL, emotion, cap, e)) return false;
    if (!app_core_valid_emotion(emotion)) return web_jfail(e, "unknown emotion");
    if (!web_get_u32(o, "hold_ms", false, APP_EMOTION_HOLD_DEFAULT_MS, hold_ms, e)) return false;
    return true;
}

bool web_parse_look_at_obj(const cJSON *o, float *pan, float *tilt, uint32_t *hold_ms, perr_t *e)
{
    static const char *const keys[] = {"pan_deg", "tilt_deg", "hold_ms"};
    if (!web_only_keys(o, keys, 3, e)) return false;
    if (!web_get_f32(o, "pan_deg", true, 0, pan, e)) return false;
    if (!web_get_f32(o, "tilt_deg", true, 0, tilt, e)) return false;
    if (!web_get_u32(o, "hold_ms", false, APP_EMOTION_HOLD_DEFAULT_MS, hold_ms, e)) return false;
    return true;
}

bool web_parse_look_at_point_obj(const cJSON *o, float *x, float *y, float *z,
                                    uint32_t *hold_ms, perr_t *e)
{
    static const char *const keys[] = {"x", "y", "z", "hold_ms"};
    if (!web_only_keys(o, keys, 4, e)) return false;
    if (!web_get_f32(o, "x", true, 0, x, e)) return false;
    if (!web_get_f32(o, "y", true, 0, y, e)) return false;
    if (!web_get_f32(o, "z", true, 0, z, e)) return false;
    if (!web_get_u32(o, "hold_ms", false, APP_EMOTION_HOLD_DEFAULT_MS, hold_ms, e)) return false;
    float planar_sq = (*x) * (*x) + (*z) * (*z);
    if (planar_sq + (*y) * (*y) < 1e-6f) return web_jfail(e, "target is at the origin");
    return true;
}

bool web_parse_face_target_obj(const cJSON *o, float *x, float *y, uint32_t *hold_ms, perr_t *e)
{
    static const char *const keys[] = {"x", "y", "hold_ms"};
    if (!web_only_keys(o, keys, 3, e)) return false;
    if (!web_get_f32(o, "x", true, 0, x, e)) return false;
    if (!web_get_f32(o, "y", true, 0, y, e)) return false;
    if (*x < -1.0f || *x > 1.0f || *y < -1.0f || *y > 1.0f) return web_jfail(e, "bad value");
    if (!web_get_u32(o, "hold_ms", false, APP_EMOTION_HOLD_DEFAULT_MS, hold_ms, e)) return false;
    return true;
}

bool web_parse_single_u32_obj(const cJSON *o, const char *key, uint32_t def,
                                 uint32_t *out, perr_t *e)
{
    const char *const keys[] = {key};
    if (!web_only_keys(o, keys, 1, e)) return false;
    return web_get_u32(o, key, false, def, out, e);
}

bool web_parse_motion_obj(const cJSON *o, char *motion, size_t cap, perr_t *e)
{
    static const char *const keys[] = {"motion"};
    if (!web_only_keys(o, keys, 1, e)) return false;
    if (!web_get_str(o, "motion", true, NULL, motion, cap, e)) return false;
    if (!app_core_valid_motion(motion)) return web_jfail(e, "unknown motion");
    return true;
}

bool web_parse_volume_obj(const cJSON *o, uint32_t *level, perr_t *e)
{
    static const char *const keys[] = {"level"};
    if (!web_only_keys(o, keys, 1, e)) return false;
    if (!web_get_u32(o, "level", true, 0, level, e)) return false;
    if (*level > 100) return web_jfail(e, "level out of range");
    return true;
}

bool web_parse_mute_obj(const cJSON *o, bool *muted, perr_t *e)
{
    static const char *const keys[] = {"muted"};
    if (!web_only_keys(o, keys, 1, e)) return false;
    return web_get_bool(o, "muted", true, false, muted, e);
}

bool web_parse_camera_mode_obj(const cJSON *o, bool *enabled, perr_t *e)
{
    static const char *const keys[] = {"enabled"};
    if (!web_only_keys(o, keys, 1, e)) return false;
    return web_get_bool(o, "enabled", true, false, enabled, e);
}

bool web_parse_toast_obj(const cJSON *o, char *level, size_t lcap,
                            char *message, size_t mcap, perr_t *e)
{
    static const char *const keys[] = {"level", "message"};
    if (!web_only_keys(o, keys, 2, e)) return false;
    if (!web_get_str(o, "level", true, NULL, level, lcap, e)) return false;
    if (!web_get_str(o, "message", false, "", message, mcap, e)) return false;
    return true;
}

bool web_parse_behavior_obj(const cJSON *o, char *field, size_t fcap, bool *value, perr_t *e)
{
    static const char *const keys[] = {"field", "value"};
    if (!web_only_keys(o, keys, 2, e)) return false;
    if (!web_get_str(o, "field", true, NULL, field, fcap, e)) return false;
    return web_get_bool(o, "value", true, false, value, e);
}

bool web_parse_head_offsets_obj(const cJSON *o, float *yaw, float *tilt, perr_t *e)
{
    static const char *const keys[] = {"yaw_offset_deg", "tilt_offset_deg"};
    if (!web_only_keys(o, keys, 2, e)) return false;
    if (!web_get_f32(o, "yaw_offset_deg", true, 0, yaw, e)) return false;
    if (!web_get_f32(o, "tilt_offset_deg", true, 0, tilt, e)) return false;
    if (fabsf(*yaw) > APP_HEAD_OFFSET_LIMIT_DEG ||
        fabsf(*tilt) > APP_HEAD_OFFSET_LIMIT_DEG) {
        return web_jfail(e, "offset out of range");
    }
    return true;
}

bool web_parse_speak_obj(const cJSON *o, char *phrase, size_t pcap,
                            char *locale, size_t lcap, perr_t *e)
{
    static const char *const keys[] = {"phrase", "locale"};
    if (!web_only_keys(o, keys, 2, e)) return false;
    if (!web_get_str(o, "phrase", true, NULL, phrase, pcap, e)) return false;
    if (!web_get_str(o, "locale", false, "en", locale, lcap, e)) return false;
    return true;
}

bool web_parse_no_args(const cJSON *o, perr_t *e)
{
    return web_only_keys(o, k_no_keys, 0, e);
}

/* Parse a request body into a JSON object; on failure returns NULL and
 * sets *rc to an esp_err_t appropriate for web_send_read_err. */
cJSON *web_read_json_obj(httpd_req_t *req, size_t max, esp_err_t *rc)
{
    char *body = NULL;
    esp_err_t r = web_read_body_alloc(req, max, &body);
    if (r != ESP_OK) {
        *rc = r;
        return NULL;
    }
    if (body[0] == '\0') {
        free(body);
        *rc = ESP_ERR_INVALID_ARG;
        return NULL;
    }
    cJSON *root = cJSON_Parse(body);
    free(body);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        *rc = ESP_ERR_INVALID_ARG;
        return NULL;
    }
    *rc = ESP_OK;
    return root;
}

/* --- crash log helpers ---------------------------------------------- */
#define CRASH_BUF_BYTES 4096

/* Returns ESP_OK with *out allocated on success; ESP_ERR_NOT_FOUND when
 * no crash is recorded; ESP_ERR_INVALID_STATE when SD is unavailable;
 * ESP_FAIL on read failure. */
esp_err_t web_read_crash_text(char **out)
{
    *out = NULL;
    if (!bsp_sd_mounted()) return ESP_ERR_INVALID_STATE;
    char *buf = malloc(CRASH_BUF_BYTES);
    if (buf == NULL) return ESP_ERR_NO_MEM;
    esp_err_t err = bsp_sd_read_text(BSP_SD_CRASH_PATH, buf, CRASH_BUF_BYTES, NULL);
    if (err == ESP_ERR_NOT_FOUND) {
        free(buf);
        return ESP_ERR_NOT_FOUND;
    }
    if (err != ESP_OK) {
        free(buf);
        return ESP_FAIL;
    }
    *out = buf;
    return ESP_OK;
}

bool web_body_confirms_erase(const char *body)
{
    const char *key = "\"confirm\"";
    const char *search = body;
    while (search != NULL) {
        const char *idx = strstr(search, key);
        if (idx == NULL) return false;
        const char *after = idx + strlen(key);
        while (*after == ' ' || *after == '\t' || *after == '\n' || *after == '\r') after++;
        if (*after == ':') {
            after++;
            while (*after == ' ' || *after == '\t' || *after == '\n' || *after == '\r') after++;
            if (strncmp(after, "\"erase\"", 7) == 0) return true;
        }
        search = idx + strlen(key);
    }
    return false;
}
