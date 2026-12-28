#include "app_web_internal.h"
#include <esp_heap_caps.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>

/* Read-only state surface: health/state/sensors/tasks/events, SSE/WS streams,
 * boot mode query, head offsets query and audio metrics. */

/* --- GET health / state / sensors / tasks / events ------------------ */
esp_err_t h_health(httpd_req_t *req)
{
    return web_send_json_owned(req, "200 OK", app_core_health_json());
}

esp_err_t h_state(httpd_req_t *req)
{
    return web_send_json_owned(req, "200 OK", app_core_state_json());
}

esp_err_t h_sensors(httpd_req_t *req)
{
    return web_send_json_owned(req, "200 OK", app_core_sensors_json());
}

esp_err_t h_sensor_history(httpd_req_t *req)
{
    return web_send_json_owned(req, "200 OK", app_core_sensor_history_json());
}

esp_err_t h_tasks(httpd_req_t *req)
{
    return web_send_json_owned(req, "200 OK", app_core_tasks_json());
}

esp_err_t h_events(httpd_req_t *req)
{
    return web_send_json_owned(req, "200 OK", app_core_events_json());
}

esp_err_t h_hardware_status(httpd_req_t *req)
{
    return web_send_json_owned(req, "200 OK", app_core_hardware_status_json());
}

esp_err_t h_boot_mode(httpd_req_t *req)
{
    return web_send_json_owned(req, "200 OK", app_core_boot_mode_json());
}

esp_err_t h_head_offsets_get(httpd_req_t *req)
{
    return web_send_json_owned(req, "200 OK", app_core_head_offsets_json());
}

/* --- GET /state/stream : SSE ----------------------------------------- */
esp_err_t h_state_stream(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/event-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "Connection", "keep-alive");

    char retry[32];
    snprintf(retry, sizeof(retry), "retry: %d\n\n", SSE_RETRY_MS);
    httpd_resp_send_chunk(req, retry, strlen(retry));

    /* One snapshot per request: returning promptly keeps httpd_thread free
     * for control routes even while the dashboard is open. */
    char *json = app_core_state_json();
    if (json != NULL) {
        size_t len = strlen(json) + 16;
        char *frame = malloc(len);
        if (frame != NULL) {
            int n = snprintf(frame, len, "data: %s\n\n", json);
            if (n > 0) httpd_resp_send_chunk(req, frame, (size_t)n);
            free(frame);
        }
        free(json);
    }
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

/* --- GET /state/ws : websocket snapshot stream ----------------------- */
typedef struct {
    httpd_handle_t handle;
    int fd;
} ws_conn_t;

static void ws_state_task(void *arg)
{
    ws_conn_t *c = (ws_conn_t *)arg;
    while (1) {
        char *json = app_core_state_json();
        if (json == NULL) break;
        httpd_ws_frame_t frame = {0};
        frame.type = HTTPD_WS_TYPE_TEXT;
        frame.payload = (uint8_t *)json;
        frame.len = strlen(json);
        frame.final = true;
        esp_err_t err = httpd_ws_send_frame_async(c->handle, c->fd, &frame);
        free(json);
        if (err != ESP_OK) break;
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    httpd_sess_trigger_close(c->handle, c->fd);
    __atomic_sub_fetch(&s_ws_tasks, 1, __ATOMIC_RELAXED);
    free(c);
    vTaskDelete(NULL);
}

esp_err_t h_state_ws(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        if (__atomic_load_n(&s_ws_tasks, __ATOMIC_RELAXED) >= WS_MAX_TASKS) {
            return web_send_text_status(req, "503 Service Unavailable",
                                    "too many websocket streams\n");
        }
        ws_conn_t *c = calloc(1, sizeof(*c));
        if (c == NULL) return ESP_FAIL;
        c->handle = req->handle;
        c->fd = httpd_req_to_sockfd(req);
        __atomic_add_fetch(&s_ws_tasks, 1, __ATOMIC_RELAXED);
        /* Stack to PSRAM (fallback INTERNAL) so BLE's 56 KiB boot reserve
         * holds; ws_state only pumps websocket frames, no flash write. */
        if (xTaskCreatePinnedToCoreWithCaps(ws_state_task, "ws_state", 4096, c, 5, NULL,
                                            tskNO_AFFINITY,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            if (xTaskCreatePinnedToCoreWithCaps(ws_state_task, "ws_state", 4096, c, 5, NULL,
                                                tskNO_AFFINITY,
                                                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
                __atomic_sub_fetch(&s_ws_tasks, 1, __ATOMIC_RELAXED);
                free(c);
                return ESP_FAIL;
            }
        }
        return ESP_OK;
    }
    /* Drain any client frame so the session stays healthy (close frames
     * are handled by the server since handle_ws_control_frames is off). */
    httpd_ws_frame_t pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.type = HTTPD_WS_TYPE_TEXT;
    if (httpd_ws_recv_frame(req, &pkt, 0) == ESP_OK && pkt.len > 0 && pkt.len < 512) {
        uint8_t buf[512];
        pkt.payload = buf;
        (void)httpd_ws_recv_frame(req, &pkt, sizeof(buf));
    }
    return ESP_OK;
}

/* --- diagnostic audio metrics --------------------------------------- */
esp_err_t h_audio_metrics(httpd_req_t *req)
{
    app_audio_metrics_t m;
    if (app_audio_get_metrics(&m) != ESP_OK) {
        return web_send_text_status(req, "500 Internal Server Error", "metrics unavailable\n");
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "samples_written", m.samples_written);
    cJSON_AddNumberToObject(root, "codec_write_failures", m.codec_write_failures);
    cJSON_AddNumberToObject(root, "cancel_count", m.cancel_count);
    cJSON_AddNumberToObject(root, "queue_depth_peak", m.queue_depth_peak);
    cJSON_AddNumberToObject(root, "last_play_ms", m.last_play_ms);
    cJSON_AddNumberToObject(root, "probe_tone_plays", m.probe_tone_plays);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return web_send_json_owned(req, "200 OK", json);
}

