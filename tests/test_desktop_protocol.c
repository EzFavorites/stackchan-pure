/*
 * Host tests for the pure-C desktop protocol (framer + JSON parse +
 * outbound builders). Mirrors the Rust stackchan-desktop-protocol tests
 * and the BLE wire contract. No ESP-IDF.
 */
#include "stackchan_desktop_protocol.h"

#include <stdio.h>
#include <string.h>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    ++g_checks; \
    if (!(cond)) { \
        ++g_failures; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static void test_framer_single_line_no_newline(void)
{
    stackchan_desktop_framer_t f;
    stackchan_desktop_framer_init(&f);
    uint8_t line1[256];
    uint8_t *out[] = { line1 };
    CHECK(stackchan_desktop_framer_push(&f, (const uint8_t *)"{\"total\":1}", 11, out, 1, sizeof(line1)) == 0);
    CHECK(stackchan_desktop_framer_pending(&f) == 11);
    stackchan_desktop_framer_reset(&f);
}

static void test_framer_single_complete_line(void)
{
    stackchan_desktop_framer_t f;
    stackchan_desktop_framer_init(&f);
    uint8_t line1[256];
    uint8_t *out[] = { line1 };
    size_t n = stackchan_desktop_framer_push(&f, (const uint8_t *)"{\"x\":1}\n", 8, out, 1, sizeof(line1));
    CHECK(n == 1);
    CHECK(strcmp((char *)line1, "{\"x\":1}") == 0);
    stackchan_desktop_framer_reset(&f);
}

static void test_framer_crlf(void)
{
    stackchan_desktop_framer_t f;
    stackchan_desktop_framer_init(&f);
    uint8_t line1[256];
    uint8_t *out[] = { line1 };
    size_t n = stackchan_desktop_framer_push(&f, (const uint8_t *)"{\"x\":1}\r\n", 9, out, 1, sizeof(line1));
    CHECK(n == 1);
    CHECK(strcmp((char *)line1, "{\"x\":1}") == 0);
    stackchan_desktop_framer_reset(&f);
}

static void test_framer_fragmented(void)
{
    stackchan_desktop_framer_t f;
    stackchan_desktop_framer_init(&f);
    uint8_t line1[256];
    uint8_t *out[] = { line1 };
    stackchan_desktop_framer_push(&f, (const uint8_t *)"{\"to", 4, out, 1, sizeof(line1));
    stackchan_desktop_framer_push(&f, (const uint8_t *)"tal\":", 5, out, 1, sizeof(line1));
    size_t n = stackchan_desktop_framer_push(&f, (const uint8_t *)"1}\n", 3, out, 1, sizeof(line1));
    CHECK(n == 1);
    CHECK(strcmp((char *)line1, "{\"total\":1}") == 0);
    stackchan_desktop_framer_reset(&f);
}

static void test_framer_two_lines(void)
{
    stackchan_desktop_framer_t f;
    stackchan_desktop_framer_init(&f);
    uint8_t line1[64], line2[64];
    uint8_t *out[] = { line1, line2 };
    size_t n = stackchan_desktop_framer_push(&f, (const uint8_t *)"a\nb\n", 4, out, 2, sizeof(line1));
    CHECK(n == 2);
    CHECK(strcmp((char *)line1, "a") == 0);
    CHECK(strcmp((char *)line2, "b") == 0);
    stackchan_desktop_framer_reset(&f);
}

static void test_framer_empty_dropped(void)
{
    stackchan_desktop_framer_t f;
    stackchan_desktop_framer_init(&f);
    uint8_t line1[64], line2[64];
    uint8_t *out[] = { line1, line2 };
    size_t n = stackchan_desktop_framer_push(&f, (const uint8_t *)"a\n\n\nb\n", 6, out, 2, sizeof(line1));
    CHECK(n == 2);
    CHECK(strcmp((char *)line1, "a") == 0);
    CHECK(strcmp((char *)line2, "b") == 0);
    stackchan_desktop_framer_reset(&f);
}

static void test_framer_overflow(void)
{
    stackchan_desktop_framer_t f;
    stackchan_desktop_framer_init(&f);
    static uint8_t blob[STACKCHAN_DESKTOP_MAX_LINE * 2 + 16];
    uint8_t line1[64];
    uint8_t *out[] = { line1 };
    for (size_t i = 0; i < sizeof(blob); ++i) blob[i] = (uint8_t)('a' + (i % 26));
    /* Overlong line, no newline: nothing pushed, then newline recovers. */
    CHECK(stackchan_desktop_framer_push(&f, blob, sizeof(blob), out, 1, sizeof(line1)) == 0);
    blob[0] = '\n';
    CHECK(stackchan_desktop_framer_push(&f, blob, 1, out, 1, sizeof(line1)) == 0);
    /* Now a normal line works. */
    size_t n = stackchan_desktop_framer_push(&f, (const uint8_t *)"ok\n", 3, out, 1, sizeof(line1));
    CHECK(n == 1);
    CHECK(strcmp((char *)line1, "ok") == 0);
    stackchan_desktop_framer_reset(&f);
}

static void test_parse_cmd_owner(void)
{
    stackchan_desktop_inbound_t in;
    int r = stackchan_desktop_parse_inbound(
        (const uint8_t *)"{\"cmd\":\"owner\",\"name\":\"Felix\"}",
        strlen("{\"cmd\":\"owner\",\"name\":\"Felix\"}"), &in);
    CHECK(r == STACKCHAN_DESKTOP_OK);
    CHECK(in.kind == STACKCHAN_DESKTOP_INBOUND_CMD);
    CHECK(in.cmd.kind == STACKCHAN_DESKTOP_CMD_OWNER);
    CHECK(strcmp(in.cmd.name, "Felix") == 0);
}

static void test_parse_cmd_status(void)
{
    stackchan_desktop_inbound_t in;
    int r = stackchan_desktop_parse_inbound(
        (const uint8_t *)"{\"cmd\":\"status\"}", strlen("{\"cmd\":\"status\"}"), &in);
    CHECK(r == STACKCHAN_DESKTOP_OK);
    CHECK(in.kind == STACKCHAN_DESKTOP_INBOUND_CMD);
    CHECK(in.cmd.kind == STACKCHAN_DESKTOP_CMD_STATUS);
}

static void test_parse_cmd_name(void)
{
    stackchan_desktop_inbound_t in;
    int r = stackchan_desktop_parse_inbound(
        (const uint8_t *)"{\"cmd\":\"name\",\"name\":\"Clawd\"}",
        strlen("{\"cmd\":\"name\",\"name\":\"Clawd\"}"), &in);
    CHECK(r == STACKCHAN_DESKTOP_OK);
    CHECK(in.cmd.kind == STACKCHAN_DESKTOP_CMD_SET_NAME);
    CHECK(strcmp(in.cmd.name, "Clawd") == 0);
}

static void test_parse_cmd_char_begin(void)
{
    stackchan_desktop_inbound_t in;
    int r = stackchan_desktop_parse_inbound(
        (const uint8_t *)"{\"cmd\":\"char_begin\",\"name\":\"bufo\",\"total\":184320}",
        strlen("{\"cmd\":\"char_begin\",\"name\":\"bufo\",\"total\":184320}"), &in);
    CHECK(r == STACKCHAN_DESKTOP_OK);
    CHECK(in.cmd.kind == STACKCHAN_DESKTOP_CMD_CHAR_BEGIN);
    CHECK(strcmp(in.cmd.name, "bufo") == 0);
    CHECK(in.cmd.total == 184320);
}

static void test_parse_cmd_file(void)
{
    stackchan_desktop_inbound_t in;
    int r = stackchan_desktop_parse_inbound(
        (const uint8_t *)"{\"cmd\":\"file\",\"path\":\"manifest.json\",\"size\":412}",
        strlen("{\"cmd\":\"file\",\"path\":\"manifest.json\",\"size\":412}"), &in);
    CHECK(r == STACKCHAN_DESKTOP_OK);
    CHECK(in.cmd.kind == STACKCHAN_DESKTOP_CMD_FILE);
    CHECK(strcmp(in.cmd.path, "manifest.json") == 0);
    CHECK(in.cmd.size == 412);
}

static void test_parse_cmd_chunk_base64(void)
{
    /* "hello" = aGVsbG8= */
    stackchan_desktop_inbound_t in;
    int r = stackchan_desktop_parse_inbound(
        (const uint8_t *)"{\"cmd\":\"chunk\",\"d\":\"aGVsbG8=\"}",
        strlen("{\"cmd\":\"chunk\",\"d\":\"aGVsbG8=\"}"), &in);
    CHECK(r == STACKCHAN_DESKTOP_OK);
    CHECK(in.cmd.kind == STACKCHAN_DESKTOP_CMD_CHUNK);
    CHECK(in.cmd.chunk_len == 5);
    CHECK(memcmp(in.cmd.chunk, "hello", 5) == 0);
}

static void test_parse_turn(void)
{
    stackchan_desktop_inbound_t in;
    int r = stackchan_desktop_parse_inbound(
        (const uint8_t *)"{\"evt\":\"turn\",\"role\":\"assistant\",\"content\":[]}",
        strlen("{\"evt\":\"turn\",\"role\":\"assistant\",\"content\":[]}"), &in);
    CHECK(r == STACKCHAN_DESKTOP_OK);
    CHECK(in.kind == STACKCHAN_DESKTOP_INBOUND_TURN);
}

static void test_parse_time_sync(void)
{
    stackchan_desktop_inbound_t in;
    int r = stackchan_desktop_parse_inbound(
        (const uint8_t *)"{\"time\":[1700000000,28800]}",
        strlen("{\"time\":[1700000000,28800]}"), &in);
    CHECK(r == STACKCHAN_DESKTOP_OK);
    CHECK(in.kind == STACKCHAN_DESKTOP_INBOUND_TIME_SYNC);
    CHECK(in.time.epoch_secs == 1700000000);
    CHECK(in.time.tz_offset_secs == 28800);
}

static void test_parse_snapshot(void)
{
    stackchan_desktop_inbound_t in;
    int r = stackchan_desktop_parse_inbound(
        (const uint8_t *)"{\"total\":3,\"running\":1,\"msg\":\"hello\",\"tokens\":42}",
        strlen("{\"total\":3,\"running\":1,\"msg\":\"hello\",\"tokens\":42}"), &in);
    CHECK(r == STACKCHAN_DESKTOP_OK);
    CHECK(in.kind == STACKCHAN_DESKTOP_INBOUND_SNAPSHOT);
    CHECK(in.total == 3);
    CHECK(in.running == 1);
    CHECK(strcmp(in.msg, "hello") == 0);
    CHECK(in.tokens == 42);
}
static void test_parse_snapshot_prompt(void)
{
    stackchan_desktop_inbound_t in;
    const char *full =
        "{\"prompt\":{\"id\":\"req_1\",\"tool\":\"Bash\",\"hint\":\"ls\"}}";
    int r = stackchan_desktop_parse_inbound(
        (const uint8_t *)full, strlen(full), &in);
    CHECK(r == STACKCHAN_DESKTOP_OK);
    CHECK(in.prompt_present);
    CHECK(strcmp(in.prompt_id, "req_1") == 0);
    CHECK(strcmp(in.prompt_tool, "Bash") == 0);
    CHECK(strcmp(in.prompt_hint, "ls") == 0);

    /* `null` == absent. */
    const char *nullline = "{\"prompt\":null,\"total\":1}";
    r = stackchan_desktop_parse_inbound((const uint8_t *)nullline,
                                        strlen(nullline), &in);
    CHECK(r == STACKCHAN_DESKTOP_OK);
    CHECK(!in.prompt_present);
    CHECK(in.total == 1);

    /* Missing id rejected. */
    const char *noid = "{\"prompt\":{\"tool\":\"Bash\"}}";
    r = stackchan_desktop_parse_inbound((const uint8_t *)noid,
                                        strlen(noid), &in);
    CHECK(r == STACKCHAN_DESKTOP_ERR_MISSING_FIELD);

    /* Wrong shape rejected. */
    const char *bad = "{\"prompt\":42}";
    r = stackchan_desktop_parse_inbound((const uint8_t *)bad,
                                        strlen(bad), &in);
    CHECK(r == STACKCHAN_DESKTOP_ERR_BAD_VALUE);

    /* Empty id rejected. */
    const char *empty = "{\"prompt\":{\"id\":\"\"}}";
    r = stackchan_desktop_parse_inbound((const uint8_t *)empty,
                                        strlen(empty), &in);
    CHECK(r == STACKCHAN_DESKTOP_ERR_MISSING_FIELD);
}

static void test_parse_unknown_cmd(void)
{
    stackchan_desktop_inbound_t in;
    int r = stackchan_desktop_parse_inbound(
        (const uint8_t *)"{\"cmd\":\"future_thing\",\"x\":1}",
        strlen("{\"cmd\":\"future_thing\",\"x\":1}"), &in);
    CHECK(r == STACKCHAN_DESKTOP_OK);
    CHECK(in.cmd.kind == STACKCHAN_DESKTOP_CMD_UNKNOWN);
}

static void test_parse_malformed(void)
{
    stackchan_desktop_inbound_t in;
    CHECK(stackchan_desktop_parse_inbound((const uint8_t *)"[1,2,3]", 7, &in) == STACKCHAN_DESKTOP_ERR_MALFORMED);
    CHECK(stackchan_desktop_parse_inbound((const uint8_t *)"", 0, &in) == STACKCHAN_DESKTOP_ERR_EMPTY);
}

static void test_safe_paths(void)
{
    const char *safe[] = {
        "manifest.json", "idle_0.gif", "subdir/icon.png",
        "deep/nested/path.bin", "file with spaces.txt", "unicode_\xe5\x90\x8d.dat",
    };
    for (size_t i = 0; i < sizeof(safe) / sizeof(safe[0]); ++i) {
        CHECK(stackchan_desktop_is_safe_relative_path(safe[i]));
    }
    const char *unsafe[] = {
        "..", "../etc/passwd", "foo/..", "foo/../bar", "a/b/../../c",
        ".", "./hidden", "/etc/passwd", "/", "\\Windows\\System32", "\\",
        "C:/Users/admin/file", "c:\\foo", "~/private", "~root/.ssh/id_rsa", "",
        "foo\\bar",
    };
    for (size_t i = 0; i < sizeof(unsafe) / sizeof(unsafe[0]); ++i) {
        CHECK(!stackchan_desktop_is_safe_relative_path(unsafe[i]));
    }
}

static void test_build_permission(void)
{
    uint8_t buf[256];
    int n = stackchan_desktop_build_permission(buf, sizeof(buf), "abc123", "once");
    CHECK(n > 0);
    CHECK(strcmp((char *)buf, "{\"cmd\":\"permission\",\"id\":\"abc123\",\"decision\":\"once\"}\n") == 0);
}

static void test_build_ack(void)
{
    uint8_t buf[256];
    int n = stackchan_desktop_build_ack(buf, sizeof(buf), "chunk", true, 412, NULL);
    CHECK(n > 0);
    CHECK(strcmp((char *)buf, "{\"cmd\":\"chunk\",\"ok\":true,\"n\":412}\n") == 0);
}

static void test_build_status_ack(void)
{
    uint8_t buf[512];
    int n = stackchan_desktop_build_status_ack(
        buf, sizeof(buf), "Clawd", true, 87, 3800, -120, true,
        1234, 200000, 10, 2, 5, 3, 7);
    CHECK(n > 0);
    CHECK(strstr((char *)buf, "\"cmd\":\"status\"") != NULL);
    CHECK(strstr((char *)buf, "\"name\":\"Clawd\"") != NULL);
    CHECK(strstr((char *)buf, "\"sec\":true") != NULL);
    CHECK(strstr((char *)buf, "\"pct\":87") != NULL);
    CHECK(strstr((char *)buf, "\"appr\":10") != NULL);
    CHECK(strstr((char *)buf, "\"lvl\":7") != NULL);
}

int main(void)
{
    test_framer_single_line_no_newline();
    test_framer_single_complete_line();
    test_framer_crlf();
    test_framer_fragmented();
    test_framer_two_lines();
    test_framer_empty_dropped();
    test_framer_overflow();
    test_parse_cmd_owner();
    test_parse_cmd_status();
    test_parse_cmd_name();
    test_parse_cmd_char_begin();
    test_parse_cmd_file();
    test_parse_cmd_chunk_base64();
    test_parse_turn();
    test_parse_time_sync();
    test_parse_snapshot();
    test_parse_snapshot_prompt();
    test_parse_unknown_cmd();
    test_parse_malformed();
    test_safe_paths();
    test_build_permission();
    test_build_ack();
    test_build_status_ack();

    printf("desktop: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
