#include "esp_now_proto.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static const uint8_t MAGIC[4] = {
    ESP_NOW_PROTO_MAGIC_0, ESP_NOW_PROTO_MAGIC_1,
    ESP_NOW_PROTO_MAGIC_2, ESP_NOW_PROTO_MAGIC_3,
};

int esp_now_proto_encode_header(uint8_t *buf, size_t cap, esp_now_kind_t kind)
{
    if (buf == NULL || cap < ESP_NOW_PROTO_HEADER_LEN) {
        return ESP_NOW_DECODE_ERR_TOO_SHORT;
    }
    memcpy(buf, MAGIC, 4);
    buf[4] = ESP_NOW_PROTO_VERSION;
    buf[5] = (uint8_t)kind;
    return (int)ESP_NOW_PROTO_HEADER_LEN;
}

int esp_now_proto_encode_heartbeat(uint8_t *buf, size_t cap)
{
    return esp_now_proto_encode_header(buf, cap, ESP_NOW_KIND_HEARTBEAT);
}

int esp_now_proto_encode_pose_mirror(uint8_t *buf, size_t cap,
                                     float pan_deg, float tilt_deg)
{
    if (buf == NULL || cap < ESP_NOW_PROTO_HEADER_LEN) {
        return ESP_NOW_DECODE_ERR_TOO_SHORT;
    }
    int hdr = esp_now_proto_encode_header(buf, cap, ESP_NOW_KIND_POSE_MIRROR);
    if (hdr < 0) return hdr;

    float pan = isfinite(pan_deg) ? pan_deg : 0.0f;
    float tilt = isfinite(tilt_deg) ? tilt_deg : 0.0f;
    size_t body_cap = cap - ESP_NOW_PROTO_HEADER_LEN;
    if (body_cap == 0) return ESP_NOW_DECODE_ERR_TOO_SHORT;
    int n = snprintf((char *)buf + ESP_NOW_PROTO_HEADER_LEN, body_cap,
                     "{\"pan_deg\":%.1f,\"tilt_deg\":%.1f}", (double)pan,
                     (double)tilt);
    if (n < 0) return ESP_NOW_DECODE_ERR_TOO_SHORT;
    if ((size_t)n >= body_cap) return ESP_NOW_DECODE_ERR_TOO_SHORT;
    if ((size_t)n > ESP_NOW_PROTO_MAX_BODY) return ESP_NOW_DECODE_ERR_OVERSIZE;
    return (int)(ESP_NOW_PROTO_HEADER_LEN + (size_t)n);
}

int esp_now_proto_decode(const uint8_t *buf, size_t len, esp_now_frame_t *out)
{
    if (out == NULL) return ESP_NOW_DECODE_ERR_TOO_SHORT;
    if (len > ESP_NOW_PROTO_MAX_FRAME) return ESP_NOW_DECODE_ERR_OVERSIZE;
    if (buf == NULL || len < ESP_NOW_PROTO_HEADER_LEN) {
        return ESP_NOW_DECODE_ERR_TOO_SHORT;
    }
    if (memcmp(buf, MAGIC, 4) != 0) return ESP_NOW_DECODE_ERR_BAD_MAGIC;
    if (buf[4] != ESP_NOW_PROTO_VERSION) return ESP_NOW_DECODE_ERR_VERSION;
    if (buf[5] > (uint8_t)ESP_NOW_KIND_POSE_MIRROR) {
        return ESP_NOW_DECODE_ERR_UNKNOWN_KIND;
    }
    out->kind = (esp_now_kind_t)buf[5];
    out->body = buf + ESP_NOW_PROTO_HEADER_LEN;
    out->body_len = len - ESP_NOW_PROTO_HEADER_LEN;
    return ESP_NOW_DECODE_OK;
}

bool esp_now_proto_pose_delta_exceeds(float pan_a, float tilt_a,
                                      float pan_b, float tilt_b,
                                      float epsilon_deg)
{
    return fabsf(pan_a - pan_b) > epsilon_deg ||
           fabsf(tilt_a - tilt_b) > epsilon_deg;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool esp_now_proto_parse_mac(const char *s, uint8_t out[6])
{
    if (s == NULL || out == NULL) return false;
    size_t len = strlen(s);
    char hex[12];
    if (len == 12) {
        memcpy(hex, s, 12);
    } else if (len == 17) {
        size_t j = 0;
        for (size_t i = 0; i < 17; ++i) {
            if (i == 2 || i == 5 || i == 8 || i == 11 || i == 14) {
                if (s[i] != ':') return false;
                continue;
            }
            hex[j++] = s[i];
        }
    } else {
        return false;
    }
    for (int i = 0; i < 6; ++i) {
        int hi = hex_nibble(hex[i * 2]);
        int lo = hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

bool esp_now_proto_parse_hex_key(const char *s, uint8_t out[16])
{
    if (s == NULL || out == NULL || strlen(s) != 32) return false;
    for (int i = 0; i < 16; ++i) {
        int hi = hex_nibble(s[i * 2]);
        int lo = hex_nibble(s[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}
