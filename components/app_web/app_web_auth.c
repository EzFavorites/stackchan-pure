#include "app_web_auth.h"

#include <string.h>

/* --- constant-time secret compare ------------------------------------ */
/* Length check first (matching the original two copies), then fold the XOR
 * of every byte so the loop always runs the full common length regardless of
 * where the first difference lands. Never logs or writes to its inputs. */
bool web_secret_equal(const char *a, const char *b)
{
    if (a == NULL || b == NULL) return false;
    size_t la = strlen(a);
    size_t lb = strlen(b);
    if (la != lb) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < la; ++i) {
        diff |= (unsigned char)(a[i] ^ b[i]);
    }
    return diff == 0;
}

/* --- Bearer header value --------------------------------------------- */
bool web_bearer_value_matches(const char *authorization_header, const char *token)
{
    if (authorization_header == NULL) return false;
    /* Replicate the httpd read-buffer cap so the pure decision matches what
     * the glue can actually read. */
    if (strlen(authorization_header) >= WEB_AUTH_HEADER_CAP) return false;
    static const char prefix[] = "Bearer ";
    if (strncmp(authorization_header, prefix, sizeof(prefix) - 1) != 0) {
        return false;
    }
    return web_secret_equal(authorization_header + sizeof(prefix) - 1, token);
}

/* --- policy table ----------------------------------------------------- */
/* Exactly the four always-auth (destructive lifecycle) routes. This table is
 * the single source of truth: web_route_needs_token and web_auth_allows
 * consult it, and the route table in app_web.c carries no auth fields. */
const web_auth_rule_t WEB_ALWAYS_AUTH[] = {
    {"POST", "/restart"},
    {"POST", "/factory-reset"},
    {"POST", "/firmware/update"},
    {"GET",  "/settings/backup"},
};

const size_t WEB_ALWAYS_AUTH_COUNT = sizeof(WEB_ALWAYS_AUTH) / sizeof(WEB_ALWAYS_AUTH[0]);

/* Compile-time guard: the auth contract is "exactly four" always-auth
 * routes. Adding a fifth must be an intentional policy change, not a silent
 * table edit. (sizeof of an array is a constant expression, so this works
 * even though WEB_ALWAYS_AUTH_COUNT is a runtime const in C.) */
_Static_assert(sizeof(WEB_ALWAYS_AUTH) / sizeof(WEB_ALWAYS_AUTH[0]) == 4,
               "auth policy table must contain exactly four always-auth routes");

bool web_route_needs_token(const char *method, const char *uri)
{
    if (method == NULL || uri == NULL) return false;
    for (size_t i = 0; i < WEB_ALWAYS_AUTH_COUNT; ++i) {
        if (strcmp(method, WEB_ALWAYS_AUTH[i].method) == 0 &&
            strcmp(uri, WEB_ALWAYS_AUTH[i].uri) == 0) {
            return true;
        }
    }
    return false;
}

/* --- pure decision ---------------------------------------------------- */
bool web_auth_allows(const char *method, const char *uri,
                     const char *configured_token, const char *auth_header_value)
{
    if (!web_route_needs_token(method, uri)) return true;
    /* Always-auth route: a configured non-empty token is mandatory, and the
     * Bearer header must match it exactly. */
    if (configured_token == NULL || configured_token[0] == '\0') return false;
    return web_bearer_value_matches(auth_header_value, configured_token);
}
