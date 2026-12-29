#include "app_web_internal.h"

/* System routes: settings, boot mode switch, crash log, camera capture,
 * lifecycle (restart / factory-reset) and OTA upload. */

/* --- GET /settings, /settings/backup, PUT /settings ------------------ */
esp_err_t h_settings(httpd_req_t *req)
{
    char *json = app_settings_render_json(true);
    if (json == NULL) {
        return web_send_text_status(req, "503 Service Unavailable", "config snapshot unavailable\n");
    }
    return web_send_json_owned(req, "200 OK", json);
}

esp_err_t h_settings_backup(httpd_req_t *req)
{
    /* Unredacted config (Wi-Fi PSK + auth token) stays behind the gate. */
    if (!web_authorize(req)) return web_send_401(req);
    char *json = app_settings_render_json(false);
    if (json == NULL) {
        return web_send_text_status(req, "503 Service Unavailable", "config snapshot unavailable\n");
    }
    return web_send_json_owned(req, "200 OK", json);
}

esp_err_t h_settings_put(httpd_req_t *req)
{
    if (!web_authorize(req)) return web_send_401(req);
    char *body = NULL;
    esp_err_t rc = web_read_body_alloc(req, 4096, &body);
    if (rc != ESP_OK) return web_send_read_err(req, rc, "invalid request body\n");

    bool reboot_required = false;
    esp_err_t err = app_settings_put_json(body, &reboot_required);
    free(body);
    if (err == ESP_ERR_INVALID_ARG) {
        return web_send_text_status(req, "400 Bad Request", "invalid settings body\n");
    }
    if (err == ESP_ERR_INVALID_STATE) {
        return web_send_text_status(req, "503 Service Unavailable", "no SD card mounted\n");
    }
    if (err != ESP_OK) {
        return web_send_text_status(req, "500 Internal Server Error", "config write failed\n");
    }
    app_core_apply_settings();
    app_health_record(APP_EVENT_LIFECYCLE, "settings persisted");
    char out[48];
    snprintf(out, sizeof(out), "{\"reboot_required\":%s}\n", reboot_required ? "true" : "false");
    return web_send_json_status(req, "200 OK", out);
}

/* --- POST /boot/mode ------------------------------------------------- */
esp_err_t h_boot_mode_post(httpd_req_t *req)
{
    if (!web_authorize(req)) return web_send_401(req);
    char *body = NULL;
    esp_err_t rc = web_read_body_alloc(req, 512, &body);
    if (rc != ESP_OK) {
        return web_send_read_err(req, rc,
                             "boot/mode requires {\"mode\":\"recovery\"|\"normal\"}\n");
    }
    bool recovery = strstr(body, "\"recovery\"") != NULL;
    bool normal = strstr(body, "\"normal\"") != NULL;
    free(body);
    if (!recovery && !normal) {
        return web_send_text_status(req, "400 Bad Request",
                                "boot/mode requires {\"mode\":\"recovery\"|\"normal\"}\n");
    }
    app_boot_request_mode(recovery);
    app_health_record(APP_EVENT_LIFECYCLE,
                      recovery ? "boot mode → recovery requested"
                               : "boot mode → normal requested");
    return web_send_json_owned(req, "200 OK", app_core_boot_mode_json());
}

/* --- GET/POST /crash ------------------------------------------------- */
esp_err_t h_crash_get(httpd_req_t *req)
{
    char *text = NULL;
    esp_err_t err = web_read_crash_text(&text);
    if (err == ESP_ERR_INVALID_STATE) {
        return web_send_text_status(req, "503 Service Unavailable", "no SD card mounted\n");
    }
    if (err == ESP_ERR_NOT_FOUND) {
        return web_send_text_status(req, "404 Not Found", "no crash recorded\n");
    }
    if (err != ESP_OK) {
        return web_send_text_status(req, "500 Internal Server Error", "crash log read failed\n");
    }
    httpd_resp_set_type(req, "text/plain");
    esp_err_t rc = httpd_resp_send(req, text, HTTPD_RESP_USE_STRLEN);
    free(text);
    return rc;
}

esp_err_t h_crash_clear(httpd_req_t *req)
{
    if (!web_authorize(req)) return web_send_401(req);
    if (!bsp_sd_mounted()) {
        return web_send_text_status(req, "503 Service Unavailable", "no SD card mounted\n");
    }
    bsp_sd_bus_begin();
    int rc = unlink(BSP_SD_CRASH_PATH);
    int saved_errno = errno;
    bsp_sd_bus_end();
    if (rc != 0 && saved_errno != ENOENT) {
        return web_send_text_status(req, "500 Internal Server Error", "crash log delete failed\n");
    }
    return web_send_204(req);
}

/* --- camera routes --------------------------------------------------- */
esp_err_t h_camera_mode(httpd_req_t *req)
{
    if (!web_authorize(req)) return web_send_401(req);
    esp_err_t rc;
    cJSON *root = web_read_json_obj(req, 512, &rc);
    if (root == NULL) return web_send_read_err(req, rc, "invalid request body\n");
    bool enabled = false;
    perr_t e = {0};
    bool ok = web_parse_camera_mode_obj(root, &enabled, &e);
    cJSON_Delete(root);
    if (!ok) return web_send_text_status(req, "400 Bad Request", "invalid request body\n");
    app_core_set_camera_mode(enabled);
    return web_send_204(req);
}

esp_err_t h_camera_capture(httpd_req_t *req)
{
    if (!web_authorize(req)) return web_send_401(req);
    app_camera_request_capture();
    app_health_record(APP_EVENT_CONTROL, "camera capture requested");
    return web_send_text_status(req, "202 Accepted", "capture queued\n");
}

esp_err_t h_camera_snapshot(httpd_req_t *req)
{
    if (!bsp_sd_mounted()) {
        return web_send_text_status(req, "503 Service Unavailable", "storage unavailable\n");
    }
    bsp_sd_bus_begin();
    FILE *fp = fopen(BSP_SD_CAPTURE_PATH, "rb");
    if (fp == NULL) {
        int saved_errno = errno;
        bsp_sd_bus_end();
        if (saved_errno == ENOENT) {
            return web_send_text_status(req, "404 Not Found",
                                    "no capture available — POST /camera/capture first\n");
        }
        return web_send_text_status(req, "503 Service Unavailable", "SD read failed\n");
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        bsp_sd_bus_end();
        return web_send_text_status(req, "503 Service Unavailable", "SD read failed\n");
    }
    long size = ftell(fp);
    const long max_size = 320 * 240 * 2;
    if (size < 0 || size > max_size) {
        fclose(fp);
        bsp_sd_bus_end();
        return web_send_text_status(req, "503 Service Unavailable", "SD read failed\n");
    }
    rewind(fp);
    uint8_t *buf = NULL;
    if (size > 0) {
        buf = malloc((size_t)size);
        if (buf == NULL) {
            fclose(fp);
            bsp_sd_bus_end();
            return web_send_text_status(req, "500 Internal Server Error", "out of memory\n");
        }
    }
    size_t got = size > 0 ? fread(buf, 1, (size_t)size, fp) : 0;
    fclose(fp);
    bsp_sd_bus_end();
    if (size > 0 && got != (size_t)size) {
        free(buf);
        return web_send_text_status(req, "503 Service Unavailable", "SD read failed\n");
    }
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "X-Frame-Format", "rgb565be");
    httpd_resp_set_hdr(req, "X-Frame-Width", "320");
    httpd_resp_set_hdr(req, "X-Frame-Height", "240");
    esp_err_t err = httpd_resp_send(req, (const char *)buf, size);
    free(buf);
    return err;
}

/* --- lifecycle routes ------------------------------------------------ */
static void restart_timer_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

static void schedule_restart(void)
{
    static esp_timer_handle_t s_timer;
    if (s_timer == NULL) {
        esp_timer_create_args_t args = {
            .callback = restart_timer_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "restart",
        };
        if (esp_timer_create(&args, &s_timer) != ESP_OK) {
            esp_restart();
            return;
        }
    }
    esp_timer_stop(s_timer);
    if (esp_timer_start_once(s_timer, 200 * 1000) != ESP_OK) {
        esp_restart();
    }
}

esp_err_t h_restart(httpd_req_t *req)
{
    if (!web_authorize(req)) return web_send_401(req);
    app_health_record(APP_EVENT_LIFECYCLE, "restart requested");
    esp_err_t err = web_send_text_status(req, "202 Accepted", "rebooting\n");
    schedule_restart();
    return err;
}

esp_err_t h_factory_reset(httpd_req_t *req)
{
    if (!web_authorize(req)) return web_send_401(req);
    char *body = NULL;
    esp_err_t rc = web_read_body_alloc(req, 512, &body);
    if (rc != ESP_OK) {
        return web_send_read_err(req, rc,
                             "factory-reset requires body {\"confirm\":\"erase\"}\n");
    }
    bool confirmed = web_body_confirms_erase(body);
    free(body);
    if (!confirmed) {
        return web_send_text_status(req, "400 Bad Request",
                                "factory-reset requires body {\"confirm\":\"erase\"}\n");
    }
    if (!bsp_sd_mounted()) {
        return web_send_text_status(req, "503 Service Unavailable", "no SD card mounted\n");
    }
    /* Rust delete list (STACKCHAN.RON / STKCFG.NEW / BONDS.BIN / BONDS.NEW /
     * CAPTURE.565 / CRASH.LOG) plus C's RUNTIME.RON selection store. */
    static const char *const files[] = {
        "/sd/STACKCHAN.RON", "/sd/STKCFG.NEW", "/sd/RUNTIME.RON", "/sd/RUNTIME.NEW",
        "/sd/BONDS.BIN", "/sd/BONDS.NEW", "/sd/CAPTURE.565", "/sd/CRASH.LOG",
    };
    bool failed = false;
    bsp_sd_bus_begin();
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i) {
        if (unlink(files[i]) != 0 && errno != ENOENT) {
            ESP_LOGW(TAG, "factory-reset: delete %s failed (errno=%d)", files[i], errno);
            failed = true;
        }
    }
    bsp_sd_bus_end();
    if (failed) {
        return web_send_text_status(req, "500 Internal Server Error", "wipe failed\n");
    }
    app_health_record(APP_EVENT_LIFECYCLE, "factory-reset requested");
    esp_err_t err = web_send_text_status(req, "202 Accepted", "wiped, rebooting\n");
    schedule_restart();
    return err;
}

/* POST /firmware/update — mirrors Rust handle_post_firmware_update order:
 *   401 always-auth -> 409 in-flight -> 503 OTA disabled -> 413 cap -> 400 truncated
 *   -> 200 verified+flashed (then soft reset 200 ms later). */
esp_err_t h_firmware_update(httpd_req_t *req)
{
    /* Always-auth first: non-empty configured token required, even when
     * OTA is compiled out, so an unauthenticated caller always sees 401.
     * web_authorize_quiet preserves the historical unconfigured-token
     * ESP_LOGW and does not add a second POST /firmware/update event. */
    if (!web_authorize_quiet(req)) {
        return web_send_401(req);
    }

    if (!web_ota_begin()) {
        ESP_LOGW(TAG, "POST /firmware/update — refused, another OTA in flight");
        return web_send_text_status(req, "409 Conflict",
                                "ota already in flight; retry shortly or after reboot\n");
    }

    if (!app_ota_enabled()) {
        ESP_LOGW(TAG, "POST /firmware/update — OTA compiled out");
        web_ota_end();
        return web_send_text_status(req, "503 Service Unavailable",
                                "ota disabled in this build (STACKCHAN_OTA_PUBLIC_KEY unset)\n");
    }

    size_t clen = req->content_len;
    if (clen > APP_OTA_MAX_REQUEST_BYTES) {
        web_ota_end();
        return web_send_text_status(req, "413 Payload Too Large",
                                "ota image exceeds the 4 MiB cap\n");
    }
    if (clen < APP_OTA_HEADER_LEN + APP_OTA_SIGNATURE_LEN) {
        web_ota_end();
        return web_send_text_status(req, "400 Bad Request", "ota image truncated\n");
    }

    uint8_t *body = (uint8_t *)heap_caps_malloc(clen, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (body == NULL) body = (uint8_t *)malloc(clen);
    if (body == NULL) {
        web_ota_end();
        return web_send_text_status(req, "500 Internal Server Error", "out of memory\n");
    }
    size_t got = 0;
    const int64_t ota_start_us = esp_timer_get_time();
    const int64_t ota_deadline_us = 120LL * 1000LL * 1000LL; /* 120 s wall clock cap */
    while (got < clen) {
        int r = httpd_req_recv(req, (char *)body + got, clen - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            if ((esp_timer_get_time() - ota_start_us) > ota_deadline_us) {
                ESP_LOGW(TAG, "POST /firmware/update — upload timed out at %u/%u bytes",
                         (unsigned)got, (unsigned)clen);
                free(body);
                web_ota_end();
                return web_send_text_status(req, "408 Request Timeout",
                                        "ota upload timed out\n");
            }
            continue;
        }
        if (r <= 0) {
            free(body);
            web_ota_end();
            return web_send_text_status(req, "400 Bad Request", "ota image truncated\n");
        }
        got += (size_t)r;
    }
    ESP_LOGI(TAG, "POST /firmware/update — body received (%u bytes), verifying",
             (unsigned)got);
    char evmsg[64];
    snprintf(evmsg, sizeof(evmsg), "POST /firmware/update %u bytes", (unsigned)got);
    app_health_record(APP_EVENT_CONTROL, evmsg);

    app_ota_result_t res = app_ota_perform_update(body, clen);
    free(body);
    if (res == APP_OTA_OK) {
        ESP_LOGI(TAG, "http: OTA flush succeeded — soft-resetting in 200 ms to boot the new image");
        /* s_ota_in_flight deliberately stays claimed until the reboot (and
         * schedule_restart guarantees the reboot happens): a second upload
         * that is still in flight when the first flashes must be answered
         * 409, not allowed to re-flash the armed slot behind the trial
         * arm. The flag dies with the 200 ms reset anyway. */
        esp_err_t err = web_send_text_status(req, "200 OK", "ota verified + flashed; rebooting\n");
        schedule_restart();
        return err;
    }
    web_ota_end();
    switch (res) {
    case APP_OTA_DISABLED:
        return web_send_text_status(req, "503 Service Unavailable", "ota disabled in this build\n");
    case APP_OTA_FLASH_UNAVAILABLE:
        return web_send_text_status(req, "503 Service Unavailable", "flash peripheral unavailable\n");
    case APP_OTA_BAD_SIGNATURE:
        return web_send_text_status(req, "403 Forbidden", "signature verification failed\n");
    case APP_OTA_BAD_IMAGE:
        return web_send_text_status(req, "400 Bad Request", "image rejected\n");
    default:
        return web_send_text_status(req, "500 Internal Server Error", "flash write failed\n");
    }
}
