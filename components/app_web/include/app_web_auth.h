#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Auth policy — single source of truth for the always-auth (destructive)
 * routes and the one constant-time secret comparison. Pure string/policy
 * logic with no esp_http_server dependency, so this TU compiles and runs
 * in host tests (tests/test_web_auth.c). */

/* Cap on the Authorization header the server will accept/compare, in bytes
 * including the "Bearer " prefix. Mirrors the httpd read buffer used by the
 * glue in app_web_http.c. */
#define WEB_AUTH_HEADER_CAP 256

/* Constant-time secret comparison (length check + byte-wise XOR fold).
 * The ONLY comparison implementation in the firmware. Never modifies or
 * logs its inputs; returns false when either is NULL or lengths differ. */
bool web_secret_equal(const char *a, const char *b);

/* Parse an Authorization header and compare its value against `token`.
 * Exact "Bearer " prefix (case-sensitive, one space), then constant-time
 * value comparison. NULL header, wrong scheme/case, double space, length
 * mismatch, or header >= WEB_AUTH_HEADER_CAP bytes -> false. */
bool web_bearer_value_matches(const char *authorization_header, const char *token);

/* Policy table: exactly the four always-auth (destructive lifecycle)
 * routes. Do not add entries without changing the auth contract. */
typedef struct {
    const char *method;
    const char *uri;
} web_auth_rule_t;

extern const web_auth_rule_t WEB_ALWAYS_AUTH[];
extern const size_t WEB_ALWAYS_AUTH_COUNT;

/* True when (method, uri) is one of the four always-auth routes. */
bool web_route_needs_token(const char *method, const char *uri);

/* Pure auth decision for a request. `configured_token` is the configured
 * token ("" or NULL = not configured); `auth_header_value` is the raw
 * Authorization header (NULL/"" = absent). Non-always-auth routes always
 * allow. Always-auth routes require a configured non-empty token AND a
 * matching Bearer value. Never modifies either input. */
bool web_auth_allows(const char *method, const char *uri,
                     const char *configured_token, const char *auth_header_value);

#ifdef __cplusplus
}
#endif
