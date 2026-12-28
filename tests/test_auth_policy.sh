#!/usr/bin/env bash
# Static guards for the auth refactor (PLAN §4.2, hardened from §2.5).
# Read-only: greps the firmware/web source, never builds or runs the device.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

fail() { echo "FAIL: $*" >&2; exit 1; }
ok() { echo "ok: $*"; }

# 1. The old two-argument web_authorize(req, destructive, record) form must
#    be gone everywhere.
if grep -rn 'web_authorize(req, ' components/ 2>/dev/null | grep -q .; then
    fail "old web_authorize(req, ...) form still present"
fi
ok "web_authorize(req, ...) bool-arg form gone"

# 2. Call-site counts (29 total, same as pre-refactor).
n_ctl=$(grep -c 'web_authorize(req)' components/app_web/app_web_control.c || true)
n_sys=$(grep -c 'web_authorize(req)' components/app_web/app_web_system.c || true)
n_mcp=$(grep -c 'web_authorize(req)' components/app_mcp/app_mcp.c || true)
[ "$n_ctl" = "20" ] || fail "app_web_control.c web_authorize count = $n_ctl (want 20)"
[ "$n_sys" = "8" ] || fail "app_web_system.c web_authorize count = $n_sys (want 8)"
[ "$n_mcp" = "1" ] || fail "app_mcp.c web_authorize count = $n_mcp (want 1)"
ok "web_authorize call sites: control=20 system=8 mcp=1 (29 total)"

# 3. The inline gate in app_web_system.c must be gone (no token/compare
#    primitives there).
if grep -n 'web_current_token\|web_bearer_matches' components/app_web/app_web_system.c | grep -q .; then
    fail "app_web_system.c still references web_current_token/web_bearer_matches"
fi
ok "app_web_system.c free of inline token/compare primitives"

# 4. Exactly ONE constant-time comparison implementation remains (count
#    occurrences, not lines, so a second fold on the same line is caught).
n_cmp=$(grep -rnoE 'diff[[:space:]]*\|=' components/app_web/ | wc -l | tr -d ' ')
[ "$n_cmp" = "1" ] || fail "compare-implementation count = $n_cmp (want 1)"
ok "single constant-time compare implementation"

# 5. WEB_ALWAYS_AUTH table: exactly 4 entries, verbatim policy. Any row of
#    the shape `{"METHOD", "uri"},` counts, so a fifth route or a swapped
#    method (PUT/DELETE) cannot slip past the count or the verbatim checks.
n_rule=$(grep -cE '^    \{"[A-Z]+", *"/' components/app_web/app_web_auth.c || true)
[ "$n_rule" = "4" ] || fail "WEB_ALWAYS_AUTH entries = $n_rule (want 4)"
grep -q '"POST", "/restart"' components/app_web/app_web_auth.c || fail "missing POST /restart"
grep -q '"POST", "/factory-reset"' components/app_web/app_web_auth.c || fail "missing POST /factory-reset"
grep -q '"POST", "/firmware/update"' components/app_web/app_web_auth.c || fail "missing POST /firmware/update"
grep -q '"GET",  "/settings/backup"' components/app_web/app_web_auth.c || fail "missing GET /settings/backup"
grep -qE '_Static_assert\(sizeof\(WEB_ALWAYS_AUTH\).*== 4' components/app_web/app_web_auth.c \
    || fail "no _Static_assert guarding table size == 4"
ok "WEB_ALWAYS_AUTH = exactly {POST /restart, POST /factory-reset, POST /firmware/update, GET /settings/backup}"

# 6. h_firmware_update: web_authorize_quiet must precede web_ota_begin (401
#    before 409/503/413/400).
#    Match the actual call lines, not the comment that names the function.
quiet_ln=$(grep -n 'web_authorize_quiet(req)' components/app_web/app_web_system.c | head -1 | cut -d: -f1)
ota_ln=$(grep -n 'web_ota_begin(' components/app_web/app_web_system.c | head -1 | cut -d: -f1)
[ -n "$quiet_ln" ] && [ -n "$ota_ln" ] || fail "could not locate web_authorize_quiet/web_ota_begin call lines"
[ "$quiet_ln" -lt "$ota_ln" ] || fail "web_authorize_quiet ($quiet_ln) not before web_ota_begin ($ota_ln)"
ok "h_firmware_update: web_authorize_quiet (L$quiet_ln) < web_ota_begin (L$ota_ln)"

# 7. web_send_401 still sets WWW-Authenticate: Bearer.
grep -n 'WWW-Authenticate' components/app_web/app_web_http.c | grep -q '"Bearer"' \
    || fail "web_send_401 lost WWW-Authenticate: Bearer"
ok "web_send_401 keeps WWW-Authenticate: Bearer"

# 8. Route table carries no auth fields: no route struct may gain an auth
#    member (policy lives only in WEB_ALWAYS_AUTH). Comment lines are
#    stripped so the descriptive comment about auth can stay.
n_uri=$(grep -c '\.uri = ' components/app_web/app_web.c || true)
[ "$n_uri" = "46" ] || fail "route table .uri entries = $n_uri (want 46)"
if grep -n '\.auth\|auth_required\|always_auth' components/app_web/app_web.c \
    | sed -E 's/^[0-9]+://' \
    | grep -v -E '^[[:space:]]*(//|\*|/\*|\*/)' | grep -q .; then
    fail "route table has auth-related fields"
fi
ok "route table: 46 entries, no auth fields"

# 9. Web side: no prompt() in auth.ts.
if grep -n 'prompt(' web/src/auth.ts 2>/dev/null | grep -q .; then
    fail "web/src/auth.ts still uses prompt()"
fi
ok "web/src/auth.ts free of prompt()"

# 10. Destructive routes must only be reached through authedFetch. Recovery
#     routes go via postRaw() which wraps authedFetch; Settings via authedFetch
#     directly. The literal route strings appear in code (postRaw/authedFetch
#     calls) and in comments; a bare `fetch(<route>)` with no authed wrapper
#     would be a policy bypass.
for path in /restart /factory-reset /settings/backup; do
    # No non-authed fetch() call may reference a destructive route.
    if grep -rn "fetch(.*$path" web/src/ 2>/dev/null | grep -qv 'authedFetch'; then
        fail "bare fetch() to $path in web/src"
    fi
    # Every code line that references the route literal must be an authed
    # fetch wrapper or a comment. Comments use `//`, `/*`, or ` * ` prefixes.
    if grep -rn "\"$path\"\|'$path'\|\`$path\`" web/src/ 2>/dev/null \
        | sed -E 's/^[^:]+:[0-9]+://' \
        | grep -v -E '^[[:space:]]*(//|\*|/\*|\*/)' \
        | grep -v 'authedFetch\|postRaw' | grep -q .; then
        fail "route $path referenced outside authedFetch/postRaw context"
    fi
done
ok "destructive routes (/restart, /factory-reset, /settings/backup) only via authedFetch"

# 11. auth.* i18n keys: en/zh sets identical. EN block starts at "const EN"
#     and ends at its closing "};"; ZH likewise. Extract each block's keys
#     with awk and compare the auth.* subsets.
en_block=$(awk '/^const EN: Record/{f=1} f{print} /^};/{if(f)exit}' web/src/i18n.ts)
zh_block=$(awk '/^const ZH: Record/{f=1} f{print} /^};/{if(f)exit}' web/src/i18n.ts)
[ -n "$en_block" ] || fail "could not locate EN i18n block"
[ -n "$zh_block" ] || fail "could not locate ZH i18n block"
en=$(printf '%s\n' "$en_block" | grep -o '"auth\.[a-z_.]*"' | sort)
zh=$(printf '%s\n' "$zh_block" | grep -o '"auth\.[a-z_.]*"' | sort)
[ -n "$en" ] || fail "no auth.* keys found in EN block"
if [ "$en" != "$zh" ]; then
    fail "auth i18n keys differ en/zh: en=[$(echo "$en" | tr '\n' ' ')] zh=[$(echo "$zh" | tr '\n' ' ')]"
fi
ok "auth.* i18n keys paired (en/zh identical)"

echo "all auth policy guards passed"
