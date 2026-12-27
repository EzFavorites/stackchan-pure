#include "app_audio_debug.h"

#include "app_audio.h"
#include "app_settings.h"
#include "app_wifi.h"

#include <esp_log.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/stream_buffer.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <string.h>

/*
 * UDP audio debug tee (mirrors crates/stackchan-firmware/src/audio_debug.rs):
 * each 20 ms mic frame (320 s16 LE samples = 640 bytes) is sent as one raw
 * UDP datagram to behavior.audio_debug_udp_target ("a.b.c.d:port").
 */

static const char *TAG = "app/audio-debug";

#define FRAME_SAMPLES   320u   /* 20 ms @ 16 kHz */
#define DATAGRAM_BYTES  (FRAME_SAMPLES * 2u)
#define STREAM_BYTES    8192u

typedef struct {
    char ip[32];
    uint16_t port;
    struct sockaddr_in dest;
} udp_endpoint_t;

static StreamBufferHandle_t s_stream;
static TaskHandle_t s_task;

/* Mirrors Rust parse_endpoint: IPv4 literal + explicit numeric port. */
static bool parse_endpoint(const char *target, udp_endpoint_t *ep)
{
    if (target == NULL || ep == NULL || target[0] == '\0') return false;
    const char *colon = strrchr(target, ':');
    if (colon == NULL) return false;
    size_t host_len = (size_t)(colon - target);
    if (host_len == 0 || host_len >= sizeof(ep->ip)) return false;
    const char *port_str = colon + 1;
    if (*port_str == '\0') return false;
    long port = 0;
    for (const char *p = port_str; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        port = port * 10 + (*p - '0');
        if (port > 65535) return false;
    }

    uint8_t octets[4];
    int count = 0;
    const char *hp = target;
    const char *end = target + host_len;
    while (1) {
        const char *dot = memchr(hp, '.', (size_t)(end - hp));
        const char *part_end = dot != NULL ? dot : end;
        size_t part_len = (size_t)(part_end - hp);
        if (part_len == 0 || part_len > 3 || count >= 4) return false;
        long v = 0;
        for (size_t i = 0; i < part_len; ++i) {
            if (hp[i] < '0' || hp[i] > '9') return false;
            v = v * 10 + (hp[i] - '0');
        }
        if (v > 255) return false;
        octets[count++] = (uint8_t)v;
        if (dot == NULL) break;
        hp = dot + 1;
    }
    if (count != 4) return false;

    memcpy(ep->ip, target, host_len);
    ep->ip[host_len] = '\0';
    ep->port = (uint16_t)port;
    memset(&ep->dest, 0, sizeof(ep->dest));
    ep->dest.sin_family = AF_INET;
    ep->dest.sin_port = htons(ep->port);
    ep->dest.sin_addr.s_addr =
        htonl(((uint32_t)octets[0] << 24) | ((uint32_t)octets[1] << 16) |
              ((uint32_t)octets[2] << 8) | (uint32_t)octets[3]);
    return true;
}

static void on_mic_frame(const int16_t *samples, size_t count, void *ctx)
{
    (void)ctx;
    if (s_stream == NULL || samples == NULL || count == 0) return;
    xStreamBufferSend(s_stream, samples, count * sizeof(int16_t), 0);
}

/* One long-lived UDP socket. Transient send failures (lwIP drops the
 * datagram under internal-heap pressure, e.g. while the camera DVP task is
 * running) must NOT tear the socket down: close()+socket() re-allocates the
 * lwIP netconn on internal heap every time, and that churn is what starves
 * the DVP controller's internal allocations (dma_desc ring) and produces the
 * "DVP_CAM RX:<frame>-3840" tail-only log. The socket is dropped only after
 * many consecutive failures; a real link outage closes it explicitly. */
#define ADBG_SOCKET_FAIL_LIMIT    256u

static void audio_debug_task(void *arg)
{
    (void)arg;
    udp_endpoint_t ep;
    if (!parse_endpoint((const char *)arg, &ep)) {
        ESP_LOGE(TAG, "invalid target '%s' (expected ipv4:port); idle",
                 arg != NULL ? (const char *)arg : "");
        vTaskDeleteWithCaps(NULL);
        return;
    }
    ESP_LOGI(TAG, "streaming %u-byte UDP datagrams to %s:%u (wait for link)",
             DATAGRAM_BYTES, ep.ip, (unsigned)ep.port);

    int fd = -1;
    int16_t frame[FRAME_SAMPLES];
    size_t filled = 0;
    uint32_t send_fail_streak = 0;
    uint32_t last_err_log = 0;

    while (1) {
        if (!app_wifi_link_ok()) {
            if (fd >= 0) {
                close(fd);
                fd = -1;
                send_fail_streak = 0;
                ESP_LOGI(TAG, "link dropped, closing socket");
            }
            filled = 0;
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (fd < 0) {
            fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
            if (fd < 0) {
                ESP_LOGW(TAG, "socket create failed; backing off");
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
            ESP_LOGI(TAG, "socket ready, streaming");
        }
        size_t want_samples = FRAME_SAMPLES - filled;
        size_t got_bytes = xStreamBufferReceive(
            s_stream, ((uint8_t *)frame) + filled * sizeof(int16_t),
            want_samples * sizeof(int16_t), pdMS_TO_TICKS(100));
        if (got_bytes == 0) continue;
        filled += got_bytes / sizeof(int16_t);
        if (filled < FRAME_SAMPLES) continue;

        ssize_t sent = sendto(fd, frame, DATAGRAM_BYTES, 0,
                              (struct sockaddr *)&ep.dest, sizeof(ep.dest));
        filled = 0;
        if (sent < 0) {
            /* Keep the socket open: drop this frame only. */
            if (++send_fail_streak >= ADBG_SOCKET_FAIL_LIMIT) {
                close(fd);
                fd = -1;
                send_fail_streak = 0;
                uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
                if (last_err_log == 0 || (uint32_t)(now - last_err_log) >= 5000u) {
                    ESP_LOGW(TAG, "sendto failing continuously; reopening socket");
                    last_err_log = now;
                }
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
        } else {
            send_fail_streak = 0;
        }
    }
}
esp_err_t app_audio_debug_init(void)
{
    if (s_task != NULL) return ESP_OK;
    app_settings_t cfg;
    if (app_settings_get(&cfg) != ESP_OK) return ESP_OK;
    if (cfg.audio_debug_udp_target[0] == '\0') {
        ESP_LOGI(TAG, "target empty, idle");
        return ESP_OK;
    }
    udp_endpoint_t check;
    if (!parse_endpoint(cfg.audio_debug_udp_target, &check)) {
        ESP_LOGE(TAG, "invalid target '%s' (expected ipv4:port); idle",
                 cfg.audio_debug_udp_target);
        return ESP_OK;
    }
    /* Keep the 8 KiB stream buffer and this task's 4 KiB stack off the
     * internal heap (BLOCKER A/B: the DVP controller re-allocates its
     * internal DMA buffer on every 2选1 STREAMOFF/ON and lwIP needs
     * headroom; every byte this tee holds internally is a byte the camera
     * path fights for). PSRAM first; internal only as the fallback. */
    s_stream = xStreamBufferCreateWithCaps(STREAM_BYTES, DATAGRAM_BYTES,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_stream == NULL) {
        s_stream = xStreamBufferCreateWithCaps(STREAM_BYTES, DATAGRAM_BYTES,
                                               MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (s_stream == NULL) {
        ESP_LOGW(TAG, "stream buffer alloc failed");
        return ESP_ERR_NO_MEM;
    }
    if (app_audio_add_frame_listener(on_mic_frame, NULL) != ESP_OK) {
        ESP_LOGW(TAG, "frame listener slot exhausted");
        vStreamBufferDeleteWithCaps(s_stream);
        s_stream = NULL;
        return ESP_ERR_NO_MEM;
    }
    static char target_copy[64];
    strlcpy(target_copy, cfg.audio_debug_udp_target, sizeof(target_copy));
    /* WAKE/CAMERA 2选1 (owner): pinned to CPU0. CPU1 runs the wake detector
     * at idle and the camera + dvp_task ~91 % when woken, so unpinned tasks
     * landing there would saturate it. CPU0 has 30 %+ headroom. The TCB
     * stays internal (pvPortMalloc inside); only the stack moves to PSRAM. */
    if (xTaskCreatePinnedToCoreWithCaps(audio_debug_task, "audio_dbg", 4096,
                                        target_copy, 2, &s_task, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (xTaskCreatePinnedToCoreWithCaps(audio_debug_task, "audio_dbg", 4096,
                                            target_copy, 2, &s_task, 0,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            ESP_LOGW(TAG, "task create failed");
            s_task = NULL;
            vStreamBufferDeleteWithCaps(s_stream);
            s_stream = NULL;
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}
