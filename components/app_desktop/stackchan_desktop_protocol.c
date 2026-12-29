/*
 * Pure-C desktop (NUS) wire protocol implementation.
 * Ported from crates/stackchan-desktop-protocol (LineFramer + JSON
 * surface). No ESP-IDF dependencies — host-testable.
 */
#include "stackchan_desktop_protocol.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* ------------------------------------------------------------------ */
/* Line framer                                                         */
/* ------------------------------------------------------------------ */

void stackchan_desktop_framer_init(stackchan_desktop_framer_t *f)
{
    if (f == NULL) return;
    f->len = 0;
    f->overflow = 0;
}

size_t stackchan_desktop_framer_push(stackchan_desktop_framer_t *f,
                                     const uint8_t *chunk, size_t len,
                                     uint8_t *out[], size_t out_cap,
                                     size_t line_cap)
{
    if (f == NULL || chunk == NULL) return 0;
    size_t pushed = 0;
    for (size_t i = 0; i < len; ++i) {
        uint8_t byte = chunk[i];
        if (byte == '\n') {
            if (f->overflow == 0) {
                size_t llen = f->len;
                if (llen > 0 && f->buf[llen - 1] == '\r') {
                    --llen;
                }
                if (llen > 0 && pushed < out_cap && llen + 1 <= line_cap) {
                    memcpy(out[pushed], f->buf, llen);
                    out[pushed][llen] = '\0';
                    ++pushed;
                }
                f->len = 0;
            } else {
                /* Discard the overlong line; recover at newline. */
                f->len = 0;
                f->overflow = 0;
            }
        } else if (f->len >= STACKCHAN_DESKTOP_MAX_LINE) {
            ++f->overflow;
        } else {
            f->buf[f->len++] = byte;
        }
    }
    return pushed;
}

void stackchan_desktop_framer_reset(stackchan_desktop_framer_t *f)
{
    if (f == NULL) return;
    f->len = 0;
    f->overflow = 0;
}

size_t stackchan_desktop_framer_pending(const stackchan_desktop_framer_t *f)
{
    return (f == NULL) ? 0 : f->len;
}

/* ------------------------------------------------------------------ */
/* Minimal JSON scanner (RFC 8259 subset, no allocation).              */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *s;
    size_t len;
    size_t pos;
} json_scanner_t;

static void json_skip_ws(json_scanner_t *sc)
{
    while (sc->pos < sc->len) {
        char c = sc->s[sc->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            ++sc->pos;
        } else {
            break;
        }
    }
}

static int json_expect(json_scanner_t *sc, char c)
{
    json_skip_ws(sc);
    if (sc->pos >= sc->len || sc->s[sc->pos] != c) {
        return -1;
    }
    ++sc->pos;
    return 0;
}

/* Advance to the next `"` after the current pos. Returns the number of
 * bytes (including the closing quote) or -1 on unterminated string. */
static int json_skip_string(json_scanner_t *sc)
{
    json_skip_ws(sc);
    if (sc->pos >= sc->len || sc->s[sc->pos] != '"') {
        return -1;
    }
    ++sc->pos;
    while (sc->pos < sc->len) {
        char c = sc->s[sc->pos];
        if (c == '\\') {
            sc->pos += 2;
            continue;
        }
        if (c == '"') {
            ++sc->pos;
            return 0;
        }
        ++sc->pos;
    }
    return -1;
}

/* Copy the contents of a string literal at the cursor into dst (NUL
 * terminated, at most cap-1 bytes). Returns 0 on success. */
static int json_copy_string(json_scanner_t *sc, char *dst, size_t cap)
{
    json_skip_ws(sc);
    if (sc->pos >= sc->len || sc->s[sc->pos] != '"') {
        return -1;
    }
    ++sc->pos;
    size_t n = 0;
    while (sc->pos < sc->len && n + 1 < cap) {
        char c = sc->s[sc->pos];
        if (c == '\\') {
            ++sc->pos;
            if (sc->pos >= sc->len) break;
            char e = sc->s[sc->pos];
            switch (e) {
            case 'n': dst[n++] = '\n'; break;
            case 't': dst[n++] = '\t'; break;
            case 'r': dst[n++] = '\r'; break;
            case 'b': dst[n++] = '\b'; break;
            case 'f': dst[n++] = '\f'; break;
            case 'u': dst[n++] = '?'; sc->pos += 3; break; /* best-effort */
            default:  dst[n++] = e; break;
            }
            ++sc->pos;
            continue;
        }
        if (c == '"') {
            ++sc->pos;
            dst[n] = '\0';
            return 0;
        }
        dst[n++] = c;
        ++sc->pos;
    }
    return -1;
}

/* Advance over a JSON value (recursive, no allocation). */
static int json_skip_value(json_scanner_t *sc)
{
    json_skip_ws(sc);
    if (sc->pos >= sc->len) return -1;
    char c = sc->s[sc->pos];
    if (c == '{') {
        ++sc->pos;
        json_skip_ws(sc);
        if (sc->pos < sc->len && sc->s[sc->pos] == '}') { ++sc->pos; return 0; }
        for (;;) {
            if (json_skip_string(sc) != 0) return -1;
            if (json_expect(sc, ':') != 0) return -1;
            if (json_skip_value(sc) != 0) return -1;
            json_skip_ws(sc);
            if (sc->pos >= sc->len) return -1;
            if (sc->s[sc->pos] == '}') { ++sc->pos; return 0; }
            if (sc->s[sc->pos] != ',') return -1;
            ++sc->pos;
        }
    }
    if (c == '[') {
        ++sc->pos;
        json_skip_ws(sc);
        if (sc->pos < sc->len && sc->s[sc->pos] == ']') { ++sc->pos; return 0; }
        for (;;) {
            if (json_skip_value(sc) != 0) return -1;
            json_skip_ws(sc);
            if (sc->pos >= sc->len) return -1;
            if (sc->s[sc->pos] == ']') { ++sc->pos; return 0; }
            if (sc->s[sc->pos] != ',') return -1;
            ++sc->pos;
        }
    }
    if (c == '"') {
        return json_skip_string(sc);
    }
    if (c == 't' && sc->pos + 4 <= sc->len &&
        memcmp(sc->s + sc->pos, "true", 4) == 0) { sc->pos += 4; return 0; }
    if (c == 'f' && sc->pos + 5 <= sc->len &&
        memcmp(sc->s + sc->pos, "false", 5) == 0) { sc->pos += 5; return 0; }
    if (c == 'n' && sc->pos + 4 <= sc->len &&
        memcmp(sc->s + sc->pos, "null", 4) == 0) { sc->pos += 4; return 0; }
    /* Number */
    if (c == '-' || (c >= '0' && c <= '9')) {
        ++sc->pos;
        while (sc->pos < sc->len &&
               (sc->s[sc->pos] == '.' || sc->s[sc->pos] == 'e' ||
                sc->s[sc->pos] == 'E' || sc->s[sc->pos] == '+' ||
                sc->s[sc->pos] == '-' ||
                (sc->s[sc->pos] >= '0' && sc->s[sc->pos] <= '9'))) {
            ++sc->pos;
        }
        return 0;
    }
    return -1;
}

/* Look up a top-level string field by name. Returns 0 and fills dst on
 * success, -1 if the field is absent or not a string. */
static int json_field_str(const char *s, size_t len, const char *name,
                          char *dst, size_t cap)
{
    json_scanner_t sc = { s, len, 0 };
    if (json_expect(&sc, '{') != 0) return -1;
    json_skip_ws(&sc);
    if (sc.pos < sc.len && sc.s[sc.pos] == '}') return -1;
    for (;;) {
        json_scanner_t key = sc;
        if (json_copy_string(&key, dst, cap) != 0) return -1;
        sc = key;
        if (json_expect(&sc, ':') != 0) return -1;
        if (strcmp(dst, name) == 0) {
            return json_copy_string(&sc, dst, cap);
        }
        if (json_skip_value(&sc) != 0) return -1;
        json_skip_ws(&sc);
        if (sc.pos >= sc.len) return -1;
        if (sc.s[sc.pos] == '}') return -1;
        if (sc.s[sc.pos] != ',') return -1;
        ++sc.pos;
    }
}

/* Copy the raw value (number / string / array / object) of a top-level
 * field into dst. For a string field this is the unquoted contents; for
 * a number it is the numeric token. Returns 0 on success. */
static int json_field_raw(const char *s, size_t len, const char *name,
                          char *dst, size_t cap)
{
    json_scanner_t sc = { s, len, 0 };
    if (json_expect(&sc, '{') != 0) return -1;
    json_skip_ws(&sc);
    if (sc.pos < sc.len && sc.s[sc.pos] == '}') return -1;
    char key[STACKCHAN_DESKTOP_MAX_FIELD];
    for (;;) {
        json_scanner_t k = sc;
        if (json_copy_string(&k, key, sizeof(key)) != 0) return -1;
        sc = k;
        if (json_expect(&sc, ':') != 0) return -1;
        if (strcmp(key, name) == 0) {
            json_skip_ws(&sc);
            size_t start = sc.pos;
            if (json_skip_value(&sc) != 0) return -1;
            size_t vlen = sc.pos - start;
            if (vlen + 1 > cap) return -1;
            /* If it's a quoted string, strip the quotes. */
            if (vlen >= 2 && sc.s[start] == '"' && sc.s[sc.pos - 1] == '"') {
                size_t inner = vlen - 2;
                if (inner + 1 > cap) return -1;
                memcpy(dst, sc.s + start + 1, inner);
                dst[inner] = '\0';
            } else {
                memcpy(dst, sc.s + start, vlen);
                dst[vlen] = '\0';
            }
            return 0;
        }
        if (json_skip_value(&sc) != 0) return -1;
        json_skip_ws(&sc);
        if (sc.pos >= sc.len) return -1;
        if (sc.s[sc.pos] == '}') return -1;
        if (sc.s[sc.pos] != ',') return -1;
        ++sc.pos;
    }
}

static int json_field_u32(const char *s, size_t len, const char *name,
                          uint32_t *out)
{
    char tmp[STACKCHAN_DESKTOP_MAX_FIELD];
    if (json_field_raw(s, len, name, tmp, sizeof(tmp)) != 0) return -1;
    char *end = NULL;
    unsigned long v = strtoul(tmp, &end, 10);
    if (end == tmp || *end != '\0') return -1;
    *out = (uint32_t)v;
    return 0;
}

static int json_field_u64(const char *s, size_t len, const char *name,
                          uint64_t *out)
{
    char tmp[STACKCHAN_DESKTOP_MAX_FIELD];
    if (json_field_raw(s, len, name, tmp, sizeof(tmp)) != 0) return -1;
    char *end = NULL;
    unsigned long long v = strtoull(tmp, &end, 10);
    if (end == tmp || *end != '\0') return -1;
    *out = (uint64_t)v;
    return 0;
}

/* True if the top-level object has the named field (any value). */
static int json_has_field(const char *s, size_t len, const char *name)
{
    char tmp[STACKCHAN_DESKTOP_MAX_FIELD];
    return json_field_raw(s, len, name, tmp, sizeof(tmp)) == 0;
}

/* Parse the snapshot's `prompt` object. The desktop encodes "no prompt"
 * as field-absent or `null`, so absence is not an error — only a
 * non-object value or an empty `id` is (mirrors parse_prompt).
 *
 * Returns 0 on success (present may be false),
 * STACKCHAN_DESKTOP_ERR_BAD_VALUE for a non-object prompt value,
 * STACKCHAN_DESKTOP_ERR_MISSING_FIELD for an absent/empty `prompt.id`. */
static int json_field_prompt(const char *s, size_t len, bool *present,
                             char *id, size_t id_cap,
                             char *tool, size_t tool_cap,
                             char *hint, size_t hint_cap)
{
    *present = false;
    id[0] = '\0';
    tool[0] = '\0';
    hint[0] = '\0';

    char raw[1024];
    if (json_field_raw(s, len, "prompt", raw, sizeof(raw)) != 0) {
        return 0; /* field absent */
    }
    if (strncmp(raw, "null", 4) == 0) return 0;
    if (raw[0] != '{') return STACKCHAN_DESKTOP_ERR_BAD_VALUE; /* shape */

    json_scanner_t sc = { raw, strlen(raw), 0 };
    if (json_expect(&sc, '{') != 0) return STACKCHAN_DESKTOP_ERR_BAD_VALUE;
    json_skip_ws(&sc);
    if (sc.pos < sc.len && sc.s[sc.pos] == '}') {
        /* Empty object -> prompt.id missing. */
        return STACKCHAN_DESKTOP_ERR_MISSING_FIELD;
    }
    char key[STACKCHAN_DESKTOP_MAX_FIELD];
    for (;;) {
        json_scanner_t k = sc;
        if (json_copy_string(&k, key, sizeof(key)) != 0) return -1;
        sc = k;
        if (json_expect(&sc, ':') != 0) return -1;
        if (strcmp(key, "id") == 0) {
            if (json_copy_string(&sc, id, id_cap) != 0) return -1;
        } else if (strcmp(key, "tool") == 0) {
            if (json_copy_string(&sc, tool, tool_cap) != 0) return -1;
        } else if (strcmp(key, "hint") == 0) {
            if (json_copy_string(&sc, hint, hint_cap) != 0) return -1;
        } else {
            if (json_skip_value(&sc) != 0) return -1;
            continue;
        }
        json_skip_ws(&sc);
        if (sc.pos >= sc.len) return -1;
        if (sc.s[sc.pos] == '}') break;
        if (sc.s[sc.pos] != ',') return -1;
        ++sc.pos;
    }
    if (id[0] == '\0') return STACKCHAN_DESKTOP_ERR_MISSING_FIELD;
    *present = true;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Base64 decode (chunk payload). Returns bytes written or -1.        */
/* ------------------------------------------------------------------ */

static int base64_val(uint8_t c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/* Decode the base64 contents of a top-level string field straight into
 * dst, without an intermediate copy. The old implementation buffered the
 * whole field in char tmp[STACKCHAN_DESKTOP_MAX_LINE] (8192 B) on the
 * stack; stackchan_desktop_parse_inbound then needed an 8432 B frame and
 * nus_on_rx (which holds a 9072 B stackchan_desktop_inbound_t) ran on the
 * NimBLE host task whose stack is only 4096 B (CONFIG_BT_NIMBLE_HOST_TASK_
 * STACK_SIZE). Any NUS write post-pairing overflowed deterministically.
 * Streaming keeps the whole RX path under ~1 KB so it fits the host task. */
static int json_field_base64(const char *s, size_t len, const char *name,
                             uint8_t *dst, size_t cap, size_t *out_len)
{
    json_scanner_t sc = { s, len, 0 };
    if (json_expect(&sc, '{') != 0) return -1;
    json_skip_ws(&sc);
    if (sc.pos < sc.len && sc.s[sc.pos] == '}') return -1;
    char key[STACKCHAN_DESKTOP_MAX_FIELD];
    for (;;) {
        json_scanner_t k = sc;
        if (json_copy_string(&k, key, sizeof(key)) != 0) return -1;
        sc = k;
        if (json_expect(&sc, ':') != 0) return -1;
        if (strcmp(key, name) == 0) {
            json_skip_ws(&sc);
            if (sc.pos >= sc.len || sc.s[sc.pos] != '"') return -1;
            ++sc.pos;
            size_t n = 0, slen = 0;
            uint32_t acc = 0;
            int bits = 0;
            for (;;) {
                if (sc.pos >= sc.len) return -1; /* unterminated string */
                char c = sc.s[sc.pos++];
                if (c == '"') break;
                if (c == '\\') {
                    if (sc.pos >= sc.len) return -1;
                    char e = sc.s[sc.pos++];
                    switch (e) {
                    case 'n': c = '\n'; break;
                    case 't': c = '\t'; break;
                    case 'r': c = '\r'; break;
                    case 'b': c = '\b'; break;
                    case 'f': c = '\f'; break;
                    case 'u': c = '?'; sc.pos += 3; break; /* best-effort */
                    default:  c = e; break;
                    }
                }
                if (++slen > STACKCHAN_DESKTOP_MAX_LINE - 2) return -1;
                if (c == '=' || c == '\n' || c == '\r') continue;
                int v = base64_val((uint8_t)c);
                if (v < 0) return -1;
                acc = (acc << 6) | (uint32_t)v;
                bits += 6;
                if (bits >= 8) {
                    bits -= 8;
                    if (n >= cap) return -1;
                    dst[n++] = (uint8_t)((acc >> bits) & 0xFF);
                }
            }
            *out_len = n;
            return 0;
        }
        if (json_skip_value(&sc) != 0) return -1;
        json_skip_ws(&sc);
        if (sc.pos >= sc.len) return -1;
        if (sc.s[sc.pos] == '}') return -1;
        if (sc.s[sc.pos] != ',') return -1;
        ++sc.pos;
    }
}
/* ------------------------------------------------------------------ */

static int parse_cmd_kind(const char *cmd_name)
{
    if (strcmp(cmd_name, "owner") == 0) return STACKCHAN_DESKTOP_CMD_OWNER;
    if (strcmp(cmd_name, "status") == 0) return STACKCHAN_DESKTOP_CMD_STATUS;
    if (strcmp(cmd_name, "name") == 0) return STACKCHAN_DESKTOP_CMD_SET_NAME;
    if (strcmp(cmd_name, "unpair") == 0) return STACKCHAN_DESKTOP_CMD_UNPAIR;
    if (strcmp(cmd_name, "char_begin") == 0) return STACKCHAN_DESKTOP_CMD_CHAR_BEGIN;
    if (strcmp(cmd_name, "file") == 0) return STACKCHAN_DESKTOP_CMD_FILE;
    if (strcmp(cmd_name, "chunk") == 0) return STACKCHAN_DESKTOP_CMD_CHUNK;
    if (strcmp(cmd_name, "file_end") == 0) return STACKCHAN_DESKTOP_CMD_FILE_END;
    if (strcmp(cmd_name, "char_end") == 0) return STACKCHAN_DESKTOP_CMD_CHAR_END;
    return STACKCHAN_DESKTOP_CMD_UNKNOWN;
}

static int parse_cmd(const char *line, size_t len,
                     stackchan_desktop_inbound_t *out)
{
    char cmd_name[STACKCHAN_DESKTOP_MAX_STR] = {0};
    if (json_field_str(line, len, "cmd", cmd_name, sizeof(cmd_name)) != 0) {
        return STACKCHAN_DESKTOP_ERR_MISSING_FIELD;
    }
    out->cmd.kind = (stackchan_desktop_cmd_kind_t)parse_cmd_kind(cmd_name);
    switch (out->cmd.kind) {
    case STACKCHAN_DESKTOP_CMD_OWNER:
    case STACKCHAN_DESKTOP_CMD_SET_NAME:
        if (json_field_str(line, len, "name", out->cmd.name,
                           sizeof(out->cmd.name)) != 0) {
            return STACKCHAN_DESKTOP_ERR_MISSING_FIELD;
        }
        break;
    case STACKCHAN_DESKTOP_CMD_CHAR_BEGIN:
        if (json_field_str(line, len, "name", out->cmd.name,
                           sizeof(out->cmd.name)) != 0) {
            return STACKCHAN_DESKTOP_ERR_MISSING_FIELD;
        }
        if (json_field_u32(line, len, "total", &out->cmd.total) != 0) {
            return STACKCHAN_DESKTOP_ERR_MISSING_FIELD;
        }
        break;
    case STACKCHAN_DESKTOP_CMD_FILE:
        if (json_field_str(line, len, "path", out->cmd.path,
                           sizeof(out->cmd.path)) != 0) {
            return STACKCHAN_DESKTOP_ERR_MISSING_FIELD;
        }
        if (json_field_u32(line, len, "size", &out->cmd.size) != 0) {
            return STACKCHAN_DESKTOP_ERR_MISSING_FIELD;
        }
        break;
    case STACKCHAN_DESKTOP_CMD_CHUNK:
        if (json_field_base64(line, len, "d", out->cmd.chunk,
                              sizeof(out->cmd.chunk), &out->cmd.chunk_len) != 0) {
            return STACKCHAN_DESKTOP_ERR_INVALID_BASE64;
        }
        break;
    default:
        break;
    }
    return STACKCHAN_DESKTOP_OK;
}

int stackchan_desktop_parse_inbound(const uint8_t *line, size_t len,
                                    stackchan_desktop_inbound_t *out)
{
    if (line == NULL || out == NULL || len == 0) {
        return STACKCHAN_DESKTOP_ERR_EMPTY;
    }
    memset(out, 0, sizeof(*out));

    /* Validate UTF-8 (reject continuation bytes in invalid spots). */
    size_t i = 0;
    while (i < len) {
        uint8_t c = line[i];
        if (c < 0x80) { ++i; continue; }
        if ((c & 0xE0) == 0xC0) { i += 2; continue; }
        if ((c & 0xF0) == 0xE0) { i += 3; continue; }
        if ((c & 0xF8) == 0xF0) { i += 4; continue; }
        return STACKCHAN_DESKTOP_ERR_INVALID_UTF8;
    }

    /* Top-level must be an object. */
    const char *s = (const char *)line;
    json_scanner_t probe = { s, len, 0 };
    if (json_expect(&probe, '{') != 0) {
        return STACKCHAN_DESKTOP_ERR_MALFORMED;
    }

    if (json_has_field(s, len, "cmd")) {
        out->kind = STACKCHAN_DESKTOP_INBOUND_CMD;
        return parse_cmd(s, len, out);
    }
    if (json_has_field(s, len, "evt")) {
        char evt[STACKCHAN_DESKTOP_MAX_STR] = {0};
        if (json_field_str(s, len, "evt", evt, sizeof(evt)) != 0) {
            return STACKCHAN_DESKTOP_ERR_MISSING_FIELD;
        }
        if (strcmp(evt, "turn") == 0) {
            out->kind = STACKCHAN_DESKTOP_INBOUND_TURN;
            return STACKCHAN_DESKTOP_OK;
        }
        return STACKCHAN_DESKTOP_ERR_UNKNOWN_KIND;
    }
    if (json_has_field(s, len, "time")) {
        out->kind = STACKCHAN_DESKTOP_INBOUND_TIME_SYNC;
        /* Wire form: "time":[epoch_secs, tz_offset_secs]. */
        json_scanner_t sc = { s, len, 0 };
        if (json_expect(&sc, '{') != 0) return STACKCHAN_DESKTOP_ERR_MALFORMED;
        json_skip_ws(&sc);
        char key[STACKCHAN_DESKTOP_MAX_FIELD];
        if (json_copy_string(&sc, key, sizeof(key)) != 0) return STACKCHAN_DESKTOP_ERR_MALFORMED;
        if (json_expect(&sc, ':') != 0) return STACKCHAN_DESKTOP_ERR_MALFORMED;
        if (json_expect(&sc, '[') != 0) return STACKCHAN_DESKTOP_ERR_MALFORMED;
        char num[STACKCHAN_DESKTOP_MAX_FIELD];
        json_skip_ws(&sc);
        if (sc.pos >= sc.len) return STACKCHAN_DESKTOP_ERR_MALFORMED;
        size_t nstart = sc.pos;
        while (sc.pos < sc.len && (sc.s[sc.pos] == '-' ||
               (sc.s[sc.pos] >= '0' && sc.s[sc.pos] <= '9'))) ++sc.pos;
        size_t nlen = sc.pos - nstart;
        if (nlen == 0 || nlen + 1 > sizeof(num)) return STACKCHAN_DESKTOP_ERR_MALFORMED;
        memcpy(num, sc.s + nstart, nlen);
        num[nlen] = '\0';
        out->time.epoch_secs = (int64_t)strtoll(num, NULL, 10);
        if (json_expect(&sc, ',') != 0) return STACKCHAN_DESKTOP_ERR_MALFORMED;
        json_skip_ws(&sc);
        nstart = sc.pos;
        while (sc.pos < sc.len && (sc.s[sc.pos] == '-' ||
               (sc.s[sc.pos] >= '0' && sc.s[sc.pos] <= '9'))) ++sc.pos;
        nlen = sc.pos - nstart;
        if (nlen == 0 || nlen + 1 > sizeof(num)) return STACKCHAN_DESKTOP_ERR_MALFORMED;
        memcpy(num, sc.s + nstart, nlen);
        num[nlen] = '\0';
        out->time.tz_offset_secs = (int32_t)strtol(num, NULL, 10);
        return STACKCHAN_DESKTOP_OK;
    }
    /* Snapshot (all fields optional). */
    out->kind = STACKCHAN_DESKTOP_INBOUND_SNAPSHOT;
    json_field_str(s, len, "msg", out->msg, sizeof(out->msg));
    json_field_u32(s, len, "total", &out->total);
    json_field_u32(s, len, "running", &out->running);
    json_field_u32(s, len, "waiting", &out->waiting);
    json_field_u64(s, len, "tokens", &out->tokens);
    json_field_u64(s, len, "tokens_today", &out->tokens_today);
    int pr = json_field_prompt(s, len, &out->prompt_present,
                               out->prompt_id, sizeof(out->prompt_id),
                               out->prompt_tool, sizeof(out->prompt_tool),
                               out->prompt_hint, sizeof(out->prompt_hint));
    if (pr != 0) return pr;
    return STACKCHAN_DESKTOP_OK;
}

bool stackchan_desktop_is_safe_relative_path(const char *path)
{
    if (path == NULL || path[0] == '\0') return false;
    if (path[0] == '/' || path[0] == '\\' || path[0] == '~') return false;
    const char *p = path;
    while (*p) {
        if (*p == '\\' || *p == '\0') return false;
        ++p;
    }
    if (strlen(path) >= 2 && path[1] == ':' &&
        ((path[0] >= 'A' && path[0] <= 'Z') ||
         (path[0] >= 'a' && path[0] <= 'z'))) {
        return false;
    }
    const char *seg = path;
    while (*seg) {
        const char *end = strchr(seg, '/');
        size_t seglen = end ? (size_t)(end - seg) : strlen(seg);
        if (seglen == 0 || (seglen == 1 && seg[0] == '.') ||
            (seglen == 2 && seg[0] == '.' && seg[1] == '.')) {
            return false;
        }
        if (!end) break;
        seg = end + 1;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Outbound builders                                                   */
/* ------------------------------------------------------------------ */

int stackchan_desktop_build_permission(uint8_t *buf, size_t cap,
                                       const char *id, const char *decision)
{
    if (buf == NULL || id == NULL || decision == NULL) return -1;
    int n = snprintf((char *)buf, cap,
                     "{\"cmd\":\"permission\",\"id\":\"%s\",\"decision\":\"%s\"}\n",
                     id, decision);
    if (n < 0 || (size_t)n >= cap) return -1;
    return n;
}

int stackchan_desktop_build_ack(uint8_t *buf, size_t cap, const char *cmd,
                                bool ok, uint32_t n_, const char *error)
{
    if (buf == NULL || cmd == NULL) return -1;
    int n;
    if (error != NULL && error[0] != '\0') {
        n = snprintf((char *)buf, cap,
                     "{\"cmd\":\"%s\",\"ok\":%s,\"n\":%u,\"error\":\"%s\"}\n",
                     cmd, ok ? "true" : "false", (unsigned)n_, error);
    } else {
        n = snprintf((char *)buf, cap,
                     "{\"cmd\":\"%s\",\"ok\":%s,\"n\":%u}\n",
                     cmd, ok ? "true" : "false", (unsigned)n_);
    }
    if (n < 0 || (size_t)n >= cap) return -1;
    return n;
}

int stackchan_desktop_build_status_ack(uint8_t *buf, size_t cap,
                                       const char *name, bool sec,
                                       int battery_pct, int battery_mv,
                                       int battery_ma, bool battery_usb,
                                       uint32_t uptime_secs,
                                       uint32_t heap_free_bytes,
                                       uint32_t approvals, uint32_t denies,
                                       uint32_t velocity, uint32_t naps,
                                       uint32_t level)
{
    if (buf == NULL || name == NULL) return -1;
    int n = snprintf(
        (char *)buf, cap,
        "{\"cmd\":\"status\",\"data\":{"
        "\"name\":\"%s\",\"sec\":%s,"
        "\"battery\":{\"pct\":%d,\"mv\":%d,\"ma\":%d,\"usb\":%s},"
        "\"sys\":{\"uptime\":%u,\"heap\":%u},"
        "\"stats\":{\"appr\":%u,\"deny\":%u,\"vel\":%u,\"nap\":%u,\"lvl\":%u}"
        "}}\n",
        name, sec ? "true" : "false",
        battery_pct, battery_mv, battery_ma, battery_usb ? "true" : "false",
        (unsigned)uptime_secs, (unsigned)heap_free_bytes,
        (unsigned)approvals, (unsigned)denies, (unsigned)velocity,
        (unsigned)naps, (unsigned)level);
    if (n < 0 || (size_t)n >= cap) return -1;
    return n;
}
