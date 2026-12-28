#include "app_web_internal.h"
#include "app_audio.h"
#include "app_boot.h"
#include "app_core.h"
#include "app_health.h"
#include "app_ota.h"
#include "app_sensors.h"
#include "app_settings.h"
#include "bsp_cores3.h"
#include "bsp_sd.h"

#include <cJSON.h>
#include <errno.h>
#include <fcntl.h>
#include <esp_http_server.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <lwip/sockets.h>

/* Auto-generated embedding of web/dist/index.html. */
extern const uint8_t web_asset_index_html[];
extern const unsigned int web_asset_index_html_len;

/* Network state mirrored locally for the web guard probe. Written from the
 * WiFi event task even before app_web_init(); plain stores are fine. */
volatile bool s_net_connected;
char s_net_ip[20] = "0.0.0.0";
volatile bool s_web_ready;
volatile bool s_ota_in_flight;
static portMUX_TYPE s_ota_flag_mux = portMUX_INITIALIZER_UNLOCKED;
static httpd_handle_t s_server;
#define WS_MAX_TASKS 3
volatile int s_ws_tasks;

void app_web_set_net_state(bool connected, const char *ip)
{
    /* Snapshots are rendered from app_core; keep the two in sync for
     * callers that only know about app_web. */
    s_net_connected = connected;
    strlcpy(s_net_ip, (ip != NULL && ip[0] != '\0') ? ip : "0.0.0.0", sizeof(s_net_ip));
    app_core_set_net_state(connected, ip);
}

#define HTTPD_TXRX_TAG "httpd_txrx"


/* --- GET / : embedded dashboard -------------------------------------- */
static esp_err_t h_root(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, (const char *)web_asset_index_html,
                           web_asset_index_html_len);
}

/* --- control-plane guard --------------------------------------------- */
bool app_web_is_busy(void)
{
    return web_ota_in_flight();
}

/* s_ota_in_flight is read by the control-plane guard loop (same TU) and
 * toggled by the OTA handler on the httpd task; protect check-then-set /
 * set-false with a spinlock so a concurrent guard probe can never observe
 * a half-transition (the guard skips its probe while an upload runs). */
bool web_ota_begin(void)
{
    bool claimed = false;
    portENTER_CRITICAL(&s_ota_flag_mux);
    if (!s_ota_in_flight) {
        s_ota_in_flight = true;
        claimed = true;
    }
    portEXIT_CRITICAL(&s_ota_flag_mux);
    return claimed;
}

void web_ota_end(void)
{
    portENTER_CRITICAL(&s_ota_flag_mux);
    s_ota_in_flight = false;
    portEXIT_CRITICAL(&s_ota_flag_mux);
}

bool web_ota_in_flight(void)
{
    bool v = false;
    portENTER_CRITICAL(&s_ota_flag_mux);
    v = s_ota_in_flight;
    portEXIT_CRITICAL(&s_ota_flag_mux);
    return v;
}

/* Returns 0 on success, or a stage code (1..8) describing where the
 * loopback probe failed (recorded in the guard log / fault message). */
static int web_probe_once(void)
{
    if (!s_net_connected) return 0; /* net-watch owns the offline case */
    const char *ip = s_net_ip;
    if (ip[0] == '\0' || strcmp(ip, "0.0.0.0") == 0) return 0;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 1; /* socket pool exhausted / ENFILE */
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(CONFIG_APP_WEB_PORT);
    sa.sin_addr.s_addr = inet_addr(ip);

    int r = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (r < 0 && errno != EINPROGRESS) {
        close(fd);
        return 2;
    }
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLOUT;
    pfd.revents = 0;
    if (poll(&pfd, 1, 1200) <= 0) {
        close(fd);
        return 3;
    }
    int soerr = 0;
    socklen_t sl = sizeof(soerr);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) != 0 || soerr != 0) {
        close(fd);
        return 4;
    }
    static const char req[] =
        "GET /health HTTP/1.1\r\nHost: stackchan\r\nConnection: close\r\n\r\n";
    if (send(fd, req, sizeof(req) - 1, 0) <= 0) {
        close(fd);
        return 5;
    }
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (poll(&pfd, 1, 1500) <= 0) {
        close(fd);
        return 6;
    }
    char buf[96];
    int n = recv(fd, buf, sizeof(buf) - 1, 0);
    close(fd);
    if (n <= 0) return 7;
    buf[n] = '\0';
    return strstr(buf, " 200 ") != NULL ? 0 : 8;
}

static void web_guard_task(void *arg)
{
    (void)arg;
    int fails = 0;
    ESP_LOGI(TAG, "web-guard: probing GET /health every 4 s (3 misses -> controlled reset)");
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(4000));
        if (web_ota_in_flight()) {
            /* Legitimate long handler: rescue server (8081) remains up. */
            fails = 0;
            continue;
        }
        if (!s_net_connected) {
            fails = 0;
            continue;
        }
        int stage = web_probe_once();
        if (stage != 0) {
            /* One quick in-cycle retry absorbs a transient squall (e.g. a
             * brief lwIP socket-pool spike while SNTP/DNS settles) before
             * it counts as a miss; a wedged httpd fails both. */
            int saved = errno;
            vTaskDelay(pdMS_TO_TICKS(800));
            stage = web_probe_once();
            ESP_LOGW(TAG, "web-guard: probe retry %s (first stage=%d errno=%d)",
                     stage == 0 ? "succeeded" : "failed", 0, saved);
        }
        if (stage == 0) {
            if (fails > 0) ESP_LOGI(TAG, "web-guard: control plane responsive again");
            fails = 0;
        } else {
            fails++;
            ESP_LOGW(TAG, "web-guard: /health probe failed (%d/3, stage=%d errno=%d)",
                     fails, stage, errno);
            if (fails >= 3) {
                char why[160];
                snprintf(why, sizeof(why),
                         "web-guard: GET /health failed 3 consecutive probes "
                         "(last stage=%d errno=%d) — httpd task wedged",
                         stage, errno);
                app_boot_fault_restart(APP_BOOT_FAULT_WEB_STALE, why);
            }
        }
    }
}

void app_web_start_guard(void)
{
    if (!s_web_ready) {
        ESP_LOGW(TAG, "web-guard: main HTTP server not ready, guard not started");
        return;
    }
    /* Stack to PSRAM (fallback INTERNAL) so BLE's 56 KiB boot reserve holds:
     * web_guard only probes GET /health over HTTP, no flash write. */
    if (xTaskCreatePinnedToCoreWithCaps(web_guard_task, "web_guard", 4096, NULL, 4, NULL,
                                        tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (xTaskCreatePinnedToCoreWithCaps(web_guard_task, "web_guard", 4096, NULL, 4, NULL,
                                            tskNO_AFFINITY,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            ESP_LOGE(TAG, "web-guard: task create failed");
        }
    }
}

/* --- route table ----------------------------------------------------- */
/* Route registration carries NO auth fields: which of these routes are
 * always-auth is decided solely by WEB_ALWAYS_AUTH in app_web_auth.c
 * (POST /restart, POST /factory-reset, POST /firmware/update,
 * GET /settings/backup). */
static const httpd_uri_t s_routes[] = {
    {.uri = "/", .method = HTTP_GET, .handler = h_root},
    {.uri = "/index.html", .method = HTTP_GET, .handler = h_root},
    {.uri = "/health", .method = HTTP_GET, .handler = h_health},
    {.uri = "/boot/mode", .method = HTTP_GET, .handler = h_boot_mode},
    {.uri = "/boot/mode", .method = HTTP_POST, .handler = h_boot_mode_post},
    {.uri = "/state", .method = HTTP_GET, .handler = h_state},
    {.uri = "/state/stream", .method = HTTP_GET, .handler = h_state_stream},
    {.uri = "/state/ws", .method = HTTP_GET, .handler = h_state_ws, .is_websocket = true},
    {.uri = "/sensors", .method = HTTP_GET, .handler = h_sensors},
    {.uri = "/sensor-history", .method = HTTP_GET, .handler = h_sensor_history},
    {.uri = "/tasks", .method = HTTP_GET, .handler = h_tasks},
    {.uri = "/hardware/status", .method = HTTP_GET, .handler = h_hardware_status},
    {.uri = "/events", .method = HTTP_GET, .handler = h_events},
    {.uri = "/settings", .method = HTTP_GET, .handler = h_settings},
    {.uri = "/settings/backup", .method = HTTP_GET, .handler = h_settings_backup},
    {.uri = "/settings", .method = HTTP_PUT, .handler = h_settings_put},
    {.uri = "/emotion", .method = HTTP_POST, .handler = h_emotion},
    {.uri = "/look-at", .method = HTTP_POST, .handler = h_look_at},
    {.uri = "/look-at-point", .method = HTTP_POST, .handler = h_look_at_point},
    {.uri = "/face-target", .method = HTTP_POST, .handler = h_face_target},
    {.uri = "/dance", .method = HTTP_POST, .handler = h_dance},
    {.uri = "/motion", .method = HTTP_POST, .handler = h_motion},
    {.uri = "/reset", .method = HTTP_POST, .handler = h_reset},
    {.uri = "/speak", .method = HTTP_POST, .handler = h_speak},
    {.uri = "/listen", .method = HTTP_POST, .handler = h_listen},
    {.uri = "/pair", .method = HTTP_POST, .handler = h_pair},
    {.uri = "/volume", .method = HTTP_POST, .handler = h_volume},
    {.uri = "/mute", .method = HTTP_POST, .handler = h_mute},
    {.uri = "/mood", .method = HTTP_POST, .handler = h_mood},
    {.uri = "/palette", .method = HTTP_POST, .handler = h_palette},
    {.uri = "/behavior", .method = HTTP_POST, .handler = h_behavior},
    {.uri = "/face-geometry", .method = HTTP_POST, .handler = h_face_geometry},
    {.uri = "/crash", .method = HTTP_GET, .handler = h_crash_get},
    {.uri = "/crash/clear", .method = HTTP_POST, .handler = h_crash_clear},
    {.uri = "/sleep", .method = HTTP_POST, .handler = h_sleep},
    {.uri = "/wake", .method = HTTP_POST, .handler = h_wake},
    {.uri = "/toast", .method = HTTP_POST, .handler = h_toast},
    {.uri = "/head/offsets", .method = HTTP_GET, .handler = h_head_offsets_get},
    {.uri = "/head/offsets", .method = HTTP_POST, .handler = h_head_offsets_post},
    {.uri = "/camera/mode", .method = HTTP_POST, .handler = h_camera_mode},
    {.uri = "/camera/capture", .method = HTTP_POST, .handler = h_camera_capture},
    {.uri = "/camera/snapshot", .method = HTTP_GET, .handler = h_camera_snapshot},
    {.uri = "/restart", .method = HTTP_POST, .handler = h_restart},
    {.uri = "/factory-reset", .method = HTTP_POST, .handler = h_factory_reset},
    {.uri = "/firmware/update", .method = HTTP_POST, .handler = h_firmware_update},
    {.uri = "/audio/metrics", .method = HTTP_GET, .handler = h_audio_metrics},
};

esp_err_t app_web_register_uri(const httpd_uri_t *uri)
{
    if (s_server == NULL || uri == NULL) return ESP_ERR_INVALID_STATE;
    return httpd_register_uri_handler(s_server, uri);
}

esp_err_t app_web_init(void)
{
    esp_log_level_set(HTTPD_TXRX_TAG, ESP_LOG_ERROR);

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = CONFIG_APP_WEB_PORT;
    cfg.max_open_sockets = 8;
    cfg.max_uri_handlers = 64;
    cfg.keep_alive_enable = true;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 3;
    cfg.send_wait_timeout = 3;
    cfg.stack_size = 10240;

    httpd_handle_t server = NULL;
    esp_err_t start_err = httpd_start(&server, &cfg);
    if (start_err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP server start failed on port %d: %s",
                 CONFIG_APP_WEB_PORT, esp_err_to_name(start_err));
        return start_err;
    }
    for (size_t i = 0; i < sizeof(s_routes) / sizeof(s_routes[0]); ++i) {
        esp_err_t err = httpd_register_uri_handler(server, &s_routes[i]);
        if (err != ESP_OK) {
            /* Never abort the boot loop on a route-table typo: keep the
             * already-registered routes serving instead of crash-rebooting. */
            ESP_LOGW(TAG, "route %s %s failed: %s",
                     s_routes[i].uri,
                     s_routes[i].method == HTTP_GET ? "GET"
                         : s_routes[i].method == HTTP_PUT ? "PUT" : "POST",
                     esp_err_to_name(err));
        }
    }

    s_server = server;
    s_web_ready = true;
    ESP_LOGI(TAG, "HTTP server on port %d; %u routes; embedded %u bytes",
             CONFIG_APP_WEB_PORT,
             (unsigned)(sizeof(s_routes) / sizeof(s_routes[0])),
             web_asset_index_html_len);
    return ESP_OK;
}
