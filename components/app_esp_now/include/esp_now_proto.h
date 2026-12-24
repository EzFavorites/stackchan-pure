#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Pure-C ESP-NOW wire protocol, ported from
 * `crates/stackchan-net/src/esp_now.rs` (host-testable, no ESP-IDF).
 *
 * Frame layout:
 *   offset  bytes  field
 *   0       4      MAGIC = "STKC"
 *   4       1      VERSION = 1
 *   5       1      kind (0x00..0x06, append-only)
 *   6       N      JSON body (UTF-8) — empty for Heartbeat / Reset
 *
 * The JSON body for each kind is byte-identical to the HTTP API body
 * for the same command; the firmware decodes it with the same parsers.
 */

#define ESP_NOW_PROTO_MAGIC_0 'S'
#define ESP_NOW_PROTO_MAGIC_1 'T'
#define ESP_NOW_PROTO_MAGIC_2 'K'
#define ESP_NOW_PROTO_MAGIC_3 'C'
#define ESP_NOW_PROTO_VERSION 1u
#define ESP_NOW_PROTO_HEADER_LEN 6u
/* Max ESP-NOW peer payload (ESP-IDF ESP_NOW_MAX_DATA_LEN). */
#define ESP_NOW_PROTO_MAX_FRAME 250u
#define ESP_NOW_PROTO_MAX_BODY (ESP_NOW_PROTO_MAX_FRAME - ESP_NOW_PROTO_HEADER_LEN)

typedef enum {
    ESP_NOW_KIND_HEARTBEAT = 0x00,
    ESP_NOW_KIND_SET_EMOTION = 0x01,
    ESP_NOW_KIND_LOOK_AT = 0x02,
    ESP_NOW_KIND_RESET = 0x03,
    ESP_NOW_KIND_SPEAK = 0x04,
    ESP_NOW_KIND_ENTER_PAIRING = 0x05,
    ESP_NOW_KIND_POSE_MIRROR = 0x06,
} esp_now_kind_t;

typedef enum {
    ESP_NOW_DECODE_OK = 0,
    ESP_NOW_DECODE_ERR_TOO_SHORT = -1,
    ESP_NOW_DECODE_ERR_BAD_MAGIC = -2,
    ESP_NOW_DECODE_ERR_VERSION = -3,
    ESP_NOW_DECODE_ERR_UNKNOWN_KIND = -4,
    ESP_NOW_DECODE_ERR_OVERSIZE = -5,
} esp_now_decode_err_t;

typedef struct {
    esp_now_kind_t kind;
    const uint8_t *body;   /* points into the caller's frame (may be NULL) */
    size_t body_len;
} esp_now_frame_t;

/* Validate magic/version/kind and split the body out of a received buffer.
 * Returns ESP_NOW_DECODE_OK (0) or a negative esp_now_decode_err_t. */
int esp_now_proto_decode(const uint8_t *buf, size_t len, esp_now_frame_t *out);

/* Encode the 6-byte header into buf. Returns HEADER_LEN or a negative error. */
int esp_now_proto_encode_header(uint8_t *buf, size_t cap, esp_now_kind_t kind);

/* Encode an empty-body Heartbeat frame. Returns total length or < 0. */
int esp_now_proto_encode_heartbeat(uint8_t *buf, size_t cap);

/* Encode a PoseMirror frame carrying {"pan_deg":F,"tilt_deg":F} (1 decimal).
 * Non-finite inputs render as 0.0. Returns total length or < 0. */
int esp_now_proto_encode_pose_mirror(uint8_t *buf, size_t cap,
                                     float pan_deg, float tilt_deg);

/* True when either axis delta between two poses exceeds epsilon_deg. */
bool esp_now_proto_pose_delta_exceeds(float pan_a, float tilt_a,
                                      float pan_b, float tilt_b,
                                      float epsilon_deg);

/* Parse a MAC in "aabbccddeeff" or "aa:bb:cc:dd:ee:ff" form. */
bool esp_now_proto_parse_mac(const char *s, uint8_t out[6]);

/* Parse a 32-char hex key (16 bytes) into out. */
bool esp_now_proto_parse_hex_key(const char *s, uint8_t out[16]);

#ifdef __cplusplus
}
#endif
