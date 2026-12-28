#include "app_sidecar.h"

#include "audio_resample.h"

#include "app_audio.h"
#include "app_avatar.h"
#include "app_health.h"
#include "app_settings.h"
#include "app_wifi.h"
#include "bsp_sd.h"

#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Sidecar HTTP agent client (mirrors crates/stackchan-firmware/src/agent_sidecar.rs):
 *   listen trigger -> capture 16 kHz mono s16 PCM via app_audio -> POST raw PCM
 *   to behavior.agent_sidecar_url -> parse {text, emotion, audio_url} ->
 *   toast + last_reply + emotion (+ optional audio fetch/playback).
 */

static const char *TAG = "app/sidecar";

#define CAPTURE_DURATION_CAP_MS 30000u
#define REQUEST_TIMEOUT_MS      15000
#define AUDIO_FETCH_TIMEOUT_MS  30000
#define RESPONSE_MAX_BYTES      2048
#define AUDIO_BODY_MAX_BYTES    (1024 * 1024)
#define SESSION_UUID_PATH       "/sd/SESSION.UUID"

typedef struct {
    char host[64];
    int port;
    char path[160];
    char host_header[72];
    char base[128];
} sidecar_endpoint_t;

typedef enum {
    SIDECAR_OK = 0,
    SIDECAR_ERR_URL,
    SIDECAR_ERR_CONNECT,
    SIDECAR_ERR_WRITE,
    SIDECAR_ERR_READ,
    SIDECAR_ERR_STATUS,
    SIDECAR_ERR_TIMEOUT,
} sidecar_result_t;

static TaskHandle_t s_task;
static volatile uint32_t s_pending_duration_ms;
static app_sidecar_reply_cb_t s_reply_cb;
static char s_session_id[65];

static uint32_t sc_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* Mirrors Rust format_uuid_v4. */
static void format_uuid_v4(char out[37], uint8_t bytes[16])
{
    bytes[6] = (uint8_t)((bytes[6] & 0x0F) | 0x40);
    bytes[8] = (uint8_t)((bytes[8] & 0x3F) | 0x80);
    static const char hex[] = "0123456789abcdef";
    int pos = 0;
    for (int i = 0; i < 16; ++i) {
        out[pos++] = hex[bytes[i] >> 4];
        out[pos++] = hex[bytes[i] & 0x0F];
        if (i == 3 || i == 5 || i == 7 || i == 9) out[pos++] = '-';
    }
    out[pos] = '\0';
}

static void load_or_mint_session_uuid(void)
{
    char buf[80] = {0};
    if (bsp_sd_read_text(SESSION_UUID_PATH, buf, sizeof(buf), NULL) == ESP_OK) {
        /* Trim surrounding whitespace (Rust storage::read_session_uuid). */
        char *p = buf;
        while (*p == ' ' || *p == '\r' || *p == '\n' || *p == '\t') p++;
        size_t len = strlen(p);
        while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\r' ||
                           p[len - 1] == '\n' || p[len - 1] == '\t')) {
            p[--len] = '\0';
        }
        if (len > 0 && len <= 64) {
            strlcpy(s_session_id, p, sizeof(s_session_id));
            ESP_LOGI(TAG, "session: hydrated %s", s_session_id);
            return;
        }
    }
    uint8_t bytes[16];
    for (int i = 0; i < 16; i += 4) {
        uint32_t r = esp_random();
        memcpy(&bytes[i], &r, 4);
    }
    format_uuid_v4(s_session_id, bytes);
    if (bsp_sd_write_text_atomic(SESSION_UUID_PATH, s_session_id) == ESP_OK) {
        ESP_LOGI(TAG, "session: minted + persisted %s", s_session_id);
    } else {
        ESP_LOGW(TAG, "session: persist failed; ephemeral %s", s_session_id);
    }
}

/* Parse "http://ipv4:port[/path]" (mirrors Rust parse_sidecar_url). */
static bool parse_sidecar_url(const char *url, sidecar_endpoint_t *ep)
{
    if (url == NULL || ep == NULL) return false;
    if (strncmp(url, "http://", 7) != 0) return false;
    const char *rest = url + 7;
    const char *slash = strchr(rest, '/');
    size_t host_port_len = slash != NULL ? (size_t)(slash - rest) : strlen(rest);
    if (host_port_len == 0 || host_port_len >= sizeof(ep->host_header)) return false;
    char host_port[72];
    memcpy(host_port, rest, host_port_len);
    host_port[host_port_len] = '\0';

    char *colon = strrchr(host_port, ':');
    if (colon == NULL) return false;
    *colon = '\0';
    const char *port_str = colon + 1;
    if (*port_str == '\0') return false;
    long port = 0;
    for (const char *p = port_str; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        port = port * 10 + (*p - '0');
        if (port > 65535) return false;
    }

    int octets = 0;
    const char *hp = host_port;
    while (1) {
        const char *dot = strchr(hp, '.');
        size_t part_len = dot != NULL ? (size_t)(dot - hp) : strlen(hp);
        if (part_len == 0 || part_len > 3) return false;
        long v = 0;
        for (size_t i = 0; i < part_len; ++i) {
            if (hp[i] < '0' || hp[i] > '9') return false;
            v = v * 10 + (hp[i] - '0');
        }
        if (v > 255) return false;
        octets++;
        if (dot == NULL) break;
        hp = dot + 1;
    }
    if (octets != 4) return false;

    const char *path = slash != NULL ? slash : "/";
    if (strlen(path) >= sizeof(ep->path)) return false;
    strlcpy(ep->host, host_port, sizeof(ep->host));
    ep->port = (int)port;
    strlcpy(ep->host_header, host_port, sizeof(ep->host_header));
    {
        char portbuf[16];
        snprintf(portbuf, sizeof(portbuf), ":%d", (int)port);
        strlcat(ep->host_header, portbuf, sizeof(ep->host_header));
    }
    strlcpy(ep->path, path, sizeof(ep->path));
    snprintf(ep->base, sizeof(ep->base), "http://%s", ep->host_header);
    return true;
}

static void *sidecar_alloc(size_t bytes)
{
    void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) p = heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
    return p;
}

static void sidecar_failure(const char *toast_msg, const char *reason)
{
    ESP_LOGW(TAG, "%s", toast_msg);
    app_health_record(APP_EVENT_WARN, toast_msg);
    app_avatar_push_toast("warn", toast_msg);
    if (s_reply_cb != NULL) s_reply_cb(false, reason);
    app_avatar_exit_thinking();
    app_avatar_set_emotion("sad", 2500);
}

static int16_t *capture_window(uint32_t duration_ms, size_t *out_count)
{
    *out_count = 0;
    uint32_t deadline = sc_now_ms() + duration_ms + 3000u;

    /* A listen is requested right after the wake_chirp (or a camera chirp)
     * starts playing. The TX gate is active for the chirp + TX_GATE_TAIL_MS,
     * so starting the capture immediately would record the chirp's tail in
     * the first ~250 ms of the window. Wait for the gate to clear before
     * opening the capture, bounded by the same poll deadline used below. */
    if (app_audio_tx_gate_active()) {
        ESP_LOGI(TAG, "capture waiting for TX gate to clear (max %ums)",
                 (unsigned)(duration_ms + 3000u));
        while (app_audio_tx_gate_active()) {
            if ((int32_t)(sc_now_ms() - deadline) >= 0) {
                ESP_LOGW(TAG, "capture aborted: TX gate never cleared");
                return NULL;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }

    if (app_audio_capture_start(duration_ms) != ESP_OK) return NULL;
    int16_t *pcm = NULL;
    size_t count = 0;
    while (!app_audio_capture_poll(&pcm, &count)) {
        if ((int32_t)(sc_now_ms() - deadline) >= 0) {
            ESP_LOGW(TAG, "capture timed out after %ums", (unsigned)duration_ms);
            return NULL;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    *out_count = count;
    return pcm;
}

static sidecar_result_t post_pcm(const sidecar_endpoint_t *ep,
                                 const int16_t *pcm, size_t count,
                                 const app_settings_t *cfg,
                                 char *resp, size_t resp_cap)
{
    char url[320];
    snprintf(url, sizeof(url), "%s%s", ep->base, ep->path);
    esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = REQUEST_TIMEOUT_MS,
        .buffer_size = 1024,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) return SIDECAR_ERR_CONNECT;

    esp_http_client_set_header(client, "Content-Type", "audio/L16;rate=16000;channels=1");
    if (cfg->agent_sidecar_token[0] != '\0') {
        char auth[160];
        snprintf(auth, sizeof(auth), "Bearer %s", cfg->agent_sidecar_token);
        esp_http_client_set_header(client, "Authorization", auth);
    }
    if (s_session_id[0] != '\0') {
        esp_http_client_set_header(client, "X-Session-Id", s_session_id);
    }
    if (cfg->persona_name[0] != '\0') {
        esp_http_client_set_header(client, "X-Persona-Name", cfg->persona_name);
    }

    sidecar_result_t result = SIDECAR_ERR_READ;
    int body_len = (int)(count * sizeof(int16_t));

    if (esp_http_client_open(client, body_len) != ESP_OK) {
        result = SIDECAR_ERR_CONNECT;
        goto out;
    }
    /* Total budget for the whole POST (open+write+headers+read); the
     * per-call timeout_ms only bounds a single write/read, so a dribbling
     * peer could otherwise pin the sidecar task. */
    uint32_t post_deadline = sc_now_ms() + REQUEST_TIMEOUT_MS;
    {
        const char *ptr = (const char *)pcm;
        int remaining = body_len;
        while (remaining > 0) {
            if ((int32_t)(sc_now_ms() - post_deadline) >= 0) {
                result = SIDECAR_ERR_TIMEOUT;
                goto out;
            }
            int w = esp_http_client_write(client, ptr, remaining);
            if (w <= 0) {
                result = SIDECAR_ERR_WRITE;
                goto out;
            }
            ptr += w;
            remaining -= w;
        }
    }
    if (esp_http_client_fetch_headers(client) < 0) {
        result = ((int32_t)(sc_now_ms() - post_deadline) >= 0)
                     ? SIDECAR_ERR_TIMEOUT : SIDECAR_ERR_READ;
        goto out;
    }
    {
        int status = esp_http_client_get_status_code(client);
        if (status < 200 || status >= 300) {
            ESP_LOGW(TAG, "sidecar HTTP status %d", status);
            result = SIDECAR_ERR_STATUS;
            goto out;
        }
    }
    {
        int total = 0;
        while (total < (int)resp_cap - 1) {
            if ((int32_t)(sc_now_ms() - post_deadline) >= 0) {
                result = SIDECAR_ERR_TIMEOUT;
                goto out;
            }
            int n = esp_http_client_read(client, resp + total, (int)resp_cap - 1 - total);
            if (n <= 0) break;
            total += n;
        }
        resp[total] = '\0';
        result = SIDECAR_OK;
    }
out:
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return result;
}

static bool parse_reply(const char *body, char *text, size_t text_cap,
                        char *emotion, size_t emotion_cap,
                        char *audio_url, size_t audio_url_cap)
{
    cJSON *root = cJSON_Parse(body);
    if (root == NULL) return false;
    bool ok = false;
    cJSON *jtext = cJSON_GetObjectItemCaseSensitive(root, "text");
    if (cJSON_IsString(jtext) && jtext->valuestring != NULL && jtext->valuestring[0] != '\0') {
        strlcpy(text, jtext->valuestring, text_cap);
        ok = true;
    }
    emotion[0] = '\0';
    audio_url[0] = '\0';
    if (ok) {
        cJSON *jemo = cJSON_GetObjectItemCaseSensitive(root, "emotion");
        if (cJSON_IsString(jemo) && jemo->valuestring != NULL) {
            static const char *const allowed[] = {
                "neutral", "happy", "sleepy", "surprised", "sad", "angry",
            };
            for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); ++i) {
                if (strcmp(jemo->valuestring, allowed[i]) == 0) {
                    strlcpy(emotion, jemo->valuestring, emotion_cap);
                    break;
                }
            }
        }
        cJSON *jaudio = cJSON_GetObjectItemCaseSensitive(root, "audio_url");
        if (cJSON_IsString(jaudio) && jaudio->valuestring != NULL &&
            jaudio->valuestring[0] != '\0' &&
            strlen(jaudio->valuestring) < audio_url_cap) {
            strlcpy(audio_url, jaudio->valuestring, audio_url_cap);
        }
    }
    cJSON_Delete(root);
    return ok;
}

static void dispatch_audio(const sidecar_endpoint_t *ep, const char *audio_url,
                           const char *token)
{
    char url[320];
    if (strncmp(audio_url, "http://", 7) == 0) {
        strlcpy(url, audio_url, sizeof(url));
    } else if (audio_url[0] == '/') {
        snprintf(url, sizeof(url), "%s%s", ep->base, audio_url);
    } else {
        snprintf(url, sizeof(url), "%s/%s", ep->base, audio_url);
    }
    if (strlen(url) >= sizeof(url)) {
        ESP_LOGW(TAG, "audio-url too long; skipping");
        return;
    }
    esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = AUDIO_FETCH_TIMEOUT_MS,
        .buffer_size = 1024,
        .buffer_size_tx = 512,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) return;
    if (token != NULL && token[0] != '\0') {
        char auth[160];
        snprintf(auth, sizeof(auth), "Bearer %s", token);
        esp_http_client_set_header(client, "Authorization", auth);
    }
    esp_http_client_set_header(client, "Accept", "audio/L16;rate=16000;channels=1");

    uint8_t *body = NULL;
    size_t body_len = 0;
    if (esp_http_client_open(client, 0) != ESP_OK) goto out;
    if (esp_http_client_fetch_headers(client) < 0) goto out;
    {
        int status = esp_http_client_get_status_code(client);
        if (status < 200 || status >= 300) {
            ESP_LOGW(TAG, "audio fetch HTTP status %d", status);
            goto out;
        }
    }
    body = (uint8_t *)sidecar_alloc(AUDIO_BODY_MAX_BYTES);
    if (body == NULL) goto out;
    /* Total budget for the whole audio transfer (open+headers+read); the
     * per-call timeout_ms only bounds a single esp_http_client_read, so a
     * dribbling peer could otherwise pin the sidecar task forever. */
    uint32_t fetch_deadline = sc_now_ms() + AUDIO_FETCH_TIMEOUT_MS;
    while (body_len < AUDIO_BODY_MAX_BYTES) {
        if ((int32_t)(sc_now_ms() - fetch_deadline) >= 0) {
            ESP_LOGW(TAG, "audio fetch timed out after %u ms",
                     (unsigned)AUDIO_FETCH_TIMEOUT_MS);
            goto out;
        }
        int n = esp_http_client_read(client, (char *)body + body_len,
                                     (int)(AUDIO_BODY_MAX_BYTES - body_len));
        if (n <= 0) break;
        body_len += (size_t)n;
    }
    if (body_len == 0 || (body_len & 1u) != 0) {
        ESP_LOGW(TAG, "audio fetch malformed (%u bytes)", (unsigned)body_len);
        goto out;
    }
    {
        /* The agent serves 16 kHz s16 PCM (Accept above), but the BSP TX
         * codec runs at 24 kHz. Resample 3:2 before enqueueing playback so
         * TTS replies play at the correct pitch/speed instead of 1.5x fast
         * and a minor third high. */
        int16_t *samples16 = (int16_t *)body;
        size_t sample_count = body_len / 2;
        size_t out_count = audio_resample_16k_to_24k_count(sample_count);
        int16_t *samples24 = (int16_t *)sidecar_alloc(out_count * sizeof(int16_t));
        if (samples24 == NULL) goto out;
        size_t written = audio_resample_16k_to_24k(samples16, sample_count,
                                                   samples24, out_count);
        if (written == 0) {
            heap_caps_free(samples24);
            goto out;
        }
        ESP_LOGI(TAG, "audio fetch %u samples @16k -> %u @24k, enqueue playback",
                 (unsigned)sample_count, (unsigned)written);
        app_audio_play_pcm_owned(samples24, written);
    }
out:
    if (body != NULL) heap_caps_free(body);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
}

static void handle_trigger(uint32_t requested_ms)
{
    app_settings_t cfg;
    if (app_settings_get(&cfg) != ESP_OK) return;
    if (cfg.agent_sidecar_url[0] == '\0') return;

    sidecar_endpoint_t ep;
    if (!parse_sidecar_url(cfg.agent_sidecar_url, &ep)) {
        ESP_LOGE(TAG, "invalid agent_sidecar_url '%s' (expected http://ipv4:port[/path])",
                 cfg.agent_sidecar_url);
        return;
    }

    uint32_t duration_ms = requested_ms;
    if (duration_ms > CAPTURE_DURATION_CAP_MS) {
        ESP_LOGW(TAG, "capture window %ums clamped to %ums",
                 (unsigned)requested_ms, (unsigned)CAPTURE_DURATION_CAP_MS);
        duration_ms = CAPTURE_DURATION_CAP_MS;
    }
    if (duration_ms == 0) duration_ms = 20;

    size_t pcm_count = 0;
    int16_t *pcm = capture_window(duration_ms, &pcm_count);
    if (pcm == NULL || pcm_count == 0) {
        if (pcm != NULL) heap_caps_free(pcm);
        sidecar_failure("sidecar: capture failed", "capture failed");
        return;
    }
    if (!app_wifi_link_ok()) {
        heap_caps_free(pcm);
        sidecar_failure("sidecar: link down", "link down");
        return;
    }

    app_avatar_enter_thinking(REQUEST_TIMEOUT_MS);
    char body[RESPONSE_MAX_BYTES];
    body[0] = '\0';
    sidecar_result_t rc = post_pcm(&ep, pcm, pcm_count, &cfg, body, sizeof(body));
    heap_caps_free(pcm);
    if (rc != SIDECAR_OK) {
        if (rc == SIDECAR_ERR_TIMEOUT) {
            ESP_LOGW(TAG, "POST timed out after %dms", REQUEST_TIMEOUT_MS);
            sidecar_failure("sidecar: timed out", "timed out");
        } else {
            ESP_LOGW(TAG, "POST failed (%d)", (int)rc);
            sidecar_failure("sidecar: post failed", "post failed");
        }
        return;
    }

    char text[256], emotion[16], audio_url[129];
    if (!parse_reply(body, text, sizeof(text), emotion, sizeof(emotion),
                     audio_url, sizeof(audio_url))) {
        ESP_LOGW(TAG, "sidecar reply missing text");
        sidecar_failure("sidecar: post failed", "post failed");
        return;
    }
    ESP_LOGI(TAG, "reply '%s' emotion='%s' audio_url='%s'",
             text, emotion[0] ? emotion : "-", audio_url[0] ? audio_url : "-");
    app_avatar_push_toast("info", text);
    {
        char ev[160];
        snprintf(ev, sizeof(ev), "reply: %.120s", text);
        app_health_record(APP_EVENT_CONTROL, ev);
    }
    if (s_reply_cb != NULL) s_reply_cb(true, text);
    app_avatar_exit_thinking();
    if (emotion[0] != '\0') {
        app_avatar_set_emotion(emotion, 2500);
    }
    if (audio_url[0] != '\0') {
        dispatch_audio(&ep, audio_url, cfg.agent_sidecar_token);
    }
}

static void sidecar_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        uint32_t requested = s_pending_duration_ms;
        handle_trigger(requested);
    }
}

esp_err_t app_sidecar_init(void)
{
    if (s_task != NULL) return ESP_OK;
    load_or_mint_session_uuid();
    /* Stack to PSRAM (fallback INTERNAL) so BLE's 56 KiB boot reserve holds:
     * sidecar only does HTTP (no flash write). */
    if (xTaskCreatePinnedToCoreWithCaps(sidecar_task, "sidecar", 8192, NULL, 3, &s_task,
                                        tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (xTaskCreatePinnedToCoreWithCaps(sidecar_task, "sidecar", 8192, NULL, 3, &s_task,
                                            tskNO_AFFINITY,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            s_task = NULL;
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

void app_sidecar_set_reply_cb(app_sidecar_reply_cb_t cb)
{
    s_reply_cb = cb;
}

void app_sidecar_trigger_listen(uint32_t duration_ms)
{
    if (s_task == NULL) return;
    s_pending_duration_ms = duration_ms;
    xTaskNotifyGive(s_task);
}
