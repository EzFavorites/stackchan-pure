/* Host tests for the web auth policy module (components/app_web/app_web_auth.c).
 * Covers the PLAN §4.1 cases: constant-time secret compare, Bearer header
 * parsing, the four-route policy table, and the pure allow decision.
 * Pure C, no esp_http_server / IDF dependency. */
#include <stdio.h>
#include <string.h>

#include "app_web_auth.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    ++g_checks; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        ++g_failures; \
    } \
} while (0)

/* --- 1. web_secret_equal --------------------------------------------- */

static void test_secret_equal(void)
{
    /* Equal. */
    CHECK(web_secret_equal("abc", "abc"));
    CHECK(web_secret_equal("", ""));
    CHECK(web_secret_equal("token-1", "token-1"));
    /* Same length, differs by one byte. */
    CHECK(!web_secret_equal("abc", "abd"));
    CHECK(!web_secret_equal("abd", "abc"));
    CHECK(!web_secret_equal("aaaa", "aaab"));
    /* Different lengths, including prefix relation. */
    CHECK(!web_secret_equal("abc", "abcd"));
    CHECK(!web_secret_equal("abcd", "abc"));
    CHECK(!web_secret_equal("a", ""));
    /* Empty vs non-empty. */
    CHECK(!web_secret_equal("", "x"));
    CHECK(!web_secret_equal("x", ""));
    /* NULL. */
    CHECK(!web_secret_equal(NULL, "x"));
    CHECK(!web_secret_equal("x", NULL));
    CHECK(!web_secret_equal(NULL, NULL));
    /* Byte-wise: differ only in a middle byte (not first/last). */
    CHECK(!web_secret_equal("abcdef", "abXdef"));
    /* Non-ASCII UTF-8 bytes compare byte-wise. */
    CHECK(web_secret_equal("\xe4\xb8\xad", "\xe4\xb8\xad"));      /* 中 */
    CHECK(!web_secret_equal("\xe4\xb8\xad", "\xe4\xb8\xb8"));     /* 中 vs 丸 */
    /* NUL byte inside both at same position: strlen stops, equal prefix. */
    CHECK(web_secret_equal("ab\0cd", "ab\0xy"));
}

/* --- 2. web_bearer_value_matches ------------------------------------- */

static void test_bearer_matches(void)
{
    const char *tok = "s3cr3t-token";

    /* Exact match. */
    CHECK(web_bearer_value_matches("Bearer s3cr3t-token", tok));
    /* Case-sensitive scheme. */
    CHECK(!web_bearer_value_matches("bearer s3cr3t-token", tok));
    CHECK(!web_bearer_value_matches("BEARER s3cr3t-token", tok));
    CHECK(!web_bearer_value_matches("BearerX s3cr3t-token", tok));
    /* Other scheme / bare token. */
    CHECK(!web_bearer_value_matches("Token s3cr3t-token", tok));
    CHECK(!web_bearer_value_matches("Basic dXNlcjpwYXNz", tok));
    CHECK(!web_bearer_value_matches("s3cr3t-token", tok));
    /* "Bearer " with nothing after -> false. */
    CHECK(!web_bearer_value_matches("Bearer ", tok));
    CHECK(!web_bearer_value_matches("Bearer", tok));
    /* Double space -> false (prefix is exactly one space). */
    CHECK(!web_bearer_value_matches("Bearer  s3cr3t-token", tok));
    /* NULL header. */
    CHECK(!web_bearer_value_matches(NULL, tok));
    CHECK(!web_bearer_value_matches(NULL, NULL));
    /* Wrong token value. */
    CHECK(!web_bearer_value_matches("Bearer wrong", tok));
    CHECK(!web_bearer_value_matches("Bearer s3cr3t-tokenX", tok));
    /* Token containing space / UTF-8 bytes, compared byte-wise. */
    CHECK(web_bearer_value_matches("Bearer a b c", "a b c"));
    CHECK(web_bearer_value_matches("Bearer \xe4\xb8\xad\xe6\x96\x87", "\xe4\xb8\xad\xe6\x96\x87"));
    CHECK(!web_bearer_value_matches("Bearer \xe4\xb8\xad", "\xe4\xb8\xb8"));
    /* Unconfigured token ("" / NULL) never matches. */
    CHECK(!web_bearer_value_matches("Bearer x", ""));
    CHECK(!web_bearer_value_matches("Bearer x", NULL));
}

static void test_bearer_too_long(void)
{
    /* Header >= WEB_AUTH_HEADER_CAP (256) -> false, even with a matching
     * value past the cap (mirrors the httpd read-buffer behaviour). */
    char hdr[WEB_AUTH_HEADER_CAP + 16];
    memset(hdr, 'A', sizeof(hdr) - 1);
    hdr[0] = 'B'; hdr[1] = 'e'; hdr[2] = 'a'; hdr[3] = 'r'; hdr[4] = 'e';
    hdr[5] = 'r'; hdr[6] = ' ';
    hdr[sizeof(hdr) - 1] = '\0';

    /* len == 255 (fits, but value won't match the short token). */
    CHECK(!web_bearer_value_matches(hdr, "x"));
    /* len == 256 -> false (at cap, rejected before compare). */
    hdr[255] = 'A';
    hdr[256] = '\0';
    CHECK(!web_bearer_value_matches(hdr, "x"));
    /* len == 257 -> false. */
    hdr[256] = 'A';
    hdr[257] = '\0';
    CHECK(!web_bearer_value_matches(hdr, "x"));
}

/* --- 3. web_route_needs_token ---------------------------------------- */

static void test_route_needs_token(void)
{
    /* Exactly four always-auth routes. */
    CHECK(WEB_ALWAYS_AUTH_COUNT == 4);
    CHECK(web_route_needs_token("POST", "/restart"));
    CHECK(web_route_needs_token("POST", "/factory-reset"));
    CHECK(web_route_needs_token("POST", "/firmware/update"));
    CHECK(web_route_needs_token("GET", "/settings/backup"));

    /* Method mismatch -> false. */
    CHECK(!web_route_needs_token("GET", "/restart"));
    CHECK(!web_route_needs_token("POST", "/settings/backup"));
    CHECK(!web_route_needs_token("PUT", "/firmware/update"));
    CHECK(!web_route_needs_token("GET", "/factory-reset"));
    CHECK(!web_route_needs_token("DELETE", "/restart"));

    /* URI prefix / suffix traps -> false (exact string match). */
    CHECK(!web_route_needs_token("POST", "/restartX"));
    CHECK(!web_route_needs_token("POST", "/restart/"));
    CHECK(!web_route_needs_token("POST", "/firmware/updateX"));
    CHECK(!web_route_needs_token("POST", "/x/restart"));
    CHECK(!web_route_needs_token("POST", "/settings/backupX"));
    CHECK(!web_route_needs_token("GET", "/xsettings/backup"));

    /* Token-free sample from PLAN §4.1 (all false). */
    static const char *free_routes[][2] = {
        {"POST", "/emotion"}, {"POST", "/volume"}, {"POST", "/mute"},
        {"POST", "/speak"}, {"POST", "/pair"}, {"POST", "/listen"},
        {"POST", "/dance"}, {"POST", "/motion"}, {"POST", "/reset"},
        {"POST", "/sleep"}, {"POST", "/wake"}, {"POST", "/toast"},
        {"POST", "/boot/mode"}, {"PUT", "/settings"}, {"POST", "/behavior"},
        {"POST", "/crash/clear"}, {"POST", "/camera/mode"},
        {"POST", "/camera/capture"}, {"POST", "/head/offsets"},
        {"POST", "/mcp"},
        {"GET", "/settings"}, {"GET", "/crash"},
        {"GET", "/camera/snapshot"}, {"GET", "/health"}, {"GET", "/state"},
        {"GET", "/events"}, {"GET", "/sensors"}, {"GET", "/tasks"},
        {"GET", "/head/offsets"}, {"GET", "/boot/mode"}, {"GET", "/"},
    };
    for (size_t i = 0; i < sizeof(free_routes) / sizeof(free_routes[0]); ++i) {
        CHECK(!web_route_needs_token(free_routes[i][0], free_routes[i][1]));
    }
    /* NULL safety. */
    CHECK(!web_route_needs_token(NULL, "/restart"));
    CHECK(!web_route_needs_token("POST", NULL));
    CHECK(!web_route_needs_token(NULL, NULL));
}

/* --- 4. web_auth_allows ---------------------------------------------- */

static void test_auth_allows(void)
{
    const char *tok = "cfg-token";
    static const char *destructive[][2] = {
        {"POST", "/restart"}, {"POST", "/factory-reset"},
        {"POST", "/firmware/update"}, {"GET", "/settings/backup"},
    };

    /* have_token=false (configured_token NULL or "") x 4 destructive x
     * header present / absent / correct shape -> all false. */
    for (size_t i = 0; i < 4; ++i) {
        CHECK(!web_auth_allows(destructive[i][0], destructive[i][1],
                               NULL, NULL));
        CHECK(!web_auth_allows(destructive[i][0], destructive[i][1],
                               NULL, "Bearer cfg-token"));
        CHECK(!web_auth_allows(destructive[i][0], destructive[i][1],
                               "", NULL));
        CHECK(!web_auth_allows(destructive[i][0], destructive[i][1],
                               "", "Bearer cfg-token"));
    }

    /* have_token=false x non-destructive -> true (LAN stays open). */
    CHECK(web_auth_allows("POST", "/emotion", NULL, NULL));
    CHECK(web_auth_allows("POST", "/volume", "", NULL));
    CHECK(web_auth_allows("POST", "/boot/mode", NULL, NULL));
    CHECK(web_auth_allows("PUT", "/settings", "", NULL));
    CHECK(web_auth_allows("GET", "/settings", NULL, "Bearer whatever"));
    CHECK(web_auth_allows("GET", "/state", NULL, NULL));

    /* have_token=true x 4 destructive x no / wrong / right header. */
    for (size_t i = 0; i < 4; ++i) {
        CHECK(!web_auth_allows(destructive[i][0], destructive[i][1],
                               tok, NULL));
        CHECK(!web_auth_allows(destructive[i][0], destructive[i][1],
                               tok, ""));
        CHECK(!web_auth_allows(destructive[i][0], destructive[i][1],
                               tok, "Bearer wrong"));
        CHECK(!web_auth_allows(destructive[i][0], destructive[i][1],
                               tok, "bearer cfg-token"));
        CHECK(!web_auth_allows(destructive[i][0], destructive[i][1],
                               tok, "Bearer  cfg-token"));
        CHECK(web_auth_allows(destructive[i][0], destructive[i][1],
                              tok, "Bearer cfg-token"));
    }

    /* have_token=true x non-destructive -> true regardless of header. */
    CHECK(web_auth_allows("POST", "/emotion", tok, NULL));
    CHECK(web_auth_allows("POST", "/mcp", tok, "Bearer nonsense"));

    /* NULL method/uri are not always-auth -> allow (never crash). */
    CHECK(web_auth_allows(NULL, NULL, NULL, NULL));
    CHECK(web_auth_allows("POST", NULL, tok, "Bearer cfg-token"));
}

/* --- 5. inputs not mutated ------------------------------------------- */

static void test_inputs_not_mutated(void)
{
    char token[] = "do-not-touch";
    char header[] = "Bearer do-not-touch";
    char token_before[sizeof(token)];
    char header_before[sizeof(header)];

    memcpy(token_before, token, sizeof(token));
    memcpy(header_before, header, sizeof(header));

    CHECK(web_secret_equal(token, "do-not-touch"));
    CHECK(web_bearer_value_matches(header, token));
    CHECK(web_auth_allows("POST", "/restart", token, header));
    CHECK(web_route_needs_token("POST", "/restart"));

    CHECK(memcmp(token, token_before, sizeof(token)) == 0);
    CHECK(memcmp(header, header_before, sizeof(header)) == 0);
}

int main(void)
{
    test_secret_equal();
    test_bearer_matches();
    test_bearer_too_long();
    test_route_needs_token();
    test_auth_allows();
    test_inputs_not_mutated();

    printf("web_auth: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
