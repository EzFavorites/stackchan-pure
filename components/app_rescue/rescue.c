#include "app_rescue.h"

#include "app_boot.h"
#include "app_health.h"
#include "app_web.h"
#include "app_wifi.h"

#include <cJSON.h>
#include <esp_app_desc.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "app/rescue";

static uint32_t rescue_uptime_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

static esp_err_t r_text(httpd_req_t *req, const char *status, const char *text)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, text);
}

static esp_err_t r_json_owned(httpd_req_t *req, cJSON *root)
{
    if (root == NULL) return r_text(req, "500 Internal Server Error", "render failed\n");
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) return r_text(req, "500 Internal Server Error", "render failed\n");
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, json);
    free(json);
    return err;
}

static esp_err_t r_root(httpd_req_t *req)
{
    return r_text(req, "200 OK",
                  "StackChan rescue server\n"
                  "GET  /health\n"
                  "GET  /boot/mode\n"
                  "GET  /tasks\n"
                  "GET  /crash\n"
                  "POST /restart (Authorization: Bearer <token>)\n");
}

static esp_err_t r_health(httpd_req_t *req)
{
    const app_boot_info_t *bi = app_boot_info();
    const esp_app_desc_t *desc = esp_app_get_description();

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "mode", app_boot_is_recovery() ? "recovery" : "normal");
    cJSON_AddBoolToObject(root, "recovery", app_boot_is_recovery());
    cJSON_AddStringToObject(root, "reset_reason",
                            app_boot_reset_reason_str(bi->reset_reason));
    cJSON_AddNumberToObject(root, "crash_streak", (double)app_boot_crash_streak());
    cJSON_AddNumberToObject(root, "last_fault", (double)bi->last_fault);
    cJSON_AddBoolToObject(root, "crash_pending", app_boot_crash_pending());
    cJSON_AddNumberToObject(root, "uptime_ms", (double)rescue_uptime_ms());
    cJSON_AddNumberToObject(root, "free_heap_bytes", (double)esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "min_free_heap_bytes", (double)esp_get_minimum_free_heap_size());
    cJSON_AddStringToObject(root, "version", desc != NULL ? desc->version : "unknown");
    cJSON_AddBoolToObject(root, "wifi_connected", app_wifi_link_ok());
    cJSON_AddStringToObject(root, "ip", app_wifi_ip_string());
    cJSON_AddBoolToObject(root, "boot_complete", app_boot_boot_complete());
    return r_json_owned(req, root);
}

static esp_err_t r_boot_mode(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "mode", app_boot_is_recovery() ? "recovery" : "normal");
    cJSON_AddNumberToObject(root, "crash_streak", (double)app_boot_crash_streak());
    return r_json_owned(req, root);
}

static esp_err_t r_tasks(httpd_req_t *req)
{
    char *json = app_health_tasks_json();
    if (json == NULL) {
        cJSON *root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "available", false);
        return r_json_owned(req, root);
    }
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, json);
    free(json);
    return err;
}

static esp_err_t r_crash(httpd_req_t *req)
{
    char buf[640];
    size_t n = app_boot_render_crash_log(buf, sizeof(buf));
    if (n == 0) return r_text(req, "404 Not Found", "no crash recorded\n");
    return r_text(req, "200 OK", buf);
}

static void rescue_restart_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

static esp_err_t r_restart(httpd_req_t *req)
{
    char hdr[256];
    esp_err_t hrc = httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr));
    bool tok_ok = (hrc == ESP_OK) && app_web_bearer_ok(hdr);
    if (!tok_ok) {
        ESP_LOGW(TAG, "rescue /restart rejected: auth_hdr=%s bearer_ok=%d",
                 hrc == ESP_OK ? "present" : esp_err_to_name(hrc), (int)tok_ok);
        httpd_resp_set_hdr(req, "WWW-Authenticate", "Bearer");
        return r_text(req, "401 Unauthorized",
                      "unauthorized (a non-empty token must be configured)\n");
    }
    esp_err_t err = r_text(req, "202 Accepted", "rebooting\n");
    esp_timer_handle_t timer = NULL;
    esp_timer_create_args_t args = {
        .callback = rescue_restart_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "rescue_rst",
    };
    if (esp_timer_create(&args, &timer) != ESP_OK) {
        esp_restart();
        return err;
    }
    esp_timer_start_once(timer, 200 * 1000);
    return err;
}

static const httpd_uri_t s_rescue_routes[] = {
    {.uri = "/", .method = HTTP_GET, .handler = r_root},
    {.uri = "/health", .method = HTTP_GET, .handler = r_health},
    {.uri = "/boot/mode", .method = HTTP_GET, .handler = r_boot_mode},
    {.uri = "/tasks", .method = HTTP_GET, .handler = r_tasks},
    {.uri = "/crash", .method = HTTP_GET, .handler = r_crash},
    {.uri = "/restart", .method = HTTP_POST, .handler = r_restart},
};

esp_err_t app_rescue_start(uint16_t port)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = port;
    /* HTTPD_DEFAULT_CONFIG() sets ctrl_port = ESP_HTTPD_DEF_CTRL_PORT (32768),
     * the SAME port the main dashboard server uses. Two httpd servers in one
     * process must not share a ctrl socket: the second httpd_start() then
     * fails with "error in creating ctrl socket (112)" and its whole server
     * (port 80) never comes up. Give the rescue surface its own ctrl port. */
    cfg.ctrl_port = 32769;
    cfg.max_open_sockets = 4;
    cfg.max_uri_handlers = 12;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 3;
    cfg.send_wait_timeout = 3;
    cfg.stack_size = 6144;
    /* Higher priority than the main dashboard server so the rescue surface
     * still answers when the main httpd task is busy in a long handler. */
    cfg.task_priority = 6;

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "rescue server failed to start on port %u: %s",
                 (unsigned)port, esp_err_to_name(err));
        return err;
    }
    for (size_t i = 0; i < sizeof(s_rescue_routes) / sizeof(s_rescue_routes[0]); ++i) {
        esp_err_t rerr = httpd_register_uri_handler(server, &s_rescue_routes[i]);
        if (rerr != ESP_OK) {
            ESP_LOGW(TAG, "rescue route %s failed: %s",
                     s_rescue_routes[i].uri, esp_err_to_name(rerr));
        }
    }
    ESP_LOGI(TAG, "rescue server on port %u (GET /health /boot/mode /tasks /crash; POST /restart)",
             (unsigned)port);
    return ESP_OK;
}
