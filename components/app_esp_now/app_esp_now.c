/*
 * ESP-NOW task — RX (drives app_core commands from inbound STKC frames)
 * plus TX (broadcasts pose-mirror + heartbeat frames so other Stack-chan
 * units can choreograph against this device).
 *
 * Port of crates/stackchan-firmware/src/net/esp_now.rs. Wire format lives
 * in esp_now_proto.{c,h} (host-testable); the JSON bodies are identical to
 * the HTTP API and parsed with the same app_web parsers.
 *
 * Pairing: a sender that is not the configured static peer is accepted
 * only while the avatar pairing window is open (`app_avatar_pairing_active`,
 * armed by POST /pair, the MCP enter_pairing tool, or an inbound
 * EnterPairing frame). Outside the window such frames are dropped silently.
 */

#include "app_esp_now.h"

#include <cJSON.h>
#include <esp_log.h>
#include <esp_now.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <math.h>
#include <string.h>

#include "app_audio.h"
#include "app_avatar.h"
#include "app_core.h"
#include "app_head.h"
#include "app_settings.h"
#include "app_web_http.h"
#include "esp_now_proto.h"

#define TAG "app/esp_now"

/* TX cadence: 200 ms (5 Hz) mirrors Rust TX_TICK_MS. */
#define TX_TICK_MS 200u
/* Pose change threshold for emitting a PoseMirror (Rust POSE_TX_EPSILON_DEG). */
#define POSE_TX_EPSILON_DEG 0.5f
/* Heartbeat cadence (Rust HEARTBEAT_INTERVAL_MS). */
#define HEARTBEAT_INTERVAL_MS 1000u

#define RX_QUEUE_DEPTH 4

static const uint8_t BROADCAST_MAC[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

typedef struct {
    uint8_t src[6];
    uint16_t len;
    uint8_t data[ESP_NOW_PROTO_MAX_FRAME];
} rx_frame_t;

static QueueHandle_t s_rx_queue;
static TaskHandle_t s_task;
static volatile bool s_active;
static bool s_has_peer;
static uint8_t s_peer_mac[6];

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* --- inbound JSON command dispatch (same schemas as HTTP) ----------- */
static void handle_body(esp_now_kind_t kind, const char *body, size_t len)
{
    switch (kind) {
    case ESP_NOW_KIND_HEARTBEAT:
    case ESP_NOW_KIND_POSE_MIRROR:
        /* Liveness / advisory pose: no command action. */
        return;
    case ESP_NOW_KIND_RESET:
        app_core_reset();
        return;
    default:
        break;
    }
    if (len == 0 || len > ESP_NOW_PROTO_MAX_BODY) {
        ESP_LOGW(TAG, "drop kind=%u: empty/oversize body (%u)", (unsigned)kind,
                 (unsigned)len);
        return;
    }
    char buf[ESP_NOW_PROTO_MAX_BODY + 1];
    memcpy(buf, body, len);
    buf[len] = '\0';
    cJSON *root = cJSON_Parse(buf);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        ESP_LOGW(TAG, "drop kind=%u: invalid JSON body", (unsigned)kind);
        return;
    }
    perr_t e = {0};
    switch (kind) {
    case ESP_NOW_KIND_SET_EMOTION: {
        char emotion[24];
        uint32_t hold_ms = APP_EMOTION_HOLD_DEFAULT_MS;
        if (web_parse_emotion_obj(root, emotion, sizeof(emotion), &hold_ms, &e)) {
            app_core_set_emotion(emotion, hold_ms);
        } else {
            ESP_LOGW(TAG, "drop SetEmotion: %s", e.detail ? e.detail : "bad body");
        }
        break;
    }
    case ESP_NOW_KIND_LOOK_AT: {
        float pan = 0.0f, tilt = 0.0f;
        uint32_t hold_ms = APP_EMOTION_HOLD_DEFAULT_MS;
        if (web_parse_look_at_obj(root, &pan, &tilt, &hold_ms, &e)) {
            app_core_look_at(pan, tilt, hold_ms);
        } else {
            ESP_LOGW(TAG, "drop LookAt: %s", e.detail ? e.detail : "bad body");
        }
        break;
    }
    case ESP_NOW_KIND_SPEAK: {
        char phrase[32], locale[16];
        if (web_parse_speak_obj(root, phrase, sizeof(phrase), locale, sizeof(locale), &e)) {
            if (app_audio_play_phrase(phrase, locale) != ESP_OK) {
                ESP_LOGW(TAG, "drop Speak: unknown phrase/locale '%s/%s'", phrase, locale);
            }
        } else {
            ESP_LOGW(TAG, "drop Speak: %s", e.detail ? e.detail : "bad body");
        }
        break;
    }
    case ESP_NOW_KIND_ENTER_PAIRING: {
        uint32_t duration = APP_PAIR_DEFAULT_MS;
        if (web_parse_single_u32_obj(root, "duration_ms", APP_PAIR_DEFAULT_MS,
                                     &duration, &e)) {
            app_core_pair(duration);
        } else {
            ESP_LOGW(TAG, "drop EnterPairing: %s", e.detail ? e.detail : "bad body");
        }
        break;
    }
    default:
        break;
    }
    cJSON_Delete(root);
}

static bool is_allowlisted(const uint8_t src[6])
{
    if (s_has_peer && memcmp(s_peer_mac, src, 6) == 0) {
        return true;
    }
    return app_avatar_pairing_active();
}

static void handle_rx(const rx_frame_t *f)
{
    if (!is_allowlisted(f->src)) {
        return; /* drop silently: noisy 2.4 GHz band */
    }
    esp_now_frame_t fr;
    int err = esp_now_proto_decode(f->data, f->len, &fr);
    if (err != ESP_NOW_DECODE_OK) {
        ESP_LOGW(TAG, "drop frame (%u bytes): decode err %d", (unsigned)f->len, err);
        return;
    }
    handle_body(fr.kind, (const char *)fr.body, fr.body_len);
}

/* --- TX: pose mirror + heartbeat ------------------------------------ */
static void tx_tick(bool *has_last, float *last_pan, float *last_tilt,
                    uint32_t *next_hb_ms, uint32_t now)
{
    float pan = 0.0f, tilt = 0.0f;
    app_head_get_target(&pan, &tilt);
    if (!isfinite(pan)) pan = 0.0f;
    if (!isfinite(tilt)) tilt = 0.0f;

    bool pose_changed = !*has_last ||
        esp_now_proto_pose_delta_exceeds(*last_pan, *last_tilt, pan, tilt,
                                         POSE_TX_EPSILON_DEG);
    bool sent_anything = false;
    if (pose_changed) {
        uint8_t buf[ESP_NOW_PROTO_MAX_FRAME];
        int n = esp_now_proto_encode_pose_mirror(buf, sizeof(buf), pan, tilt);
        if (n > 0 && esp_now_send(BROADCAST_MAC, buf, (size_t)n) == ESP_OK) {
            *last_pan = pan;
            *last_tilt = tilt;
            *has_last = true;
            sent_anything = true;
        } else if (n > 0) {
            ESP_LOGW(TAG, "tx pose-mirror send failed");
        }
    }

    bool hb_sent = false;
    if (!sent_anything && (int32_t)(now - *next_hb_ms) >= 0) {
        uint8_t buf[ESP_NOW_PROTO_HEADER_LEN];
        int n = esp_now_proto_encode_heartbeat(buf, sizeof(buf));
        if (n > 0 && esp_now_send(BROADCAST_MAC, buf, (size_t)n) == ESP_OK) {
            hb_sent = true;
        }
    }
    if (sent_anything || hb_sent) {
        *next_hb_ms = now + HEARTBEAT_INTERVAL_MS;
    }
}

/* --- RX callback (Wi-Fi task context: copy + enqueue only) ---------- */
static void on_recv(const esp_now_recv_info_t *info, const uint8_t *data, int len)
{
    if (s_rx_queue == NULL || info == NULL || data == NULL || len <= 0 ||
        len > (int)ESP_NOW_PROTO_MAX_FRAME) {
        return;
    }
    rx_frame_t f;
    memset(&f, 0, sizeof(f));
    memcpy(f.src, info->src_addr, 6);
    f.len = (uint16_t)len;
    memcpy(f.data, data, (size_t)len);
    (void)xQueueSend(s_rx_queue, &f, 0);
}

static void esp_now_task(void *arg)
{
    (void)arg;
    uint32_t next_tx_ms = now_ms() + TX_TICK_MS;
    uint32_t next_hb_ms = now_ms() + HEARTBEAT_INTERVAL_MS;
    bool has_last = false;
    float last_pan = 0.0f, last_tilt = 0.0f;

    for (;;) {
        uint32_t now = now_ms();
        int32_t wait_ms = (int32_t)(next_tx_ms - now);
        if (wait_ms < 0) wait_ms = 0;
        rx_frame_t frame;
        if (xQueueReceive(s_rx_queue, &frame, pdMS_TO_TICKS((uint32_t)wait_ms)) == pdPASS) {
            handle_rx(&frame);
        }
        now = now_ms();
        if ((int32_t)(now - next_tx_ms) >= 0) {
            tx_tick(&has_last, &last_pan, &last_tilt, &next_hb_ms, now);
            next_tx_ms = now + TX_TICK_MS;
        }
    }
}

/* --- init ------------------------------------------------------------ */
static uint8_t channel_byte(int cfg_channel)
{
    return cfg_channel >= 0 ? (uint8_t)cfg_channel : 0u;
}

esp_err_t app_esp_now_init(void)
{
    if (s_task != NULL) {
        return ESP_OK;
    }
    app_settings_t cfg;
    if (app_settings_get(&cfg) != ESP_OK) {
        return ESP_OK;
    }
    if (!cfg.esp_now_enabled) {
        ESP_LOGI(TAG, "disabled in config (esp_now.enabled=false); idle");
        return ESP_OK;
    }

    if (cfg.esp_now_channel >= 0) {
        esp_err_t werr = esp_wifi_set_channel((uint8_t)cfg.esp_now_channel,
                                              WIFI_SECOND_CHAN_NONE);
        if (werr != ESP_OK) {
            ESP_LOGW(TAG, "set_channel(%d) failed: %s", cfg.esp_now_channel,
                     esp_err_to_name(werr));
        }
    }

    esp_err_t err = esp_now_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_now_init failed: %s", esp_err_to_name(err));
        return ESP_OK;
    }

    /* Install PMK if configured (empty = no encryption, dev mode). */
    bool have_pmk = false;
    if (cfg.pmk_hex[0] != '\0') {
        uint8_t pmk[16];
        if (esp_now_proto_parse_hex_key(cfg.pmk_hex, pmk)) {
            esp_err_t perr = esp_now_set_pmk(pmk);
            if (perr != ESP_OK) {
                ESP_LOGW(TAG, "set_pmk failed: %s", esp_err_to_name(perr));
            } else {
                have_pmk = true;
            }
        } else {
            ESP_LOGW(TAG, "pmk_hex did not parse — skipping");
        }
    }

    /* Static peer (RX allowlist + encrypted unicast). */
    s_has_peer = false;
    if (cfg.peer_mac[0] != '\0') {
        uint8_t mac[6];
        if (esp_now_proto_parse_mac(cfg.peer_mac, mac)) {
            uint8_t lmk[16];
            bool have_lmk = false;
            if (cfg.lmk_hex[0] != '\0') {
                have_lmk = esp_now_proto_parse_hex_key(cfg.lmk_hex, lmk);
            }
            esp_now_peer_info_t peer;
            memset(&peer, 0, sizeof(peer));
            memcpy(peer.peer_addr, mac, 6);
            if (have_lmk) memcpy(peer.lmk, lmk, 16);
            peer.channel = channel_byte(cfg.esp_now_channel);
            peer.ifidx = WIFI_IF_STA;
            peer.encrypt = have_pmk && have_lmk;
            err = esp_now_add_peer(&peer);
            if (err == ESP_OK) {
                memcpy(s_peer_mac, mac, 6);
                s_has_peer = true;
                ESP_LOGI(TAG, "static peer registered (%02x:%02x:%02x:%02x:%02x:%02x) encrypt=%d",
                         mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                         (int)peer.encrypt);
            } else {
                ESP_LOGW(TAG, "add_peer failed: %s", esp_err_to_name(err));
            }
        } else {
            ESP_LOGW(TAG, "peer_mac did not parse — skipping");
        }
    }

    /* Broadcast peer for TX (ESP-NOW broadcast is unencrypted by spec). */
    esp_now_peer_info_t bcast;
    memset(&bcast, 0, sizeof(bcast));
    memcpy(bcast.peer_addr, BROADCAST_MAC, 6);
    bcast.channel = channel_byte(cfg.esp_now_channel);
    bcast.ifidx = WIFI_IF_STA;
    bcast.encrypt = false;
    err = esp_now_add_peer(&bcast);
    if (err != ESP_OK && err != ESP_ERR_ESPNOW_EXIST) {
        ESP_LOGW(TAG, "broadcast peer add failed: %s", esp_err_to_name(err));
    }

    s_rx_queue = xQueueCreate(RX_QUEUE_DEPTH, sizeof(rx_frame_t));
    if (s_rx_queue == NULL) {
        ESP_LOGW(TAG, "rx queue alloc failed");
        esp_now_deinit();
        return ESP_ERR_NO_MEM;
    }
    if (esp_now_register_recv_cb(on_recv) != ESP_OK) {
        ESP_LOGW(TAG, "register_recv_cb failed");
        vQueueDelete(s_rx_queue);
        s_rx_queue = NULL;
        esp_now_deinit();
        return ESP_FAIL;
    }
    /* Stack to PSRAM (fallback INTERNAL) so BLE's 56 KiB boot reserve holds:
     * esp-now only sends/receives over WiFi; no flash write. */
    if (xTaskCreatePinnedToCoreWithCaps(esp_now_task, "esp_now", 4096, NULL, 4, &s_task,
                                        tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (xTaskCreatePinnedToCoreWithCaps(esp_now_task, "esp_now", 4096, NULL, 4, &s_task,
                                            tskNO_AFFINITY,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            ESP_LOGW(TAG, "task create failed");
            vQueueDelete(s_rx_queue);
            s_rx_queue = NULL;
            esp_now_deinit();
            return ESP_FAIL;
        }
    }
    s_active = true;
    ESP_LOGI(TAG, "task ready (peer=%s, tx tick %u ms, heartbeat %u ms)",
             cfg.peer_mac[0] ? cfg.peer_mac : "none",
             (unsigned)TX_TICK_MS, (unsigned)HEARTBEAT_INTERVAL_MS);
    return ESP_OK;
}

bool app_esp_now_active(void)
{
    return s_active;
}
