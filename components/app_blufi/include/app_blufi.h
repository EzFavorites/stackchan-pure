#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Port of `crates/stackchan-net/src/blufi.rs` — the Espressif BluFi
 * BLE provisioning wire protocol. Pure C, host-testable (no ESP-IDF).
 *
 * Spec layout (one frame per ATT write):
 *   [type: u8][frame_control: u8][sequence: u8][data_length: u8][data...][crc16 LE?]
 *
 * Frame Control bits (FC_*):
 *   0x01 encrypted, 0x02 checksum present, 0x04 dev->central,
 *   0x08 ack required, 0x10 fragment-follows.
 */

#define BLUFI_SERVICE_UUID 0xFFFF
#define BLUFI_WRITE_CHAR_UUID 0xFF01
#define BLUFI_NOTIFY_CHAR_UUID 0xFF02

#define BLUFI_CRC16_POLY 0x1021
#define BLUFI_CRC16_INIT 0xFFFF

#define BLUFI_FC_ENCRYPTED 0x01
#define BLUFI_FC_CHECKSUM 0x02
#define BLUFI_FC_DIRECTION_DEV_TO_CENTRAL 0x04
#define BLUFI_FC_ACK_REQUIRED 0x08
#define BLUFI_FC_FRAGMENT 0x10

#define BLUFI_PROTOCOL_VERSION_MAJOR 1
#define BLUFI_PROTOCOL_VERSION_MINOR 2

#define BLUFI_WIFI_OP_MODE_STA 0x01

/* STA connection state for ReportWifiStatus (data byte 1). */
typedef enum {
    BLUFI_WIFI_CONN_CONNECTED = 0x00,
    BLUFI_WIFI_CONN_NOT_CONNECTED = 0x01,
} blufi_wifi_conn_state_t;

/* Error-code byte for outbound DataSubtype::Error. */
typedef enum {
    BLUFI_ERROR_DATA_FORMAT = 0x09,
} blufi_error_code_t;

/* Top-level frame type (low 2 bits of the type byte). */
typedef enum {
    BLUFI_TYPE_CONTROL = 0x00,
    BLUFI_TYPE_DATA = 0x01,
} blufi_type_t;

/* Control subtypes (upper 6 bits). */
typedef enum {
    BLUFI_CTRL_ACK = 0x00,
    BLUFI_CTRL_SET_SEC_MODE = 0x01,
    BLUFI_CTRL_SET_WIFI_OP_MODE = 0x02,
    BLUFI_CTRL_CONNECT_TO_AP = 0x03,
    BLUFI_CTRL_DISCONNECT_FROM_AP = 0x04,
    BLUFI_CTRL_GET_WIFI_STATUS = 0x05,
    BLUFI_CTRL_DEAUTH_STA = 0x06,
    BLUFI_CTRL_GET_VERSION = 0x07,
    BLUFI_CTRL_DISCONNECT = 0x08,
    BLUFI_CTRL_GET_WIFI_LIST = 0x09,
} blufi_control_subtype_t;

/* Data subtypes (upper 6 bits). */
typedef enum {
    BLUFI_DATA_NEGOTIATION = 0x00,
    BLUFI_DATA_SEND_STA_BSSID = 0x01,
    BLUFI_DATA_SEND_STA_SSID = 0x02,
    BLUFI_DATA_SEND_STA_PASSWORD = 0x03,
    BLUFI_DATA_SEND_SOFTAP_SSID = 0x04,
    BLUFI_DATA_SEND_SOFTAP_PASSWORD = 0x05,
    BLUFI_DATA_SEND_SOFTAP_MAX_CONN = 0x06,
    BLUFI_DATA_SEND_SOFTAP_AUTH_MODE = 0x07,
    BLUFI_DATA_SEND_SOFTAP_CHANNEL = 0x08,
    BLUFI_DATA_SEND_USERNAME = 0x09,
    BLUFI_DATA_SEND_CA_CERT = 0x0A,
    BLUFI_DATA_SEND_CLIENT_CERT = 0x0B,
    BLUFI_DATA_SEND_SERVER_CERT = 0x0C,
    BLUFI_DATA_SEND_CLIENT_PRIVATE_KEY = 0x0D,
    BLUFI_DATA_SEND_SERVER_PRIVATE_KEY = 0x0E,
    BLUFI_DATA_REPORT_WIFI_STATUS = 0x0F,
    BLUFI_DATA_REPORT_WIFI_LIST = 0x10,
    BLUFI_DATA_ERROR = 0x11,
    BLUFI_DATA_CUSTOM = 0x12,
    BLUFI_DATA_SET_MAX_FRAGMENT = 0x13,
} blufi_data_subtype_t;

/* One decoded BluFi frame. */
typedef struct {
    blufi_type_t frame_type;
    uint8_t subtype;       /* raw upper-6-bit value */
    uint8_t sequence;
    uint8_t frame_control;
    uint8_t data[256];     /* payload (Data Length bytes) */
    uint8_t data_len;
    bool fragmented;
    bool encrypted;
} blufi_frame_t;

/* Parse errors. */
typedef enum {
    BLUFI_PARSE_OK = 0,
    BLUFI_PARSE_TRUNCATED = -1,
    BLUFI_PARSE_BAD_DATA_LENGTH = -2,
    BLUFI_PARSE_BAD_CRC = -3,
    BLUFI_PARSE_UNKNOWN_TYPE = -4,
    BLUFI_PARSE_FRAGMENT_TOO_SHORT = -5,
} blufi_parse_result_t;

/* Build errors. */
typedef enum {
    BLUFI_BUILD_OK = 0,
    BLUFI_BUILD_DATA_TOO_LONG = -1,
    BLUFI_BUILD_SUBTYPE_OUT_OF_RANGE = -2,
} blufi_build_result_t;

/* Parse one BluFi frame from `buf` (exactly one frame per ATT write). */
blufi_parse_result_t blufi_parse_frame(const uint8_t *buf, size_t len,
                                       blufi_frame_t *out);

/* CRC16-CCITT (poly 0x1021, init 0xFFFF). */
uint16_t blufi_crc16_ccitt(const uint8_t *bytes, size_t len);

/* Serialize a frame: dev->central direction bit + trailing CRC16.
 * Returns bytes written (>= 0) or a BLUFI_BUILD_* negative code. */
blufi_build_result_t blufi_build_frame(blufi_type_t type, uint8_t subtype,
                                       uint8_t sequence,
                                       const uint8_t *data, size_t data_len,
                                       uint8_t *out, size_t out_cap,
                                       size_t *out_len);

/* 3-byte ReportWifiStatus payload: [opmode, sta_conn, softap_conn]. */
void blufi_build_report_wifi_status(uint8_t sta_conn_state, uint8_t out[3]);

#ifdef __cplusplus
}
#endif
