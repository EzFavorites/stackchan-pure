/*
 * BluFi BLE provisioning wire protocol (pure C port of
 * `crates/stackchan-net/src/blufi.rs`).
 *
 * One frame per ATT write: [type][frame_control][sequence][data_len]
 * [data...][crc16 LE if FC_CHECKSUM]. The CRC is over the cleartext
 * `sequence + data_len + data`; encrypted frames skip verification
 * (the consumer re-checks after decrypt). Host-testable.
 */
#include "app_blufi.h"

#include <string.h>

uint16_t blufi_crc16_ccitt(const uint8_t *bytes, size_t len)
{
    uint16_t crc = BLUFI_CRC16_INIT;
    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint16_t)bytes[i] << 8;
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ BLUFI_CRC16_POLY)
                                  : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

blufi_parse_result_t blufi_parse_frame(const uint8_t *buf, size_t len,
                                       blufi_frame_t *out)
{
    if (buf == NULL || out == NULL || len < 4) {
        return BLUFI_PARSE_TRUNCATED;
    }
    uint8_t type_byte = buf[0];
    uint8_t frame_control = buf[1];
    uint8_t sequence = buf[2];
    size_t data_length = buf[3];

    bool has_crc = (frame_control & BLUFI_FC_CHECKSUM) != 0;
    bool encrypted = (frame_control & BLUFI_FC_ENCRYPTED) != 0;
    size_t body_len = data_length + (has_crc ? 2 : 0);
    if (4 + body_len > len) {
        return BLUFI_PARSE_BAD_DATA_LENGTH;
    }

    size_t data_end = 4 + data_length;
    memcpy(out->data, &buf[4], data_length);
    out->data_len = (uint8_t)data_length;

    if (has_crc && !encrypted) {
        uint16_t expected = (uint16_t)(buf[data_end] | ((uint16_t)buf[data_end + 1] << 8));
        uint16_t computed = blufi_crc16_ccitt(&buf[2], data_end - 2);
        if (computed != expected) {
            return BLUFI_PARSE_BAD_CRC;
        }
    }

    switch (type_byte & 0b11u) {
    case 0b00:
        out->frame_type = BLUFI_TYPE_CONTROL;
        break;
    case 0b01:
        out->frame_type = BLUFI_TYPE_DATA;
        break;
    default:
        return BLUFI_PARSE_UNKNOWN_TYPE;
    }
    out->subtype = (uint8_t)(type_byte >> 2);
    out->sequence = sequence;
    out->frame_control = frame_control;
    out->fragmented = (frame_control & BLUFI_FC_FRAGMENT) != 0;
    out->encrypted = encrypted;
    return BLUFI_PARSE_OK;
}

blufi_build_result_t blufi_build_frame(blufi_type_t type, uint8_t subtype,
                                       uint8_t sequence,
                                       const uint8_t *data, size_t data_len,
                                       uint8_t *out, size_t out_cap,
                                       size_t *out_len)
{
    if (data_len > 255) return BLUFI_BUILD_DATA_TOO_LONG;
    if (subtype > 0x3F) return BLUFI_BUILD_SUBTYPE_OUT_OF_RANGE;

    uint8_t type_byte = (uint8_t)((subtype << 2) |
                                  (type == BLUFI_TYPE_DATA ? 0x01u : 0x00u));
    uint8_t frame_control = BLUFI_FC_DIRECTION_DEV_TO_CENTRAL | BLUFI_FC_CHECKSUM;

    size_t total = 4 + data_len + 2;
    if (out_cap < total) return BLUFI_BUILD_DATA_TOO_LONG;

    out[0] = type_byte;
    out[1] = frame_control;
    out[2] = sequence;
    out[3] = (uint8_t)data_len;
    if (data_len > 0 && data != NULL) {
        memcpy(&out[4], data, data_len);
    }
    uint16_t crc = blufi_crc16_ccitt(&out[2], 2 + data_len);
    out[4 + data_len] = (uint8_t)(crc & 0xFF);
    out[4 + data_len + 1] = (uint8_t)(crc >> 8);
    if (out_len != NULL) *out_len = total;
    return BLUFI_BUILD_OK;
}

void blufi_build_report_wifi_status(uint8_t sta_conn_state, uint8_t out[3])
{
    out[0] = BLUFI_WIFI_OP_MODE_STA;
    out[1] = sta_conn_state;
    out[2] = 0x00; /* softap always 0 in STA-only flow */
}
