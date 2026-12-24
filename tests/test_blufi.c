/* Host-side unit tests for the BluFi wire protocol port
 * (mirrors crates/stackchan-net/src/blufi.rs tests).
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "app_blufi.h"

static int g_failures = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

static void test_crc16_known_vectors(void)
{
    CHECK(blufi_crc16_ccitt(NULL, 0) == BLUFI_CRC16_INIT);
    CHECK(blufi_crc16_ccitt((const uint8_t *)"123456789", 9) == 0x29B1);
}

static void test_type_byte_packs(void)
{
    uint8_t out[64];
    size_t len = 0;
    /* Data (low 2 bits = 01) carrying SendStaSsid (subtype 0x02):
     * Type byte = (0x02 << 2) | 0x01 = 0x09. */
    blufi_build_result_t r = blufi_build_frame(BLUFI_TYPE_DATA, 0x02, 0,
                                               (const uint8_t *)"my-ap", 5,
                                               out, sizeof(out), &len);
    CHECK(r == BLUFI_BUILD_OK);
    CHECK(out[0] == 0x09);
}

static void test_round_trip_ack(void)
{
    uint8_t out[64];
    size_t len = 0;
    uint8_t data = 0x07;
    blufi_build_result_t r = blufi_build_frame(BLUFI_TYPE_CONTROL, BLUFI_CTRL_ACK,
                                               42, &data, 1, out, sizeof(out), &len);
    CHECK(r == BLUFI_BUILD_OK);
    blufi_frame_t f;
    blufi_parse_result_t pr = blufi_parse_frame(out, len, &f);
    CHECK(pr == BLUFI_PARSE_OK);
    CHECK(f.frame_type == BLUFI_TYPE_CONTROL);
    CHECK(f.subtype == BLUFI_CTRL_ACK);
    CHECK(f.sequence == 42);
    CHECK(f.data_len == 1 && f.data[0] == 0x07);
    CHECK(f.frame_control & BLUFI_FC_DIRECTION_DEV_TO_CENTRAL);
    CHECK(f.frame_control & BLUFI_FC_CHECKSUM);
    CHECK(!f.fragmented);
    CHECK(!f.encrypted);
}

static void test_round_trip_ssid(void)
{
    uint8_t out[64];
    size_t len = 0;
    const char *ssid = "my-home-network";
    blufi_build_result_t r = blufi_build_frame(BLUFI_TYPE_DATA,
                                               BLUFI_DATA_SEND_STA_SSID,
                                               5, (const uint8_t *)ssid,
                                               strlen(ssid), out, sizeof(out), &len);
    CHECK(r == BLUFI_BUILD_OK);
    blufi_frame_t f;
    CHECK(blufi_parse_frame(out, len, &f) == BLUFI_PARSE_OK);
    CHECK(f.frame_type == BLUFI_TYPE_DATA);
    CHECK(f.subtype == BLUFI_DATA_SEND_STA_SSID);
    CHECK(f.data_len == strlen(ssid));
    CHECK(memcmp(f.data, ssid, strlen(ssid)) == 0);
}

static void test_round_trip_password(void)
{
    uint8_t out[64];
    size_t len = 0;
    const char *pw = "correct-horse-battery-staple";
    blufi_build_result_t r = blufi_build_frame(BLUFI_TYPE_DATA,
                                               BLUFI_DATA_SEND_STA_PASSWORD,
                                               6, (const uint8_t *)pw,
                                               strlen(pw), out, sizeof(out), &len);
    CHECK(r == BLUFI_BUILD_OK);
    blufi_frame_t f;
    CHECK(blufi_parse_frame(out, len, &f) == BLUFI_PARSE_OK);
    CHECK(f.subtype == BLUFI_DATA_SEND_STA_PASSWORD);
    CHECK(memcmp(f.data, pw, strlen(pw)) == 0);
}

static void test_rejects_short_buffer(void)
{
    blufi_frame_t f;
    CHECK(blufi_parse_frame(NULL, 0, &f) == BLUFI_PARSE_TRUNCATED);
    const uint8_t short_buf[3] = {0, 0, 0};
    CHECK(blufi_parse_frame(short_buf, 3, &f) == BLUFI_PARSE_TRUNCATED);
}

static void test_rejects_bad_data_length(void)
{
    /* Header says 10-byte data + checksum-on (+2 CRC), but only header. */
    const uint8_t buf[4] = {0x09, BLUFI_FC_CHECKSUM, 0x00, 0x0A};
    blufi_frame_t f;
    CHECK(blufi_parse_frame(buf, 4, &f) == BLUFI_PARSE_BAD_DATA_LENGTH);
}

static void test_rejects_corrupted_crc(void)
{
    uint8_t out[64];
    size_t len = 0;
    uint8_t data = 0x00;
    blufi_build_frame(BLUFI_TYPE_CONTROL, BLUFI_CTRL_ACK, 1, &data, 1,
                      out, sizeof(out), &len);
    out[len - 1] ^= 0xFF;
    blufi_frame_t f;
    CHECK(blufi_parse_frame(out, len, &f) == BLUFI_PARSE_BAD_CRC);
}

static void test_accepts_checksum_off(void)
{
    const uint8_t buf[5] = {
        (uint8_t)(BLUFI_CTRL_ACK << 2), /* type: subtype=0 (Ack), type=00 (Control) */
        0x00,                           /* frame control: nothing set */
        0x09,                           /* sequence */
        0x01,                           /* data length */
        0x42,                           /* data */
    };
    blufi_frame_t f;
    CHECK(blufi_parse_frame(buf, 5, &f) == BLUFI_PARSE_OK);
    CHECK(f.subtype == BLUFI_CTRL_ACK);
    CHECK(f.sequence == 0x09);
    CHECK(f.data_len == 1 && f.data[0] == 0x42);
}

static void test_surfaces_fragment_and_encrypted(void)
{
    uint8_t out[64];
    size_t len = 0;
    const uint8_t z[4] = {0, 0, 0, 0};
    blufi_build_frame(BLUFI_TYPE_DATA, BLUFI_DATA_SEND_STA_SSID, 0,
                      z, 4, out, sizeof(out), &len);
    out[1] |= BLUFI_FC_FRAGMENT | BLUFI_FC_ENCRYPTED;
    blufi_frame_t f;
    CHECK(blufi_parse_frame(out, len, &f) == BLUFI_PARSE_OK);
    CHECK(f.fragmented);
    CHECK(f.encrypted);
}

static void test_report_wifi_status_payload(void)
{
    uint8_t p[3];
    blufi_build_report_wifi_status(BLUFI_WIFI_CONN_CONNECTED, p);
    CHECK(p[0] == BLUFI_WIFI_OP_MODE_STA);
    CHECK(p[1] == BLUFI_WIFI_CONN_CONNECTED);
    CHECK(p[2] == 0x00);
}

int main(void)
{
    test_crc16_known_vectors();
    test_type_byte_packs();
    test_round_trip_ack();
    test_round_trip_ssid();
    test_round_trip_password();
    test_rejects_short_buffer();
    test_rejects_bad_data_length();
    test_rejects_corrupted_crc();
    test_accepts_checksum_off();
    test_surfaces_fragment_and_encrypted();
    test_report_wifi_status_payload();
    if (g_failures == 0) {
        printf("blufi: all checks passed\n");
        return 0;
    }
    printf("blufi: %d check(s) FAILED\n", g_failures);
    return 1;
}
