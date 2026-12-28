#include "app_wifi.h"
#include "app_boot.h"
#include "bsp_sd.h"

#include <ctype.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "app/wifi-sd";

#define SD_CONFIG_PATH   BSP_SD_CONFIG_PATH
#define SD_CONFIG_MAX    BSP_SD_MAX_CONFIG_BYTES

static bool find_string(const char *text, const char *key, char *out, size_t cap)
{
    if (!text || !key || !out || cap == 0) {
        return false;
    }

    const char *p = strstr(text, key);
    if (!p) {
        return false;
    }
    p += strlen(key);
    while (isspace((unsigned char)*p)) {
        p++;
    }
    if (*p != ':') {
        return false;
    }
    p++;
    while (isspace((unsigned char)*p)) {
        p++;
    }
    if (*p != '"') {
        return false;
    }
    p++;

    size_t n = 0;
    while (*p && n + 1 < cap) {
        if (*p == '"') {
            out[n] = '\0';
            return true;
        }
        if (*p == '\\' && p[1] != '\0') {
            p++;
            switch (*p) {
                case 'n':  out[n++] = '\n'; break;
                case 'r':  out[n++] = '\r'; break;
                case 't':  out[n++] = '\t'; break;
                case '"':  out[n++] = '"';  break;
                case '\\': out[n++] = '\\'; break;
                default:   out[n++] = *p;   break;
            }
            p++;
            continue;
        }
        out[n++] = *p++;
    }
    return false;
}

/* Fallback when the SD config is missing/unreadable: reuse the last
 * credentials mirrored into RTC RAM (Rust boot_state::cached_wifi) so the
 * device stays reachable for recovery. */
static bool use_cached_credential(void)
{
    char ssid[33] = {0};
    char psk[65] = {0};
    if (!app_boot_cached_wifi(ssid, sizeof(ssid), psk, sizeof(psk))) {
        return false;
    }
    bool ok = app_wifi_add_credential(ssid, psk);
    if (ok) {
        ESP_LOGW(TAG, "using RTC-cached WiFi credential ssid='%s' psk_len=%d",
                 ssid, (int)strlen(psk));
    }
    return ok;
}

bool app_wifi_load_sd_credentials(void)
{
    if (bsp_sd_mount() != ESP_OK) {
        ESP_LOGW(TAG, "SD mount failed; trying RTC-cached WiFi credential");
        return use_cached_credential();
    }

    /* 4 KiB on the main task stack would overflow even with an 8 KiB stack
     * once FATFS + esp_wifi frames are accounted for. Keep it on the heap. */
    char *text = calloc(1, SD_CONFIG_MAX);
    if (!text) {
        ESP_LOGW(TAG, "out of memory reading %s", SD_CONFIG_PATH);
        return use_cached_credential();
    }
    size_t len = 0;
    if (bsp_sd_read_text(SD_CONFIG_PATH, text, SD_CONFIG_MAX, &len) != ESP_OK) {
        ESP_LOGW(TAG, "%s not found", SD_CONFIG_PATH);
        free(text);
        return use_cached_credential();
    }

    const char *wifi = strstr(text, "wifi:");
    if (!wifi) {
        ESP_LOGW(TAG, "%s has no wifi block", SD_CONFIG_PATH);
        free(text);
        return use_cached_credential();
    }

    char ssid[33] = {0};
    char psk[65] = {0};
    if (!find_string(wifi, "ssid", ssid, sizeof(ssid)) || ssid[0] == '\0') {
        ESP_LOGW(TAG, "%s has no non-empty wifi.ssid", SD_CONFIG_PATH);
        free(text);
        return use_cached_credential();
    }
    if (!find_string(wifi, "psk", psk, sizeof(psk))) {
        psk[0] = '\0';
    }

    bool ok = app_wifi_add_credential(ssid, psk);
    if (!ok) {
        ESP_LOGW(TAG, "rejected SD credential ssid='%s'", ssid);
    } else {
        ESP_LOGI(TAG, "imported SD credential ssid='%s' psk_len=%d", ssid, (int)strlen(psk));
        /* Mirror into RTC RAM so a later boot with a missing/unreadable
         * SD card can still join Wi-Fi and stay reachable. */
        app_boot_cache_wifi(ssid, psk);
    }
    free(text);
    return ok || use_cached_credential();
}

/* ------------------------------------------------------------------ */
/* Network watchdog: keep the device reachable no matter what          */
/* ------------------------------------------------------------------ */

#define NET_WATCH_PERIOD_MS      2000u
#define NET_FIRST_RETRY_MS       8000u   /* offline this long -> force station restart */
#define NET_RETRY_INTERVAL_MS    10000u  /* spacing between forced restarts */
#define NET_RESTART_AFTER_MS     120000u /* offline this long -> controlled reboot */

static uint32_t net_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

static void net_watch_task(void *arg)
{
    (void)arg;
    bool was_up = false;
    bool ever_up = false;
    uint32_t down_since = 0;
    uint32_t last_try = 0;
    int tries = 0;

    ESP_LOGI(TAG, "net-watch: started (first retry %u ms, every %u ms, reboot after %u s)",
             (unsigned)NET_FIRST_RETRY_MS, (unsigned)NET_RETRY_INTERVAL_MS,
             (unsigned)(NET_RESTART_AFTER_MS / 1000u));

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(NET_WATCH_PERIOD_MS));
        uint32_t now = net_now_ms();
        bool up = app_wifi_link_ok();

        if (up) {
            if (!was_up) {
                ESP_LOGI(TAG, "net-watch: link up%s after %d forced restart(s); IP=%s",
                         ever_up ? " again" : "", tries, app_wifi_ip_string());
            }
            was_up = true;
            ever_up = true;
            down_since = 0;
            tries = 0;
            continue;
        }

        if (was_up) {
            ESP_LOGW(TAG, "net-watch: link lost — watchdog engaged");
            was_up = false;
        }
        if (down_since == 0) {
            down_since = now;
            last_try = now - NET_FIRST_RETRY_MS; /* allow first retry at +8 s */
        }

        uint32_t down_ms = now - down_since;
        if (down_ms >= NET_FIRST_RETRY_MS && (now - last_try) >= NET_RETRY_INTERVAL_MS) {
            tries++;
            last_try = now;
            ESP_LOGW(TAG, "net-watch: offline %u ms — forcing station restart (attempt %d)",
                     (unsigned)down_ms, tries);
            app_wifi_reconnect_now();
            continue;
        }

        if (down_ms >= NET_RESTART_AFTER_MS) {
            /* A WiFi stack that will not recover even after repeated
             * Stop/Start sessions gets a clean reboot. Boot order brings
             * WiFi up again early; this is not counted as a crash fault. */
            ESP_LOGE(TAG, "net-watch: offline for %u s — controlled restart to reset WiFi stack",
                     (unsigned)(down_ms / 1000u));
            vTaskDelay(pdMS_TO_TICKS(50));
            esp_restart();
        }
    }
}

void app_net_watch_start(void)
{
    static bool s_started;
    if (s_started) return;
    /* Stack to PSRAM (fallback INTERNAL) so BLE's 56 KiB boot reserve holds:
     * net_watch only watches WiFi events; no flash write. */
    if (xTaskCreatePinnedToCoreWithCaps(net_watch_task, "net_watch", 4096, NULL, 4, NULL,
                                        tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (xTaskCreatePinnedToCoreWithCaps(net_watch_task, "net_watch", 4096, NULL, 4, NULL,
                                            tskNO_AFFINITY,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            ESP_LOGE(TAG, "net-watch: task create failed — WiFi outages will not be healed");
            return;
        }
    }
    s_started = true;
}
