/*
 * BLE peripheral (NimBLE) implementation.
 * Ported from crates/stackchan-firmware/src/ble/server.rs, using the
 * NimBLE host API (IDF 5.5.4). No Rust — the GATT surface matches the
 * Rust contract so the phone/desktop clients stay zero-change.
 *
 * Services beyond the auto-built GAP:
 *   DIS 0x180A (mfr/model/fw), Battery 0x180F, Stack-chan emotion
 *   8a1c0001, Audio 8a1c0020 (volume+mute), Avatar control 8a1c0030
 *   (emotion/look/reset/speak), View 8a1c0040 (camera_mode/capture),
 *   Provisioning 8a1c0010 (SSID/PSK), BluFi 0xFFFF, Nordic UART
 *   6e400001 (desktop NUS RX/TX).
 *
 * Control writes require an encrypted+authenticated link; unauth
 * writes are rejected. Passkey events latch into the avatar overlay.
 */
#include "app_ble.h"
#include "app_wifi.h"
#include "bsp_sd.h"

#include <string.h>

#include <esp_log.h>
#include <esp_coexist.h>
#include <host/ble_gap.h>
#include <host/ble_gatt.h>
#include <host/ble_hs.h>
#include <host/ble_uuid.h>
#include <host/util/util.h>
#include <os/os.h>
#include <os/os_mbuf.h>
#include <services/gap/ble_svc_gap.h>
#include <services/gatt/ble_svc_gatt.h>
#include <nimble/nimble_port.h>
#include <nimble/nimble_port_freertos.h>
#include "esp_attr.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

#include "app_audio.h"
#include "app_camera.h"
#include "app_core.h"
#include "app_sensors.h"
#include "stackchan_desktop_protocol.h"

static const char *TAG = "app/ble";

/* Advertising interval (ms).  NimBLE defaults a connectable UND adv to
 * 30-60 ms, which under WiFi+BLE coexistence preempts the shared
 * 2.4 GHz radio every few tens of ms and forces WiFi to sleep through
 * AP beacons (AUTH_EXPIRE / reason 2).  500 ms keeps discovery snappy
 * while leaving the WiFi time slice far more room.  A/B knob. */
#define BLE_ADV_ITVL_MS 500

/* ---- UUID bases (128-bit, little-endian byte order) ---- */

#define SC_BLE_UUID128_INIT(name, b15,b14,b13,b12,b11,b10,b9,b8,b7,b6,b5,b4,b3,b2,b1,b0) \
    static const ble_uuid128_t name = {                                        \
        .u = {.type = BLE_UUID_TYPE_128},                                       \
        .value = { b15,b14,b13,b12,b11,b10,b9,b8,b7,b6,b5,b4,b3,b2,b1,b0 },      \
    }

/* 8a1c0001-7b3f-4d52-9c6e-5f5ba1e5cf01 */
SC_BLE_UUID128_INIT(UUID_STACKCHAN, 0x01,0xcf,0xe5,0xa1,0x5b,0x5f,0x6c,0x9e,
                 0x52,0x4d,0x3f,0x7b,0x01,0x00,0x1c,0x8a);
/* 8a1c0010-7b3f-4d52-9c6e-5f5ba1e5cf01 */
SC_BLE_UUID128_INIT(UUID_PROV, 0x01,0xcf,0xe5,0xa1,0x5b,0x5f,0x6c,0x9e,
                0x52,0x4d,0x3f,0x7b,0x10,0x00,0x1c,0x8a);
/* 8a1c0020-... */
SC_BLE_UUID128_INIT(UUID_AUDIO, 0x01,0xcf,0xe5,0xa1,0x5b,0x5f,0x6c,0x9e,
                0x52,0x4d,0x3f,0x7b,0x20,0x00,0x1c,0x8a);
/* 8a1c0030-... */
SC_BLE_UUID128_INIT(UUID_AVATAR, 0x01,0xcf,0xe5,0xa1,0x5b,0x5f,0x6c,0x9e,
                0x52,0x4d,0x3f,0x7b,0x30,0x00,0x1c,0x8a);
/* 8a1c0040-... */
SC_BLE_UUID128_INIT(UUID_VIEW, 0x01,0xcf,0xe5,0xa1,0x5b,0x5f,0x6c,0x9e,
                0x52,0x4d,0x3f,0x7b,0x40,0x00,0x1c,0x8a);
/* 0000ffff-0000-1000-8000-00805f9b34fb (BluFi) */
SC_BLE_UUID128_INIT(UUID_BLUFI, 0xfb,0x9f,0x5b,0x34,0x80,0x00,0x00,0x80,
                0x00,0x10,0x00,0x00,0xff,0xff,0x00,0x00);
/* 6e400001-b5a3-f393-e0a9-e50e24dcca9e (Nordic UART) */
SC_BLE_UUID128_INIT(UUID_NUS, 0x9e,0xca,0xdc,0x24,0x0e,0xe5,0xa9,0xe0,
                0xf3,0x93,0xa3,0xb5,0x01,0x00,0x00,0x6e);

#define MY_UUID16_INIT(name, val) \
    static const ble_uuid16_t name = { .u = {.type = BLE_UUID_TYPE_16}, .value = (val) }

MY_UUID16_INIT(CHR_EMOTION, 0x0002);
MY_UUID16_INIT(CHR_VOLUME, 0x0021);
MY_UUID16_INIT(CHR_MUTE, 0x0022);
MY_UUID16_INIT(CHR_EMOTION_CTRL, 0x0031);
MY_UUID16_INIT(CHR_LOOK, 0x0032);
MY_UUID16_INIT(CHR_RESET, 0x0033);
MY_UUID16_INIT(CHR_SPEAK, 0x0034);
MY_UUID16_INIT(CHR_CAMERA_MODE, 0x0041);
MY_UUID16_INIT(CHR_CAMERA_CAPTURE, 0x0042);
MY_UUID16_INIT(CHR_SSID, 0x0011);
MY_UUID16_INIT(CHR_PSK, 0x0012);
MY_UUID16_INIT(CHR_BLUFI_WRITE, 0xFF01);
MY_UUID16_INIT(CHR_BLUFI_NOTIFY, 0xFF02);
MY_UUID16_INIT(CHR_NUS_RX, 0x0002);
MY_UUID16_INIT(CHR_NUS_TX, 0x0003);
/* Battery service 0x180F (LE, value in host byte order; NimBLE writes
 * the AD-encoded UUID little-endian). Published in the advertising
 * packet so a central (iOS battery widget / desktop) can match the
 * device at scan time — same as the Rust reference. */
MY_UUID16_INIT(BATTERY_SVC, 0x180F);

/* ---- Runtime state ---- */

static volatile bool s_active;
static volatile bool s_authenticated;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static char s_device_name[32] = "Stack-chan";
static uint32_t s_passkey;
/* Desktop inbound subscribers (render / permission / control). The
 * Rust reference uses a pubsub channel with several consumers; C keeps
 * a fixed slot table. */
#define DESKTOP_INBOUND_SUBS 4
static app_ble_desktop_inbound_cb_t s_desktop_cb[DESKTOP_INBOUND_SUBS];
static app_ble_blufi_rx_cb_t s_blufi_cb;
/* Staged provisioning credentials. The PSK is cleared after every commit;
 * the SSID persists in NVS via app_wifi_add_credential. */
static char s_prov_ssid[64];
static char s_prov_psk[128];
/* Captured value handles (from the gatts register callback). */
static uint16_t s_h_emotion, s_h_battery, s_h_volume, s_h_mute;
static uint16_t s_h_cam_mode, s_h_nus_tx, s_h_nus_rx;
static uint16_t s_h_emotion_ctrl, s_h_look, s_h_reset, s_h_speak;
static uint16_t s_h_cam_capture, s_h_ssid, s_h_psk;
static uint16_t s_h_blufi_write, s_h_blufi_notify;
static uint16_t s_h_dis_mfr, s_h_dis_model, s_h_dis_fw;

/* NUS RX reassembly (desktop LineFramer). Both buffers are 72 KiB of
 * internal DRAM if left plain: the 8 KiB framer absorbs a line while it
 * arrives and the 64 KiB pool holds up to 8 complete lines for the
 * desktop control task. Neither is DMA'd and both sit in PSRAM. */
static stackchan_desktop_framer_t s_framer EXT_RAM_BSS_ATTR;
static uint8_t s_line_pool[8][STACKCHAN_DESKTOP_MAX_LINE] EXT_RAM_BSS_ATTR;
static uint8_t *s_line_ptrs[8];
static bool s_framer_ready;
/* Parsed inbound line, reused across frames. The NUS RX callback runs on
 * the NimBLE host task (CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE = 4096);
 * a 9072 B stackchan_desktop_inbound_t local overflows it (SP 0x3c3af520
 * in PSRAM, CorePanic). The only registered callback (desktop_ctrl's
 * inbound_cb) memcpy's to heap synchronously, so a single PSRAM buffer
 * is safe: it is fully consumed before the next line is parsed. */
static stackchan_desktop_inbound_t s_inbound EXT_RAM_BSS_ATTR;

/* Current avatar snapshot values we expose. */
static volatile int s_camera_mode;
static volatile uint8_t s_emotion_byte;

/* ---- Forward decls ---- */
static int gatt_chr_access(uint16_t conn_handle, uint16_t attr_handle,
                           struct ble_gatt_access_ctxt *ctxt, void *arg);
static void gatts_register(struct ble_gatt_register_ctxt *ctxt, void *arg);
static int gap_event(struct ble_gap_event *event, void *arg);
static void restart_advertise(void);

/* ------------------------------------------------------------------ */
/* NUS TX notify helper                                                 */
/* ------------------------------------------------------------------ */

static void nus_notify(const uint8_t *data, uint16_t len)
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE || s_h_nus_tx == 0) return;
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, len);
    if (om == NULL) {
        ESP_LOGE(TAG, "nus notify mbuf alloc failed");
        return;
    }
    int rc = ble_gatts_notify_custom(s_conn_handle, s_h_nus_tx, om);
    if (rc != 0 && rc != BLE_HS_ENOTCONN && rc != BLE_HS_EDONE) {
        ESP_LOGV(TAG, "nus notify failed: %d", rc);
    }
}

/* Commit staged provisioning credentials. Mirrors the Rust
 * commit_provisioning: apply_wifi_credentials persists + signals, and
 * the PSK is scrubbed unconditionally afterwards. */
static void commit_provisioning(void)
{
    if (s_prov_ssid[0] == '\0') {
        ESP_LOGW(TAG, "provisioning: empty ssid; skipping");
        return;
    }
    /* Mirror Rust apply_wifi_credentials: reject below-spec PSKs (8-63
     * ASCII) at the BLE boundary so they never reach the SD card or the
     * wifi task. Empty PSK is allowed for an open AP. */
    size_t psk_len = strlen(s_prov_psk);
    if (psk_len != 0 && psk_len < 8) {
        ESP_LOGW(TAG, "provisioning: psk too short (%u bytes; need 8+)",
                 (unsigned)psk_len);
        return;
    }
    if (app_wifi_add_credential(s_prov_ssid, s_prov_psk)) {
        ESP_LOGI(TAG, "provisioning: committed '%s'", s_prov_ssid);
        app_wifi_reconnect_now();
    } else {
        ESP_LOGE(TAG, "provisioning: commit failed for '%s'", s_prov_ssid);
    }
}

/* ------------------------------------------------------------------ */
/* NUS RX: feed the framer, dispatch complete desktop lines.           */
/* ------------------------------------------------------------------ */

static void nus_on_rx(const uint8_t *data, uint16_t len)
{
    if (!s_framer_ready) {
        stackchan_desktop_framer_init(&s_framer);
        for (size_t i = 0; i < 8; ++i) s_line_ptrs[i] = s_line_pool[i];
        s_framer_ready = true;
    }
    size_t n = stackchan_desktop_framer_push(&s_framer, data, len,
                                              s_line_ptrs, 8,
                                              STACKCHAN_DESKTOP_MAX_LINE);
    for (size_t i = 0; i < n; ++i) {
        int r = stackchan_desktop_parse_inbound(s_line_pool[i],
                                                strlen((char *)s_line_pool[i]),
                                                &s_inbound);
        if (r != STACKCHAN_DESKTOP_OK) {
            ESP_LOGW(TAG, "desktop line parse err: %d", r);
            continue;
        }
        bool handled = false;
        for (int si = 0; si < DESKTOP_INBOUND_SUBS; ++si) {
            if (s_desktop_cb[si] != NULL) {
                s_desktop_cb[si](&s_inbound);
                handled = true;
            }
        }
        if (!handled) {
            ESP_LOGI(TAG, "desktop inbound kind=%d (no handler)",
                     (int)s_inbound.kind);
        }
    }
}

/* ------------------------------------------------------------------ */
/* GATT characteristic access                                          */
/* ------------------------------------------------------------------ */

static bool is_secured(uint16_t conn_handle)
{
    if (conn_handle == BLE_HS_CONN_HANDLE_NONE) return false;
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(conn_handle, &desc) != 0) return false;
    return desc.sec_state.encrypted && desc.sec_state.authenticated;
}

static int gatt_chr_access(uint16_t conn_handle, uint16_t attr_handle,
                           struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)arg;

    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        if (attr_handle == s_h_battery) {
            uint8_t v = (uint8_t)app_sensors_battery_percent();
            if (os_mbuf_append(ctxt->om, &v, 1) != 0) return BLE_ATT_ERR_INSUFFICIENT_RES;
            return 0;
        }
        if (attr_handle == s_h_emotion) {
            uint8_t v = s_emotion_byte;
            if (os_mbuf_append(ctxt->om, &v, 1) != 0) return BLE_ATT_ERR_INSUFFICIENT_RES;
            return 0;
        }
        if (attr_handle == s_h_volume || attr_handle == s_h_mute) {
            uint8_t v = 0;
            if (os_mbuf_append(ctxt->om, &v, 1) != 0) return BLE_ATT_ERR_INSUFFICIENT_RES;
            return 0;
        }
        if (attr_handle == s_h_cam_mode) {
            uint8_t v = (uint8_t)s_camera_mode;
            if (os_mbuf_append(ctxt->om, &v, 1) != 0) return BLE_ATT_ERR_INSUFFICIENT_RES;
            return 0;
        }
        if (attr_handle == s_h_dis_mfr) {
            static const uint8_t mfr[] = "M5Stack";
            if (os_mbuf_append(ctxt->om, mfr, sizeof(mfr) - 1) != 0) return BLE_ATT_ERR_INSUFFICIENT_RES;
            return 0;
        }
        if (attr_handle == s_h_dis_model) {
            static const uint8_t model[] = "Stack-chan CoreS3";
            if (os_mbuf_append(ctxt->om, model, sizeof(model) - 1) != 0) return BLE_ATT_ERR_INSUFFICIENT_RES;
            return 0;
        }
        if (attr_handle == s_h_dis_fw) {
            static const uint8_t fw[] = "1";
            if (os_mbuf_append(ctxt->om, fw, 1) != 0) return BLE_ATT_ERR_INSUFFICIENT_RES;
            return 0;
        }
        if (attr_handle == s_h_ssid || attr_handle == s_h_nus_tx) {
            return 0;
        }
        return BLE_ATT_ERR_ATTR_NOT_FOUND;
    }

    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
        if (len > 247) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        uint8_t data[248];
        os_mbuf_copydata(ctxt->om, 0, len, data);

        /* BluFi writes are not auth-gated at ATT (the ESP provisioning
         * app sends them pre-pairing). Everything else control-related
         * requires an encrypted + authenticated link. */
        bool is_blufi = (attr_handle == s_h_blufi_write);
        if (!is_blufi && !is_secured(conn_handle)) {
            return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
        }

        if (attr_handle == s_h_volume && len == 1) {
            app_core_set_volume((int)data[0]);
            return 0;
        }
        if (attr_handle == s_h_mute && len == 1) {
            app_core_set_muted(data[0] != 0);
            return 0;
        }
        if (attr_handle == s_h_emotion_ctrl && len == 3) {
            /* [emotion: u8, hold_ms: u16 LE] — 13 emotions, 0..12. */
            static const char *const EMOTION_NAMES[13] = {
                "neutral", "happy", "sad", "sleepy", "surprised", "angry",
                "doubt", "boring", "hi", "loved", "curious", "confused",
                "mad",
            };
            uint8_t eb = data[0];
            if (eb < 13) {
                uint16_t hold = (uint16_t)(data[1] | ((uint16_t)data[2] << 8));
                app_core_set_emotion(EMOTION_NAMES[eb], hold);
            }
            return 0;
        }
        if (attr_handle == s_h_look && len == 6) {
            /* [pan: i16 LE centi-deg, tilt: i16 LE centi-deg, hold: u16 LE] */
            int16_t pan = (int16_t)(data[0] | ((uint16_t)data[1] << 8));
            int16_t tilt = (int16_t)(data[2] | ((uint16_t)data[3] << 8));
            uint16_t hold = (uint16_t)(data[4] | ((uint16_t)data[5] << 8));
            if (pan >= -3000 && pan <= 3000 && tilt >= -3000 && tilt <= 3000) {
                app_core_look_at((float)pan / 100.0f, (float)tilt / 100.0f, hold);
            }
            return 0;
        }
        if (attr_handle == s_h_reset && len == 1) {
            app_core_reset();
            return 0;
        }
        if (attr_handle == s_h_speak && len == 2) {
            /* [phrase: u8, locale: u8] — map to the audio phrase table,
             * matching POST /speak and stackchan_net::ble_command::decode_speak.
             * Phrase bytes: 0-5 chirps, 6 greeting, 7 acknowledge_name,
             * 8 battery_low. Locale: 0=en, 2=zh. */
            const char *phrase = NULL;
            switch (data[0]) {
            case 0: phrase = "wake_chirp"; break;
            case 1: phrase = "pickup_chirp"; break;
            case 2: phrase = "startle_chirp"; break;
            case 3: phrase = "low_battery_chirp"; break;
            case 4: phrase = "camera_mode_entered_chirp"; break;
            case 5: phrase = "camera_mode_exited_chirp"; break;
            case 6: phrase = "greeting"; break;
            case 7: phrase = "acknowledge_name"; break;
            case 8: phrase = "battery_low"; break;
            default: return 0; /* unknown phrase byte — ignore, ATT OK */
            }
            const char *locale = (data[1] == 2) ? "zh" : "en";
            app_audio_play_phrase_priority(phrase, locale, APP_AUDIO_PRIORITY_NORMAL);
            return 0;
        }
        if (attr_handle == s_h_cam_mode && len == 1) {
            s_camera_mode = (data[0] != 0);
            app_core_set_camera_mode(s_camera_mode != 0);
            return 0;
        }
        if (attr_handle == s_h_cam_capture && len == 1) {
            app_camera_request_capture();
            return 0;
        }
        if (attr_handle == s_h_nus_rx) {
            nus_on_rx(data, len);
            return 0;
        }
        if (attr_handle == s_h_blufi_write) {
            if (s_blufi_cb != NULL) {
                s_blufi_cb(data, len);
            }
            return 0;
        }
        if (attr_handle == s_h_ssid) {
            if (len > 0 && len < sizeof(s_prov_ssid)) {
                memcpy(s_prov_ssid, data, len);
                s_prov_ssid[len] = '\0';
                ESP_LOGI(TAG, "provisioning: staged ssid '%s'", s_prov_ssid);
            }
            return 0;
        }
        if (attr_handle == s_h_psk) {
            if (len > 0 && len < sizeof(s_prov_psk)) {
                memcpy(s_prov_psk, data, len);
                s_prov_psk[len] = '\0';
                ESP_LOGI(TAG, "provisioning: staged psk (%u bytes)", (unsigned)len);
                commit_provisioning();
            }
            /* Clear the staged PSK unconditionally (no secret retention). */
            s_prov_psk[0] = '\0';
            return 0;
        }
        return BLE_ATT_ERR_ATTR_NOT_FOUND;
    }
    return BLE_ATT_ERR_UNLIKELY;
}

/* ------------------------------------------------------------------ */
/* GAP events                                                        */
/* ------------------------------------------------------------------ */

static void restart_advertise(void)
{
    /* On-air AD contract (byte-for-byte the Rust reference):
     * Flags + Battery 0x180F (16-bit UUID) + CompleteLocalName.
     * Without these a scanning central sees an unnamed, service-less
     * advertiser it cannot identify, so it terminates right after
     * connect with reason 0x13 (BLE_HS_HCI_ERR(0x13) = 531, "Remote
     * User Terminated Connection"). */
    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids16 = &BATTERY_SVC;
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 1;
    fields.name = (const uint8_t *)s_device_name;
    fields.name_len = (uint8_t)strlen(s_device_name);
    fields.name_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) ESP_LOGE(TAG, "adv set fields: %d", rc);

    struct ble_gap_adv_params adv;
    memset(&adv, 0, sizeof(adv));
    adv.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv.disc_mode = BLE_GAP_DISC_MODE_GEN;
    adv.itvl_min = BLE_GAP_ADV_ITVL_MS(BLE_ADV_ITVL_MS);
    adv.itvl_max = BLE_GAP_ADV_ITVL_MS(BLE_ADV_ITVL_MS);
    rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, NULL, BLE_HS_FOREVER,
                           &adv, gap_event, NULL);
    if (rc != 0) ESP_LOGE(TAG, "adv restart: %d", rc);
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            ESP_LOGI(TAG, "connected handle=%d", s_conn_handle);
            stackchan_desktop_framer_reset(&s_framer);
            /* Wi-Fi CONNECTED + BLE CONNECTED uses a 50/50 coex time
             * slice; every connection event that lands in the Wi-Fi
             * slice can preempt it and the STA misses AP beacons
             * (drops with reason 2 / 205).  Fewer, longer events keep
             * the shared-RF churn low.  The NUS desktop protocol is
             * ~1 Hz JSON, so 30-50 ms is plenty and latency=1 halves
             * the per-connection airtime. */
            struct ble_gap_upd_params up;
            memset(&up, 0, sizeof(up));
            up.itvl_min = 24;   /* 30 ms, in 1.25 ms units */
            up.itvl_max = 40;   /* 50 ms, in 1.25 ms units */
            up.latency = 1;
            up.supervision_timeout = 50; /* 500 ms, in 10 ms units */
            up.min_ce_len = 0;
            up.max_ce_len = 0;
            int uprc = ble_gap_update_params(event->connect.conn_handle, &up);
            if (uprc != 0)
                ESP_LOGW(TAG, "conn params update rc=%d", uprc);
        } else {
            ESP_LOGW(TAG, "connect failed: %d", event->connect.status);
            s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "disconnected reason=%d", event->disconnect.reason);
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_authenticated = false;
        restart_advertise();
        break;
    case BLE_GAP_EVENT_CONN_UPDATE:
        /* Which interval/latency the central actually settled on — the
         * test worker's ground truth for the coex airtime budget. */
        if (event->conn_update.status == 0) {
            struct ble_gap_conn_desc cd;
            if (ble_gap_conn_find(event->conn_update.conn_handle, &cd) == 0) {
                ESP_LOGI(TAG, "conn updated: itvl=%d latency=%d",
                         cd.conn_itvl, cd.conn_latency);
            }
        } else {
            ESP_LOGI(TAG, "conn update rejected status=%d",
                     event->conn_update.status);
        }
        break;
    case BLE_GAP_EVENT_ENC_CHANGE:
        s_authenticated = is_secured(event->enc_change.conn_handle);
        ESP_LOGI(TAG, "enc_change status=%d secured=%d",
                 event->enc_change.status, (int)s_authenticated);
        break;
    case BLE_GAP_EVENT_PASSKEY_ACTION:
        if (event->passkey.params.action == BLE_SM_IOACT_DISP) {
            /* The host displays the passkey; we just surface it to the
             * LCD overlay via a synthetic 6-digit value. For a
             * DISP_YES_NO peripheral the code is generated by the
             * stack; we read it back on the next NUMCMP confirm. */
            ESP_LOGI(TAG, "passkey display requested");
        } else if (event->passkey.params.action == BLE_SM_IOACT_NUMCMP) {
            s_passkey = event->passkey.params.numcmp;
            app_ble_set_passkey(s_passkey);
            ESP_LOGI(TAG, "passkey numcmp %06u", (unsigned)s_passkey);
            ble_sm_inject_io(event->passkey.conn_handle, NULL);
        }
        break;
    default:
        break;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* GATT register callback — capture value handles.                     */
/* ------------------------------------------------------------------ */

static bool uuid16_eq(const ble_uuid_t *uuid, uint16_t want)
{
    return uuid->type == BLE_UUID_TYPE_16 &&
           ((const ble_uuid16_t *)uuid)->value == want;
}

static void gatts_register(struct ble_gatt_register_ctxt *ctxt, void *arg)
{
    (void)arg;
    if (ctxt->op != BLE_GATT_REGISTER_OP_CHR) return;
    const struct ble_gatt_chr_def *chr = ctxt->chr.chr_def;
    if (chr == NULL || chr->uuid == NULL) return;
    const ble_uuid_t *u = chr->uuid;

#define CAP(var, want) do { \
        if (uuid16_eq(u, want)) { \
            var = ctxt->chr.val_handle; \
        } \
    } while (0)

    CAP(s_h_emotion, CHR_EMOTION.value);
    CAP(s_h_battery, 0x2A19);
    CAP(s_h_volume, CHR_VOLUME.value);
    CAP(s_h_mute, CHR_MUTE.value);
    CAP(s_h_cam_mode, CHR_CAMERA_MODE.value);
    CAP(s_h_cam_capture, CHR_CAMERA_CAPTURE.value);
    CAP(s_h_emotion_ctrl, CHR_EMOTION_CTRL.value);
    CAP(s_h_look, CHR_LOOK.value);
    CAP(s_h_reset, CHR_RESET.value);
    CAP(s_h_speak, CHR_SPEAK.value);
    CAP(s_h_ssid, CHR_SSID.value);
    CAP(s_h_psk, CHR_PSK.value);
    CAP(s_h_blufi_write, CHR_BLUFI_WRITE.value);
    CAP(s_h_blufi_notify, CHR_BLUFI_NOTIFY.value);
    CAP(s_h_nus_rx, CHR_NUS_RX.value);
    CAP(s_h_nus_tx, CHR_NUS_TX.value);
    CAP(s_h_dis_mfr, 0x2A29);
    CAP(s_h_dis_model, 0x2A24);
    CAP(s_h_dis_fw, 0x2A26);
#undef CAP
}

/* ------------------------------------------------------------------ */
/* Service + characteristic table                                     */
/* ------------------------------------------------------------------ */

static const struct ble_gatt_svc_def gatt_svcs[] = {
    /* DIS 0x180A: manufacturer / model / fw revision. */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0x180A),
        .characteristics = (struct ble_gatt_chr_def[]){
            { .uuid = BLE_UUID16_DECLARE(0x2A29), .access_cb = gatt_chr_access,
              .flags = BLE_GATT_CHR_F_READ },
            { .uuid = BLE_UUID16_DECLARE(0x2A24), .access_cb = gatt_chr_access,
              .flags = BLE_GATT_CHR_F_READ },
            { .uuid = BLE_UUID16_DECLARE(0x2A26), .access_cb = gatt_chr_access,
              .flags = BLE_GATT_CHR_F_READ },
            { 0 },
        },
    },
    /* Battery 0x180F: level 0x2A19 read + notify. */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0x180F),
        .characteristics = (struct ble_gatt_chr_def[]){
            { .uuid = BLE_UUID16_DECLARE(0x2A19), .access_cb = gatt_chr_access,
              .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY },
            { 0 },
        },
    },
    /* Stack-chan emotion: 8a1c0001, char 0x0002 read + notify. */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &UUID_STACKCHAN.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            { .uuid = &CHR_EMOTION.u, .access_cb = gatt_chr_access,
              .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY },
            { 0 },
        },
    },
    /* Audio 8a1c0020: volume + mute, read/write/notify. */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &UUID_AUDIO.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            { .uuid = &CHR_VOLUME.u, .access_cb = gatt_chr_access,
              .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY },
            { .uuid = &CHR_MUTE.u, .access_cb = gatt_chr_access,
              .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY },
            { 0 },
        },
    },
    /* Avatar control 8a1c0030: write-only emotion/look/reset/speak. */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &UUID_AVATAR.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            { .uuid = &CHR_EMOTION_CTRL.u, .access_cb = gatt_chr_access,
              .flags = BLE_GATT_CHR_F_WRITE },
            { .uuid = &CHR_LOOK.u, .access_cb = gatt_chr_access,
              .flags = BLE_GATT_CHR_F_WRITE },
            { .uuid = &CHR_RESET.u, .access_cb = gatt_chr_access,
              .flags = BLE_GATT_CHR_F_WRITE },
            { .uuid = &CHR_SPEAK.u, .access_cb = gatt_chr_access,
              .flags = BLE_GATT_CHR_F_WRITE },
            { 0 },
        },
    },
    /* View 8a1c0040: camera_mode (rw+notify) + camera_capture (w). */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &UUID_VIEW.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            { .uuid = &CHR_CAMERA_MODE.u, .access_cb = gatt_chr_access,
              .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY },
            { .uuid = &CHR_CAMERA_CAPTURE.u, .access_cb = gatt_chr_access,
              .flags = BLE_GATT_CHR_F_WRITE },
            { 0 },
        },
    },
    /* Provisioning 8a1c0010: SSID (rw) + PSK (w). */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &UUID_PROV.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            { .uuid = &CHR_SSID.u, .access_cb = gatt_chr_access,
              .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE },
            { .uuid = &CHR_PSK.u, .access_cb = gatt_chr_access,
              .flags = BLE_GATT_CHR_F_WRITE },
            { 0 },
        },
    },
    /* BluFi 0xFFFF: write 0xFF01 + notify 0xFF02. */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &UUID_BLUFI.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            { .uuid = &CHR_BLUFI_WRITE.u, .access_cb = gatt_chr_access,
              .flags = BLE_GATT_CHR_F_WRITE },
            { .uuid = &CHR_BLUFI_NOTIFY.u, .access_cb = gatt_chr_access,
              .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY },
            { 0 },
        },
    },
    /* Nordic UART 6e400001: RX (w) + TX (notify). */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &UUID_NUS.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            { .uuid = &CHR_NUS_RX.u, .access_cb = gatt_chr_access,
              .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP },
            { .uuid = &CHR_NUS_TX.u, .access_cb = gatt_chr_access,
              .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY },
            { 0 },
        },
    },
    { 0 },
};

/* ------------------------------------------------------------------ */
/* Host init                                                           */
/* ------------------------------------------------------------------ */

/* The GATT services must be queued with ble_gatts_add_svcs() before the
 * host task starts: NimBLE registers the queued service definitions in
 * ble_gatts_start(), which ble_hs_start() runs once during host bring-up
 * (before sync_cb/on_sync fires).  Calling ble_gatts_add_svcs() from
 * on_sync() queues the services after that one-time registration pass, so
 * the ATT database stays empty and centrals (e.g. macOS CoreBluetooth)
 * see "No primary services found".  This mirrors the bleprph pattern
 * (gatt_svr_init() runs before nimble_port_freertos_init()). */
static int ble_register_services(void)
{
    int rc;
    ble_svc_gap_init();
    ble_svc_gatt_init();

    rc = ble_gatts_count_cfg(gatt_svcs);
    if (rc != 0) { ESP_LOGE(TAG, "count_cfg: %d", rc); return rc; }
    rc = ble_gatts_add_svcs(gatt_svcs);
    if (rc != 0) { ESP_LOGE(TAG, "add_svcs: %d", rc); return rc; }
    return 0;
}

static void on_sync(void)
{
    int rc;
    rc = ble_svc_gap_device_name_set(s_device_name);
    if (rc != 0) ESP_LOGE(TAG, "device_name: %d", rc);

    restart_advertise();
    s_active = true;
    ESP_LOGI(TAG, "advertising as '%s'", s_device_name);
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "host reset: %d", reason);
    s_active = false;
}

static void ble_host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void load_device_name(void)
{
    /* Boot replay: restore a desktop-set name from /sd/DEVICE.NAM. */
    char buf[32];
    size_t n = 0;
    if (bsp_sd_read_text("/sd/DEVICE.NAM", buf, sizeof(buf), &n) == ESP_OK &&
        n > 0 && buf[0] != '\0') {
        /* Trim trailing newline. */
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
            buf[--n] = '\0';
        }
        if (n > 0) {
            snprintf(s_device_name, sizeof(s_device_name), "%s", buf);
            ESP_LOGI(TAG, "restored device name '%s'", s_device_name);
        }
    }
}
/* 1 Hz battery level notification on the 0x2A19 characteristic while a
 * central is connected. No-ops when disconnected or unchanged. */
static void battery_notify_task(void *arg)
{
    (void)arg;
    int8_t last = -1;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE || s_h_battery == 0) {
            last = -1;
            continue;
        }
        int pct = app_sensors_battery_percent();
        if (pct < 0) continue;
        if (pct == last) continue; /* only notify on change */
        last = (int8_t)pct;
        uint8_t v = (uint8_t)pct;
        struct os_mbuf *om = ble_hs_mbuf_from_flat(&v, 1);
        if (om == NULL) continue;
        int rc = ble_gatts_notify_custom(s_conn_handle, s_h_battery, om);
        if (rc != 0 && rc != BLE_HS_ENOTCONN && rc != BLE_HS_EDONE) {
            ESP_LOGV(TAG, "battery notify failed: %d", rc);
        }
    }
}

esp_err_t app_ble_init(void)
{
    if (s_active) return ESP_OK;
    load_device_name();
    int rc = nimble_port_init();
    if (rc != 0) { ESP_LOGE(TAG, "nimble_port_init: %d", rc); return ESP_FAIL; }
    /* WiFi+BLE share one 2.4 GHz radio.  The default coexist policy
     * (BALANCE) lets advertising events preempt WiFi so often that the
     * AP drops the station (reason 2/205).  Prefer WiFi so it keeps its
     * beacons; BLE stays discoverable but yields the radio during WiFi
     * time slices.  (docs/en/api-guides/coexist.rst). */
    esp_err_t coex_rc = esp_coex_preference_set(ESP_COEX_PREFER_WIFI);
    if (coex_rc != ESP_OK) {
        ESP_LOGW(TAG, "coex prefer wifi failed: %s", esp_err_to_name(coex_rc));
    }
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.gatts_register_cb = gatts_register;
    /* Queue the static GATT services before the host task starts so
     * NimBLE registers them in ble_gatts_start() during bring-up. */
    rc = ble_register_services();
    if (rc != 0) return ESP_FAIL;

    /* Security: display + numeric-compare passkey, MITM + bonding. */
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_DISP_YES_NO;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    nimble_port_freertos_init(ble_host_task);
    /* Stack to PSRAM (fallback INTERNAL): battery_notify only reads the
     * AXP2101 VBAT ADC via app_sensors (I2C) and notifies over GATT — no
     * SPI-flash write, so no flash-cache-off conflict (docs/MEMORY.md
     * §5.0). The notify chain (ble_gatts_notify_custom → ble_att_tx →
     * ble_l2cap_send → esp_vhci_host_send_packet) needs ~760 B of static
     * frames but >2 KiB at runtime (Xtensa windowed register spills,
     * ESP_LOG, ISR nesting): 2048 B overflowed (CorePanic, SP in PSRAM);
     * 4096 B matches the NimBLE host task's proven depth for the same
     * chain (CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE = 4096) and still
     * frees 4 KiB of internal DRAM for the boot-complete floor. */
    if (xTaskCreatePinnedToCoreWithCaps(battery_notify_task, "ble_battery",
                                        4096, NULL, 3, NULL, tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (xTaskCreatePinnedToCoreWithCaps(battery_notify_task, "ble_battery",
                                            4096, NULL, 3, NULL, tskNO_AFFINITY,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            ESP_LOGW(TAG, "battery_notify task create failed");
        }
    }
    return ESP_OK;
}

bool app_ble_active(void) { return s_active; }
bool app_ble_authenticated(void) { return s_authenticated; }
void app_ble_set_passkey(uint32_t passkey) { s_passkey = passkey; }
uint32_t app_ble_passkey(void) { return s_passkey; }
const char *app_ble_device_name(void) { return s_device_name; }

esp_err_t app_ble_set_device_name(const char *name)
{
    if (name == NULL || name[0] == '\0') return ESP_ERR_INVALID_ARG;
    snprintf(s_device_name, sizeof(s_device_name), "%s", name);
    return ESP_OK;
}

void app_ble_desktop_send(const uint8_t *data, size_t len)
{
    if (data == NULL || len == 0) return;
    nus_notify(data, (uint16_t)len);
}

bool app_ble_desktop_connected(void)
{
    return s_conn_handle != BLE_HS_CONN_HANDLE_NONE;
}

void app_ble_set_desktop_inbound_cb(app_ble_desktop_inbound_cb_t cb)
{
    if (cb == NULL) return;
    for (int i = 0; i < DESKTOP_INBOUND_SUBS; ++i) {
        if (s_desktop_cb[i] == NULL) {
            s_desktop_cb[i] = cb;
            return;
        }
    }
    ESP_LOGW(TAG, "desktop inbound subscribers full; dropped");
}

void app_ble_set_blufi_rx_cb(app_ble_blufi_rx_cb_t cb)
{
    s_blufi_cb = cb;
}

esp_err_t app_ble_clear_bonds(void)
{
    int rc = ble_store_clear();
    return rc == 0 ? ESP_OK : ESP_FAIL;
}

/* BluFi notify: the app_blufi handler builds frames and hands them
 * here for the GATT notify on the BluFi characteristic. */
void app_ble_notify_blufi(const uint8_t *data, size_t len)
{
    if (data == NULL || len == 0) return;
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, len);
    if (om == NULL) return;
    int rc = ble_gatts_notify_custom(s_conn_handle, s_h_blufi_notify, om);
    if (rc != 0 && rc != BLE_HS_ENOTCONN && rc != BLE_HS_EDONE) {
        ESP_LOGV(TAG, "blufi notify failed: %d", rc);
    }
}
