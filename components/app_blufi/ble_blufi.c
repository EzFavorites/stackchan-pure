/*
 * BluFi provisioning frame handler for the BLE peripheral.
 *
 * Receives raw BluFi frames from the GATT write path (via the
 * app_ble_set_blufi_rx_cb callback), parses/dispatches them (protocol
 * in app_blufi.c), stages SSID/PSK with fragment reassembly, and emits
 * outbound reply frames (GetVersion, ReportWifiStatus, Error) through
 * app_ble_notify_blufi.
 *
 * Ported from `crates/stackchan-firmware/src/ble/server.rs`
 * (handle_blufi_frame / handle_blufi_credential / commit path).
 */
#include <string.h>

#include "app_ble.h"
#include "app_blufi.h"
#include "app_blufi_ble.h"
#include "app_wifi.h"
#include "esp_log.h"

static const char *TAG = "ble/blufi";

static uint8_t s_blufi_seq;          /* outbound sequence (wraps at 0xFF) */
static uint8_t s_blufi_reasm_subtype;
static uint8_t s_blufi_reasm[256];
static size_t s_blufi_reasm_len;
static bool s_blufi_reasm_active;
static char s_blufi_ssid[64];
static char s_blufi_psk[128];

static void blufi_notify(blufi_type_t type, uint8_t subtype,
                         const uint8_t *data, size_t data_len)
{
    uint8_t frame[256];
    size_t len = 0;
    if (blufi_build_frame(type, subtype, s_blufi_seq++, data, data_len,
                          frame, sizeof(frame), &len) != BLUFI_BUILD_OK) {
        ESP_LOGW(TAG, "build_frame failed subtype=%02x", subtype);
        return;
    }
    app_ble_notify_blufi(frame, len);
}

static void blufi_stage_ssid(const uint8_t *d, size_t n)
{
    if (n >= sizeof(s_blufi_ssid)) n = sizeof(s_blufi_ssid) - 1;
    memcpy(s_blufi_ssid, d, n);
    s_blufi_ssid[n] = '\0';
    ESP_LOGI(TAG, "staged ssid '%s'", s_blufi_ssid);
}

static void blufi_stage_psk(const uint8_t *d, size_t n)
{
    if (n >= sizeof(s_blufi_psk)) n = sizeof(s_blufi_psk) - 1;
    memcpy(s_blufi_psk, d, n);
    s_blufi_psk[n] = '\0';
    ESP_LOGI(TAG, "staged psk (%u bytes)", (unsigned)n);
}

static void blufi_commit(void)
{
    if (s_blufi_ssid[0] == '\0' || s_blufi_psk[0] == '\0') {
        uint8_t err = BLUFI_ERROR_DATA_FORMAT;
        blufi_notify(BLUFI_TYPE_DATA, BLUFI_DATA_ERROR, &err, 1);
        ESP_LOGW(TAG, "commit with empty ssid/psk; error frame sent");
        return;
    }
    if (app_wifi_add_credential(s_blufi_ssid, s_blufi_psk)) {
        ESP_LOGI(TAG, "committed '%s'", s_blufi_ssid);
        app_wifi_reconnect_now();
    } else {
        uint8_t err = BLUFI_ERROR_DATA_FORMAT;
        blufi_notify(BLUFI_TYPE_DATA, BLUFI_DATA_ERROR, &err, 1);
    }
    uint8_t payload[3];
    blufi_build_report_wifi_status(
        app_wifi_connected() ? BLUFI_WIFI_CONN_CONNECTED
                             : BLUFI_WIFI_CONN_NOT_CONNECTED,
        payload);
    blufi_notify(BLUFI_TYPE_DATA, BLUFI_DATA_REPORT_WIFI_STATUS, payload, 3);
}

static void blufi_reply_version(void)
{
    const uint8_t payload[2] = {BLUFI_PROTOCOL_VERSION_MAJOR,
                                BLUFI_PROTOCOL_VERSION_MINOR};
    blufi_notify(BLUFI_TYPE_CONTROL, BLUFI_CTRL_GET_VERSION, payload, 2);
}

static void blufi_reply_wifi_status(void)
{
    uint8_t payload[3];
    blufi_build_report_wifi_status(
        app_wifi_connected() ? BLUFI_WIFI_CONN_CONNECTED
                             : BLUFI_WIFI_CONN_NOT_CONNECTED,
        payload);
    blufi_notify(BLUFI_TYPE_DATA, BLUFI_DATA_REPORT_WIFI_STATUS, payload, 3);
}

static void blufi_on_rx(const uint8_t *data, size_t len)
{
    blufi_frame_t f;
    if (blufi_parse_frame(data, len, &f) != BLUFI_PARSE_OK) {
        ESP_LOGW(TAG, "parse failed");
        return;
    }
    if (f.frame_type == BLUFI_TYPE_CONTROL) {
        if (f.fragmented) {
            ESP_LOGW(TAG, "fragmented control frame; dropping");
            return;
        }
        switch (f.subtype) {
        case BLUFI_CTRL_CONNECT_TO_AP:
            blufi_commit();
            break;
        case BLUFI_CTRL_GET_VERSION:
            blufi_reply_version();
            break;
        case BLUFI_CTRL_GET_WIFI_STATUS:
            blufi_reply_wifi_status();
            break;
        default:
            break;
        }
        return;
    }
    /* Data frame: stage credentials (with fragment reassembly). */
    if (f.subtype != BLUFI_DATA_SEND_STA_SSID &&
        f.subtype != BLUFI_DATA_SEND_STA_PASSWORD) {
        if (f.fragmented) {
            ESP_LOGW(TAG, "fragmented non-credential data; dropping");
        }
        return;
    }
    if (f.fragmented) {
        if (f.encrypted) {
            ESP_LOGW(TAG, "fragmented+encrypted credential; dropping");
            return;
        }
        if (f.data_len < 2) {
            ESP_LOGW(TAG, "fragment prefix malformed; dropping");
            return;
        }
        uint16_t total = (uint16_t)(f.data[0] | ((uint16_t)f.data[1] << 8));
        size_t content_len = f.data_len - 2;
        if (s_blufi_reasm_active && s_blufi_reasm_subtype != f.subtype) {
            s_blufi_reasm_active = false;
            s_blufi_reasm_len = 0;
        }
        if (s_blufi_reasm_len + content_len > sizeof(s_blufi_reasm) ||
            total > sizeof(s_blufi_reasm)) {
            ESP_LOGW(TAG, "fragment overflow; resetting");
            s_blufi_reasm_active = false;
            s_blufi_reasm_len = 0;
            return;
        }
        memcpy(&s_blufi_reasm[s_blufi_reasm_len], &f.data[2], content_len);
        s_blufi_reasm_len += content_len;
        s_blufi_reasm_subtype = f.subtype;
        s_blufi_reasm_active = true;
        if (s_blufi_reasm_len >= total) {
            if (f.subtype == BLUFI_DATA_SEND_STA_SSID) {
                blufi_stage_ssid(s_blufi_reasm, s_blufi_reasm_len);
            } else {
                blufi_stage_psk(s_blufi_reasm, s_blufi_reasm_len);
            }
            s_blufi_reasm_active = false;
            s_blufi_reasm_len = 0;
        }
        return;
    }
    /* Non-fragmented terminating / standalone. */
    if (s_blufi_reasm_active && s_blufi_reasm_subtype == f.subtype) {
        if (s_blufi_reasm_len + f.data_len > sizeof(s_blufi_reasm)) {
            s_blufi_reasm_active = false;
            s_blufi_reasm_len = 0;
            return;
        }
        memcpy(&s_blufi_reasm[s_blufi_reasm_len], f.data, f.data_len);
        s_blufi_reasm_len += f.data_len;
        if (f.subtype == BLUFI_DATA_SEND_STA_SSID) {
            blufi_stage_ssid(s_blufi_reasm, s_blufi_reasm_len);
        } else {
            blufi_stage_psk(s_blufi_reasm, s_blufi_reasm_len);
        }
        s_blufi_reasm_active = false;
        s_blufi_reasm_len = 0;
        return;
    }
    if (f.subtype == BLUFI_DATA_SEND_STA_SSID) {
        blufi_stage_ssid(f.data, f.data_len);
    } else {
        blufi_stage_psk(f.data, f.data_len);
    }
}

/* Register the RX callback so the GATT write path feeds frames here. */
void app_blufi_init(void)
{
    app_ble_set_blufi_rx_cb(blufi_on_rx);
}
