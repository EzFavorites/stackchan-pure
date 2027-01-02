/*
 * BLE GATT UUID wire-order test.
 *
 * app_ble_uuids.h holds the 128-bit UUIDs in NimBLE wire order
 * (value[0] = last textual byte; ATT / AD encoding = little-endian).
 * A central prints the UUID by reversing the bytes, so the on-air
 * identity of each service/characteristic is value[15]..value[0].
 * This test pins every one against the textual UUIDs of the Rust
 * reference (crates/stackchan-firmware/src/ble/server.rs), which is what
 * the phone/desktop clients match on.
 */
#include "app_ble_uuids.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            failures++;                                                      \
        }                                                                    \
    } while (0)

static void format_uuid128(const uint8_t value[16], char out[37])
{
    /* Textual order is value[15] down to value[0]; dashes 8-4-4-4-12. */
    char hex[33];
    for (int i = 0; i < 16; ++i) {
        snprintf(&hex[i * 2], 3, "%02x", value[15 - i]);
    }
    int p = 0;
    for (int i = 0; i < 32; ++i) {
        if (i == 8 || i == 12 || i == 16 || i == 20) out[p++] = '-';
        out[p++] = hex[i];
    }
    out[p] = '\0';
}

static void expect(const char *name, const uint8_t value[16], const char *want)
{
    char got[37];
    format_uuid128(value, got);
    if (strcmp(got, want) != 0) {
        printf("FAIL %s: got %s want %s\n", name, got, want);
        failures++;
    }
}

#define UUID_ARRAY(prefix) { prefix }

static const uint8_t SVC_STACKCHAN[16] = UUID_ARRAY(SC_BLE_SVC_STACKCHAN_BYTES);
static const uint8_t SVC_PROV[16]      = UUID_ARRAY(SC_BLE_SVC_PROV_BYTES);
static const uint8_t SVC_AUDIO[16]     = UUID_ARRAY(SC_BLE_SVC_AUDIO_BYTES);
static const uint8_t SVC_AVATAR[16]    = UUID_ARRAY(SC_BLE_SVC_AVATAR_BYTES);
static const uint8_t SVC_VIEW[16]      = UUID_ARRAY(SC_BLE_SVC_VIEW_BYTES);
static const uint8_t SVC_BLUFI[16]     = UUID_ARRAY(SC_BLE_SVC_BLUFI_BYTES);
static const uint8_t SVC_NUS[16]       = UUID_ARRAY(SC_BLE_SVC_NUS_BYTES);

static const uint8_t CHR_EMOTION[16]        = UUID_ARRAY(SC_BLE_CHR_EMOTION_BYTES);
static const uint8_t CHR_VOLUME[16]         = UUID_ARRAY(SC_BLE_CHR_VOLUME_BYTES);
static const uint8_t CHR_MUTE[16]           = UUID_ARRAY(SC_BLE_CHR_MUTE_BYTES);
static const uint8_t CHR_EMOTION_CTRL[16]   = UUID_ARRAY(SC_BLE_CHR_EMOTION_CTRL_BYTES);
static const uint8_t CHR_LOOK[16]           = UUID_ARRAY(SC_BLE_CHR_LOOK_BYTES);
static const uint8_t CHR_RESET[16]          = UUID_ARRAY(SC_BLE_CHR_RESET_BYTES);
static const uint8_t CHR_SPEAK[16]          = UUID_ARRAY(SC_BLE_CHR_SPEAK_BYTES);
static const uint8_t CHR_CAMERA_MODE[16]    = UUID_ARRAY(SC_BLE_CHR_CAMERA_MODE_BYTES);
static const uint8_t CHR_CAMERA_CAPTURE[16] = UUID_ARRAY(SC_BLE_CHR_CAMERA_CAPTURE_BYTES);
static const uint8_t CHR_SSID[16]           = UUID_ARRAY(SC_BLE_CHR_SSID_BYTES);
static const uint8_t CHR_PSK[16]            = UUID_ARRAY(SC_BLE_CHR_PSK_BYTES);
static const uint8_t CHR_NUS_RX[16]         = UUID_ARRAY(SC_BLE_CHR_NUS_RX_BYTES);
static const uint8_t CHR_NUS_TX[16]         = UUID_ARRAY(SC_BLE_CHR_NUS_TX_BYTES);

int main(void)
{
    /* Services */
    expect("svc stackchan", SVC_STACKCHAN, "8a1c0001-7b3f-4d52-9c6e-5f5ba1e5cf01");
    expect("svc prov",      SVC_PROV,      "8a1c0010-7b3f-4d52-9c6e-5f5ba1e5cf01");
    expect("svc audio",     SVC_AUDIO,     "8a1c0020-7b3f-4d52-9c6e-5f5ba1e5cf01");
    expect("svc avatar",    SVC_AVATAR,    "8a1c0030-7b3f-4d52-9c6e-5f5ba1e5cf01");
    expect("svc view",      SVC_VIEW,      "8a1c0040-7b3f-4d52-9c6e-5f5ba1e5cf01");
    expect("svc blufi",     SVC_BLUFI,     "0000ffff-0000-1000-8000-00805f9b34fb");
    expect("svc nus",       SVC_NUS,       "6e400001-b5a3-f393-e0a9-e50e24dcca9e");

    /* Characteristics */
    expect("chr emotion",        CHR_EMOTION,        "8a1c0002-7b3f-4d52-9c6e-5f5ba1e5cf01");
    expect("chr volume",         CHR_VOLUME,         "8a1c0021-7b3f-4d52-9c6e-5f5ba1e5cf01");
    expect("chr mute",           CHR_MUTE,           "8a1c0022-7b3f-4d52-9c6e-5f5ba1e5cf01");
    expect("chr emotion ctrl",   CHR_EMOTION_CTRL,   "8a1c0031-7b3f-4d52-9c6e-5f5ba1e5cf01");
    expect("chr look",           CHR_LOOK,           "8a1c0032-7b3f-4d52-9c6e-5f5ba1e5cf01");
    expect("chr reset",          CHR_RESET,          "8a1c0033-7b3f-4d52-9c6e-5f5ba1e5cf01");
    expect("chr speak",          CHR_SPEAK,          "8a1c0034-7b3f-4d52-9c6e-5f5ba1e5cf01");
    expect("chr camera mode",    CHR_CAMERA_MODE,    "8a1c0041-7b3f-4d52-9c6e-5f5ba1e5cf01");
    expect("chr camera capture", CHR_CAMERA_CAPTURE, "8a1c0042-7b3f-4d52-9c6e-5f5ba1e5cf01");
    expect("chr ssid",           CHR_SSID,           "8a1c0011-7b3f-4d52-9c6e-5f5ba1e5cf01");
    expect("chr psk",            CHR_PSK,            "8a1c0012-7b3f-4d52-9c6e-5f5ba1e5cf01");
    expect("chr nus rx",         CHR_NUS_RX,         "6e400002-b5a3-f393-e0a9-e50e24dcca9e");
    expect("chr nus tx",         CHR_NUS_TX,         "6e400003-b5a3-f393-e0a9-e50e24dcca9e");

    /* Characteristic UUIDs must be 128-bit on air (not 16-bit 0x0002
     * etc., which collided emotion with NUS RX and did not match the
     * Rust GATT table). None may equal another, and none may fall into
     * the Bluetooth SIG 16-bit base UUID 0000xxxx-0000-1000-8000-00805f9b34fb. */
    static const char *const SIG_BASE_SUFFIX = "-0000-1000-8000-00805f9b34fb";
    const uint8_t *const all_chrs[] = {
        CHR_EMOTION, CHR_VOLUME, CHR_MUTE, CHR_EMOTION_CTRL, CHR_LOOK, CHR_RESET,
        CHR_SPEAK, CHR_CAMERA_MODE, CHR_CAMERA_CAPTURE, CHR_SSID, CHR_PSK,
        CHR_NUS_RX, CHR_NUS_TX,
    };
    const size_t n = sizeof(all_chrs) / sizeof(all_chrs[0]);
    for (size_t i = 0; i < n; ++i) {
        char s[37];
        format_uuid128(all_chrs[i], s);
        CHECK(strcmp(s + 8, SIG_BASE_SUFFIX) != 0);
        for (size_t j = i + 1; j < n; ++j) {
            CHECK(memcmp(all_chrs[i], all_chrs[j], 16) != 0);
        }
    }

    if (failures) {
        printf("ble_uuids: %d FAILURES\n", failures);
        return 1;
    }
    printf("ble_uuids: all assertions passed\n");
    return 0;
}
