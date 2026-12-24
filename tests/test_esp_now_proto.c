#include "esp_now_proto.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures = 0;

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

static void test_header_round_trip(void)
{
    uint8_t buf[ESP_NOW_PROTO_HEADER_LEN];
    int n = esp_now_proto_encode_header(buf, sizeof(buf), ESP_NOW_KIND_SET_EMOTION);
    check(n == (int)ESP_NOW_PROTO_HEADER_LEN, "header length");
    check(memcmp(buf, "STKC", 4) == 0, "magic STKC");
    check(buf[4] == ESP_NOW_PROTO_VERSION, "version 1");
    check(buf[5] == 0x01, "kind byte 0x01");

    uint8_t tiny[3];
    check(esp_now_proto_encode_header(tiny, sizeof(tiny), ESP_NOW_KIND_HEARTBEAT) < 0,
          "encode_header rejects short buffer");
}

static void test_decode_heartbeat_and_reset(void)
{
    uint8_t hb[ESP_NOW_PROTO_HEADER_LEN] = {'S', 'T', 'K', 'C', 1, 0x00};
    esp_now_frame_t f;
    check(esp_now_proto_decode(hb, sizeof(hb), &f) == ESP_NOW_DECODE_OK,
          "heartbeat decodes");
    check(f.kind == ESP_NOW_KIND_HEARTBEAT, "kind heartbeat");
    check(f.body_len == 0, "heartbeat empty body");

    uint8_t rst[ESP_NOW_PROTO_HEADER_LEN] = {'S', 'T', 'K', 'C', 1, 0x03};
    check(esp_now_proto_decode(rst, sizeof(rst), &f) == ESP_NOW_DECODE_OK,
          "reset decodes");
    check(f.kind == ESP_NOW_KIND_RESET, "kind reset");
    check(f.body_len == 0, "reset empty body");
}

static void test_decode_commands_body(void)
{
    uint8_t frame[ESP_NOW_PROTO_HEADER_LEN + 32];
    memcpy(frame, "STKC", 4);
    frame[4] = 1;
    frame[5] = ESP_NOW_KIND_SET_EMOTION;
    const char *body = "{\"emotion\":\"happy\"}";
    memcpy(frame + ESP_NOW_PROTO_HEADER_LEN, body, strlen(body));
    size_t total = ESP_NOW_PROTO_HEADER_LEN + strlen(body);
    esp_now_frame_t f;
    check(esp_now_proto_decode(frame, total, &f) == ESP_NOW_DECODE_OK,
          "SetEmotion frame decodes");
    check(f.kind == ESP_NOW_KIND_SET_EMOTION, "SetEmotion kind");
    check(f.body_len == strlen(body), "SetEmotion body length");
    check(memcmp(f.body, body, strlen(body)) == 0, "SetEmotion body slice");

    frame[5] = ESP_NOW_KIND_LOOK_AT;
    check(esp_now_proto_decode(frame, total, &f) == ESP_NOW_DECODE_OK &&
              f.kind == ESP_NOW_KIND_LOOK_AT, "LookAt kind");
    frame[5] = ESP_NOW_KIND_SPEAK;
    check(esp_now_proto_decode(frame, total, &f) == ESP_NOW_DECODE_OK &&
              f.kind == ESP_NOW_KIND_SPEAK, "Speak kind");
    frame[5] = ESP_NOW_KIND_ENTER_PAIRING;
    check(esp_now_proto_decode(frame, total, &f) == ESP_NOW_DECODE_OK &&
              f.kind == ESP_NOW_KIND_ENTER_PAIRING, "EnterPairing kind");
}

static void test_decode_errors(void)
{
    esp_now_frame_t f;
    uint8_t bad_magic[6] = {0, 0, 0, 0, 1, 0};
    check(esp_now_proto_decode(bad_magic, sizeof(bad_magic), &f) ==
              ESP_NOW_DECODE_ERR_BAD_MAGIC, "reject bad magic");

    uint8_t bad_ver[6] = {'S', 'T', 'K', 'C', 99, 0};
    check(esp_now_proto_decode(bad_ver, sizeof(bad_ver), &f) ==
              ESP_NOW_DECODE_ERR_VERSION, "reject version mismatch");

    uint8_t bad_kind[6] = {'S', 'T', 'K', 'C', 1, 0xFF};
    check(esp_now_proto_decode(bad_kind, sizeof(bad_kind), &f) ==
              ESP_NOW_DECODE_ERR_UNKNOWN_KIND, "reject unknown kind");

    check(esp_now_proto_decode((const uint8_t *)"STK", 3, &f) ==
              ESP_NOW_DECODE_ERR_TOO_SHORT, "reject too short");

    uint8_t over[ESP_NOW_PROTO_MAX_FRAME + 1];
    memset(over, 0, sizeof(over));
    check(esp_now_proto_decode(over, sizeof(over), &f) ==
              ESP_NOW_DECODE_ERR_OVERSIZE, "reject oversize");
}

static void test_encode_heartbeat_round_trip(void)
{
    uint8_t buf[ESP_NOW_PROTO_HEADER_LEN];
    int n = esp_now_proto_encode_heartbeat(buf, sizeof(buf));
    check(n == (int)ESP_NOW_PROTO_HEADER_LEN, "heartbeat encode len");
    esp_now_frame_t f;
    check(esp_now_proto_decode(buf, (size_t)n, &f) == ESP_NOW_DECODE_OK &&
              f.kind == ESP_NOW_KIND_HEARTBEAT, "heartbeat round-trips");
}

static void test_encode_pose_mirror(void)
{
    uint8_t buf[ESP_NOW_PROTO_MAX_FRAME];
    int n = esp_now_proto_encode_pose_mirror(buf, sizeof(buf), 12.5f, -3.4f);
    check(n > (int)ESP_NOW_PROTO_HEADER_LEN, "pose-mirror encodes");
    check(buf[5] == 0x06, "PoseMirror kind byte is 0x06");
    char body[64];
    size_t bl = (size_t)n - ESP_NOW_PROTO_HEADER_LEN;
    memcpy(body, buf + ESP_NOW_PROTO_HEADER_LEN, bl);
    body[bl] = '\0';
    check(strcmp(body, "{\"pan_deg\":12.5,\"tilt_deg\":-3.4}") == 0,
          "pose-mirror JSON body (1 decimal)");

    esp_now_frame_t f;
    check(esp_now_proto_decode(buf, (size_t)n, &f) == ESP_NOW_DECODE_OK &&
              f.kind == ESP_NOW_KIND_POSE_MIRROR, "pose-mirror decodes");

    n = esp_now_proto_encode_pose_mirror(buf, sizeof(buf), (float)NAN,
                                         (float)INFINITY);
    check(n > 0, "pose-mirror handles non-finite");
    bl = (size_t)n - ESP_NOW_PROTO_HEADER_LEN;
    memcpy(body, buf + ESP_NOW_PROTO_HEADER_LEN, bl);
    body[bl] = '\0';
    check(strcmp(body, "{\"pan_deg\":0.0,\"tilt_deg\":0.0}") == 0,
          "non-finite axes collapse to 0.0");

    uint8_t tiny[3];
    check(esp_now_proto_encode_pose_mirror(tiny, sizeof(tiny), 0.0f, 0.0f) < 0,
          "pose-mirror rejects short buffer");
    uint8_t tight[ESP_NOW_PROTO_HEADER_LEN + 4];
    check(esp_now_proto_encode_pose_mirror(tight, sizeof(tight), 12.5f, -7.25f) < 0,
          "pose-mirror rejects buffer too small for body");
}

static void test_pose_delta(void)
{
    check(esp_now_proto_pose_delta_exceeds(0.0f, 0.0f, 0.6f, 0.0f, 0.5f),
          "pan delta > epsilon");
    check(!esp_now_proto_pose_delta_exceeds(0.0f, 0.0f, 0.5f, 0.0f, 0.5f),
          "pan delta == epsilon does not exceed");
    check(esp_now_proto_pose_delta_exceeds(0.0f, 0.0f, 0.0f, -0.51f, 0.5f),
          "tilt delta > epsilon");
    check(!esp_now_proto_pose_delta_exceeds(10.0f, -5.0f, 10.2f, -5.2f, 0.5f),
          "small delta both axes does not exceed");
}

static void test_parse_mac(void)
{
    uint8_t mac[6];
    check(esp_now_proto_parse_mac("aabbccddeeff", mac) && mac[0] == 0xAA &&
              mac[5] == 0xFF, "parse bare MAC");
    check(esp_now_proto_parse_mac("aa:bb:cc:dd:ee:ff", mac) && mac[0] == 0xAA &&
              mac[3] == 0xDD, "parse colon MAC");
    check(esp_now_proto_parse_mac("AA:BB:CC:DD:EE:FF", mac) && mac[1] == 0xBB,
          "parse uppercase MAC");
    check(!esp_now_proto_parse_mac("", mac), "reject empty MAC");
    check(!esp_now_proto_parse_mac("not-a-mac", mac), "reject garbage MAC");
    check(!esp_now_proto_parse_mac("aa:bb:cc:dd:ee", mac), "reject short MAC");
    check(!esp_now_proto_parse_mac("aa:bb:cc:dd:ee:ff:gg", mac), "reject long MAC");
    check(!esp_now_proto_parse_mac("zz:bb:cc:dd:ee:ff", mac), "reject bad hex MAC");
    check(!esp_now_proto_parse_mac("aabbccddeefz", mac), "reject bad hex bare MAC");
}

static void test_parse_hex_key(void)
{
    uint8_t key[16];
    check(esp_now_proto_parse_hex_key("0123456789abcdef0123456789abcdef", key) &&
              key[0] == 0x01 && key[15] == 0xEF, "parse 32-char hex key");
    check(!esp_now_proto_parse_hex_key("tooshort", key), "reject short key");
    check(!esp_now_proto_parse_hex_key("zzz3456789abcdef0123456789abcdef", key),
          "reject non-hex key");
}

int main(void)
{
    printf("esp_now_proto host tests\n");
    test_header_round_trip();
    test_decode_heartbeat_and_reset();
    test_decode_commands_body();
    test_decode_errors();
    test_encode_heartbeat_round_trip();
    test_encode_pose_mirror();
    test_pose_delta();
    test_parse_mac();
    test_parse_hex_key();
    if (failures == 0) {
        printf("PASS: all esp_now_proto tests\n");
        return 0;
    }
    printf("%d failure(s)\n", failures);
    return 1;
}
