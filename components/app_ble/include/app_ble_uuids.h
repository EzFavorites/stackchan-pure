#pragma once

/*
 * BLE UUID byte sequences, shared by the NimBLE GATT table and the host
 * UUID test (tests/test_ble_uuids.c).
 *
 * Every 128-bit UUID is listed in NimBLE wire order: value[0] is the
 * LAST byte of the textual UUID and value[15] the first.  NimBLE's
 * ble_uuid_to_str() prints value[15] down to value[0], and the ATT
 * encoding of a 128-bit UUID is the same little-endian byte order, so
 * this order is what goes on air and what centrals compare against.
 *
 * Service UUIDs mirror crates/stackchan-firmware/src/ble/server.rs.
 */

/* 8a1c<hi><lo>-7b3f-4d52-9c6e-5f5ba1e5cf01 */
#define SC_BLE_UUID_8A1C_TAIL \
    0xcf, 0xe5, 0xa1, 0x5b, 0x5f, 0x6e, 0x9c, 0x52, 0x4d, 0x3f, 0x7b
#define SC_BLE_UUID_8A1C_BYTES(hi, lo) \
    0x01, SC_BLE_UUID_8A1C_TAIL, lo, hi, 0x1c, 0x8a

/* 6e40<hi><lo>-b5a3-f393-e0a9-e50e24dcca9e (Nordic UART) */
#define SC_BLE_UUID_NUS_TAIL \
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3, 0xb5
#define SC_BLE_UUID_NUS_BYTES(hi, lo) \
    SC_BLE_UUID_NUS_TAIL, lo, hi, 0x40, 0x6e

/* 0000ffff-0000-1000-8000-00805f9b34fb (BluFi) */
#define SC_BLE_UUID_BLUFI_BYTES \
    0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80, \
    0x00, 0x10, 0x00, 0x00, 0xff, 0xff, 0x00, 0x00

/* ---- Services ---- */
#define SC_BLE_SVC_STACKCHAN_BYTES SC_BLE_UUID_8A1C_BYTES(0x00, 0x01)
#define SC_BLE_SVC_PROV_BYTES      SC_BLE_UUID_8A1C_BYTES(0x00, 0x10)
#define SC_BLE_SVC_AUDIO_BYTES     SC_BLE_UUID_8A1C_BYTES(0x00, 0x20)
#define SC_BLE_SVC_AVATAR_BYTES    SC_BLE_UUID_8A1C_BYTES(0x00, 0x30)
#define SC_BLE_SVC_VIEW_BYTES      SC_BLE_UUID_8A1C_BYTES(0x00, 0x40)
#define SC_BLE_SVC_NUS_BYTES       SC_BLE_UUID_NUS_BYTES(0x00, 0x01)
#define SC_BLE_SVC_BLUFI_BYTES     SC_BLE_UUID_BLUFI_BYTES

/* ---- Characteristics ---- */
#define SC_BLE_CHR_EMOTION_BYTES        SC_BLE_UUID_8A1C_BYTES(0x00, 0x02)
#define SC_BLE_CHR_VOLUME_BYTES         SC_BLE_UUID_8A1C_BYTES(0x00, 0x21)
#define SC_BLE_CHR_MUTE_BYTES           SC_BLE_UUID_8A1C_BYTES(0x00, 0x22)
#define SC_BLE_CHR_EMOTION_CTRL_BYTES   SC_BLE_UUID_8A1C_BYTES(0x00, 0x31)
#define SC_BLE_CHR_LOOK_BYTES           SC_BLE_UUID_8A1C_BYTES(0x00, 0x32)
#define SC_BLE_CHR_RESET_BYTES          SC_BLE_UUID_8A1C_BYTES(0x00, 0x33)
#define SC_BLE_CHR_SPEAK_BYTES          SC_BLE_UUID_8A1C_BYTES(0x00, 0x34)
#define SC_BLE_CHR_CAMERA_MODE_BYTES    SC_BLE_UUID_8A1C_BYTES(0x00, 0x41)
#define SC_BLE_CHR_CAMERA_CAPTURE_BYTES SC_BLE_UUID_8A1C_BYTES(0x00, 0x42)
#define SC_BLE_CHR_SSID_BYTES           SC_BLE_UUID_8A1C_BYTES(0x00, 0x11)
#define SC_BLE_CHR_PSK_BYTES            SC_BLE_UUID_8A1C_BYTES(0x00, 0x12)
#define SC_BLE_CHR_NUS_RX_BYTES         SC_BLE_UUID_NUS_BYTES(0x00, 0x02)
#define SC_BLE_CHR_NUS_TX_BYTES         SC_BLE_UUID_NUS_BYTES(0x00, 0x03)
