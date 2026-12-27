#include "settings_ron.h"
#include "app_settings.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Defaults — aligned with stackchan_net::Config::default()             */
/* ------------------------------------------------------------------ */
void settings_defaults(app_settings_t *c)
{
    memset(c, 0, sizeof(*c));
    strlcpy(c->country, "US", sizeof(c->country));
    strlcpy(c->hostname, "stackchan", sizeof(c->hostname));
    strlcpy(c->tz, "UTC", sizeof(c->tz));
    strlcpy(c->sntp_servers[0], "pool.ntp.org", sizeof(c->sntp_servers[0]));
    c->sntp_count = 1;
    c->volume_pct = CONFIG_AUDIO_DEFAULT_VOLUME_PCT;
    c->muted = false;
    c->fov_h_deg = 62.0f;
    c->fov_v_deg = 49.0f;
    c->pan_trim_deg = 0.0f;
    c->tilt_trim_deg = 49.0f;
    c->target_smoothing_alpha = 1.0f;
    c->esp_now_channel = -1;
    c->tx_rate_hz = 5;
    c->led_enabled = true;
    c->led_brightness = 40;
    c->lcd_enabled = true;
    c->lcd_backlight = 60;
    c->camera_follow_enabled = true;
    /* Owner: servo must be DISABLED by default; no default/auto path may
     * enable it. A fresh RON without the field (or a RON missing it) stays
     * off; an explicit `servo_enabled: true` in the file is still honoured. */
    c->servo_enabled = false;
}

/* ------------------------------------------------------------------ */
/* Minimal RON reader (blocks + key: value)                            */
/* ------------------------------------------------------------------ */
static const char *find_block(const char *text, const char *name, size_t *len)
{
    if (!text || !name) return NULL;
    char needle[64];
    snprintf(needle, sizeof(needle), "%s:", name);
    const char *p = text;
    while ((p = strstr(p, needle)) != NULL) {
        const char *q = p + strlen(needle);
        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') q++;
        if (*q == '(') {
            int depth = 1;
            const char *end = q + 1;
            while (*end && depth > 0) {
                if (*end == '(') depth++;
                else if (*end == ')') depth--;
                if (depth > 0) end++;
            }
            if (len != NULL) *len = (size_t)(end - (q + 1));
            return q + 1;
        }
        p += strlen(needle);
    }
    return NULL;
}

static const char *find_key(const char *block, size_t blen, const char *key)
{
    char needle[64];
    snprintf(needle, sizeof(needle), "%s:", key);
    size_t n = strlen(needle);
    if (blen < n) return NULL;
    for (size_t i = 0; i + n <= blen; ++i) {
        if (memcmp(block + i, needle, n) == 0) {
            const char *p = block + i + n;
            while (*p == ' ' || *p == '\t') p++;
            return p;
        }
    }
    return NULL;
}

static void unescape_ron(const char *src, size_t len, char *out, size_t cap)
{
    size_t n = 0;
    for (size_t i = 0; i < len && n + 1 < cap; ++i) {
        if (src[i] == '\\' && i + 1 < len) {
            i++;
            switch (src[i]) {
                case 'n':  out[n++] = '\n'; break;
                case 'r':  out[n++] = '\r'; break;
                case 't':  out[n++] = '\t'; break;
                case '"':  out[n++] = '"';  break;
                case '\\': out[n++] = '\\'; break;
                default:   out[n++] = src[i]; break;
            }
        } else {
            out[n++] = src[i];
        }
    }
    out[n] = '\0';
}

static void ron_str(const char *block, size_t blen, const char *key, char *out, size_t cap)
{
    const char *p = find_key(block, blen, key);
    if (!p || *p != '"') return;
    p++;
    const char *end = p;
    while (*end && *end != '"' && *end != '\n') {
        if (*end == '\\' && end[1]) end++;
        end++;
    }
    unescape_ron(p, (size_t)(end - p), out, cap);
}

static void ron_bool(const char *block, size_t blen, const char *key, bool *out)
{
    const char *p = find_key(block, blen, key);
    if (!p) return;
    if (strncmp(p, "true", 4) == 0) *out = true;
    else if (strncmp(p, "false", 5) == 0) *out = false;
}

static void ron_int(const char *block, size_t blen, const char *key, int *out)
{
    const char *p = find_key(block, blen, key);
    if (!p) return;
    if (strncmp(p, "Some(", 5) == 0) p += 5;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (end != p) *out = (int)v;
}

static void ron_u32(const char *block, size_t blen, const char *key, uint32_t *out)
{
    const char *p = find_key(block, blen, key);
    if (!p) return;
    char *end = NULL;
    unsigned long v = strtoul(p, &end, 10);
    if (end != p) *out = (uint32_t)v;
}

static void ron_float(const char *block, size_t blen, const char *key, float *out)
{
    const char *p = find_key(block, blen, key);
    if (!p) return;
    char *end = NULL;
    float v = strtof(p, &end);
    if (end != p) *out = v;
}

static void ron_str_list(const char *block, size_t blen, const char *key,
                         char (*out)[64], int max_items, int *count)
{
    const char *p = find_key(block, blen, key);
    if (!p || *p != '[') return;
    int n = 0;
    const char *q = p + 1;
    while (*q && *q != ']' && n < max_items) {
        if (*q == '"') {
            q++;
            const char *end = q;
            while (*end && *end != '"' && *end != '\n') {
                if (*end == '\\' && end[1]) end++;
                end++;
            }
            unescape_ron(q, (size_t)(end - q), out[n], 64);
            n++;
            q = end;
        }
        if (*q) q++;
    }
    if (n > 0) *count = n;
}

void settings_parse_ron(const char *text, app_settings_t *c)
{
    settings_defaults(c);
    const char *b;
    size_t n;

    if ((b = find_block(text, "wifi", &n))) {
        ron_str(b, n, "ssid", c->ssid, sizeof(c->ssid));
        ron_str(b, n, "psk", c->psk, sizeof(c->psk));
        ron_str(b, n, "country", c->country, sizeof(c->country));
    }
    if ((b = find_block(text, "mdns", &n))) {
        ron_str(b, n, "hostname", c->hostname, sizeof(c->hostname));
    }
    if ((b = find_block(text, "time", &n))) {
        ron_str(b, n, "tz", c->tz, sizeof(c->tz));
        ron_str_list(b, n, "sntp_servers", c->sntp_servers, 4, &c->sntp_count);
    }
    if ((b = find_block(text, "auth", &n))) {
        ron_str(b, n, "token", c->token, sizeof(c->token));
    }
    if ((b = find_block(text, "audio", &n))) {
        ron_int(b, n, "volume_pct", &c->volume_pct);
        ron_bool(b, n, "muted", &c->muted);
    } else {
        /* Preserve P0's verified loudness baseline when the legacy RON
         * file has no audio block. */
        c->volume_pct = CONFIG_AUDIO_DEFAULT_VOLUME_PCT;
    }
    if ((b = find_block(text, "tracker", &n))) {
        ron_float(b, n, "fov_h_deg", &c->fov_h_deg);
        ron_float(b, n, "fov_v_deg", &c->fov_v_deg);
        ron_float(b, n, "target_smoothing_alpha", &c->target_smoothing_alpha);
        ron_bool(b, n, "flip_x", &c->flip_x);
        ron_bool(b, n, "flip_y", &c->flip_y);
    }
    if ((b = find_block(text, "esp_now", &n))) {
        ron_bool(b, n, "enabled", &c->esp_now_enabled);
        ron_str(b, n, "pmk_hex", c->pmk_hex, sizeof(c->pmk_hex));
        ron_str(b, n, "peer_mac", c->peer_mac, sizeof(c->peer_mac));
        ron_str(b, n, "lmk_hex", c->lmk_hex, sizeof(c->lmk_hex));
        const char *ch = find_key(b, n, "channel");
        if (ch && strncmp(ch, "Some(", 5) == 0) ron_int(b, n, "channel", &c->esp_now_channel);
        else c->esp_now_channel = -1;
        ron_int(b, n, "tx_rate_hz", &c->tx_rate_hz);
    }
    if ((b = find_block(text, "behavior", &n))) {
        ron_bool(b, n, "soliloquy_enabled", &c->soliloquy_enabled);
        ron_bool(b, n, "hourly_chime_enabled", &c->hourly_chime_enabled);
        ron_bool(b, n, "battery_icon_enabled", &c->battery_icon_enabled);
        ron_bool(b, n, "toast_overlay_enabled", &c->toast_overlay_enabled);
        ron_bool(b, n, "led_enabled", &c->led_enabled);
        ron_int(b, n, "led_brightness", &c->led_brightness);
        ron_bool(b, n, "lcd_enabled", &c->lcd_enabled);
        ron_int(b, n, "lcd_backlight", &c->lcd_backlight);
        ron_bool(b, n, "camera_follow_enabled", &c->camera_follow_enabled);
        ron_bool(b, n, "servo_enabled", &c->servo_enabled);
        ron_u32(b, n, "auto_torque_release_ms", &c->auto_torque_release_ms);
        ron_str(b, n, "audio_debug_udp_target", c->audio_debug_udp_target, sizeof(c->audio_debug_udp_target));
        ron_str(b, n, "agent_sidecar_url", c->agent_sidecar_url, sizeof(c->agent_sidecar_url));
        ron_str(b, n, "agent_sidecar_token", c->agent_sidecar_token, sizeof(c->agent_sidecar_token));
        ron_str(b, n, "follower_leader_hostname", c->follower_leader_hostname, sizeof(c->follower_leader_hostname));
        ron_bool(b, n, "wake_word_enabled", &c->wake_word_enabled);
        ron_str(b, n, "wake_word_model", c->wake_word_model, sizeof(c->wake_word_model));
        ron_str(b, n, "persona_name", c->persona_name, sizeof(c->persona_name));
        ron_str(b, n, "speech_locale", c->speech_locale, sizeof(c->speech_locale));
    }
    if ((b = find_block(text, "head", &n))) {
        ron_float(b, n, "pan_trim_deg", &c->pan_trim_deg);
        ron_float(b, n, "tilt_trim_deg", &c->tilt_trim_deg);
    }
    if ((b = find_block(text, "appearance", &n))) {
        ron_str(b, n, "palette", c->palette, sizeof(c->palette));
        ron_str(b, n, "face_geometry", c->face_geometry, sizeof(c->face_geometry));
    }
    if (c->volume_pct < 0) c->volume_pct = 0;
    if (c->volume_pct > 100) c->volume_pct = 100;
    if (c->led_brightness < 0) c->led_brightness = 0;
    if (c->led_brightness > 100) c->led_brightness = 100;
    if (c->lcd_backlight < 0) c->lcd_backlight = 0;
    if (c->lcd_backlight > 100) c->lcd_backlight = 100;
}

/* ------------------------------------------------------------------ */
/* RON renderer — matches render_ron_bare() verbatim                   */
/* ------------------------------------------------------------------ */
static void ron_push_str(char *out, size_t cap, size_t *pos, const char *indent,
                         const char *key, const char *val)
{
    snprintf(out + *pos, cap - *pos, "%s%s: \"", indent, key);
    *pos += strlen(out + *pos);
    for (const char *p = val; *p && *pos + 3 < cap; ++p) {
        if (*p == '\\' || *p == '"') out[(*pos)++] = '\\';
        out[(*pos)++] = *p;
    }
    if (*pos + 3 < cap) {
        out[(*pos)++] = '"';
        out[(*pos)++] = ',';
        out[(*pos)++] = '\n';
        out[*pos] = '\0';
    }
}

static void ron_push_fmt(char *out, size_t cap, size_t *pos, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(out + *pos, cap - *pos, fmt, ap);
    va_end(ap);
    *pos += strlen(out + *pos);
}

esp_err_t settings_render_ron(const app_settings_t *c, char *out, size_t cap)
{
    size_t p = 0;
    out[0] = '\0';
    ron_push_fmt(out, cap, &p, "(\n");
    ron_push_fmt(out, cap, &p, "    wifi: (\n");
    ron_push_str(out, cap, &p, "        ", "ssid", c->ssid);
    ron_push_str(out, cap, &p, "        ", "psk", c->psk);
    ron_push_str(out, cap, &p, "        ", "country", c->country);
    ron_push_fmt(out, cap, &p, "    ),\n");

    ron_push_fmt(out, cap, &p, "    mdns: (\n");
    ron_push_str(out, cap, &p, "        ", "hostname", c->hostname);
    ron_push_fmt(out, cap, &p, "    ),\n");

    ron_push_fmt(out, cap, &p, "    time: (\n");
    ron_push_str(out, cap, &p, "        ", "tz", c->tz);
    ron_push_fmt(out, cap, &p, "        sntp_servers: [\n");
    for (int i = 0; i < c->sntp_count; ++i) {
        ron_push_fmt(out, cap, &p, "            \"%s\",\n", c->sntp_servers[i]);
    }
    ron_push_fmt(out, cap, &p, "        ],\n    ),\n");

    ron_push_fmt(out, cap, &p, "    auth: (\n");
    ron_push_str(out, cap, &p, "        ", "token", c->token);
    ron_push_fmt(out, cap, &p, "    ),\n");

    ron_push_fmt(out, cap, &p, "    audio: (\n");
    ron_push_fmt(out, cap, &p, "        volume_pct: %d,\n", c->volume_pct);
    ron_push_fmt(out, cap, &p, "        muted: %s,\n", c->muted ? "true" : "false");
    ron_push_fmt(out, cap, &p, "    ),\n");

    ron_push_fmt(out, cap, &p, "    tracker: (\n");
    ron_push_fmt(out, cap, &p, "        fov_h_deg: %.6g,\n", c->fov_h_deg);
    ron_push_fmt(out, cap, &p, "        fov_v_deg: %.6g,\n", c->fov_v_deg);
    ron_push_fmt(out, cap, &p, "        target_smoothing_alpha: %.6g,\n", c->target_smoothing_alpha);
    ron_push_fmt(out, cap, &p, "        flip_x: %s,\n", c->flip_x ? "true" : "false");
    ron_push_fmt(out, cap, &p, "        flip_y: %s,\n", c->flip_y ? "true" : "false");
    ron_push_fmt(out, cap, &p, "    ),\n");

    ron_push_fmt(out, cap, &p, "    esp_now: (\n");
    ron_push_fmt(out, cap, &p, "        enabled: %s,\n", c->esp_now_enabled ? "true" : "false");
    ron_push_str(out, cap, &p, "        ", "pmk_hex", c->pmk_hex);
    ron_push_str(out, cap, &p, "        ", "peer_mac", c->peer_mac);
    ron_push_str(out, cap, &p, "        ", "lmk_hex", c->lmk_hex);
    if (c->esp_now_channel >= 0) ron_push_fmt(out, cap, &p, "        channel: Some(%d),\n", c->esp_now_channel);
    else ron_push_fmt(out, cap, &p, "        channel: None,\n");
    ron_push_fmt(out, cap, &p, "        tx_rate_hz: %d,\n", c->tx_rate_hz);
    ron_push_fmt(out, cap, &p, "    ),\n");

    ron_push_fmt(out, cap, &p, "    behavior: (\n");
    ron_push_fmt(out, cap, &p, "        soliloquy_enabled: %s,\n", c->soliloquy_enabled ? "true" : "false");
    ron_push_fmt(out, cap, &p, "        hourly_chime_enabled: %s,\n", c->hourly_chime_enabled ? "true" : "false");
    ron_push_fmt(out, cap, &p, "        battery_icon_enabled: %s,\n", c->battery_icon_enabled ? "true" : "false");
    ron_push_fmt(out, cap, &p, "        toast_overlay_enabled: %s,\n", c->toast_overlay_enabled ? "true" : "false");
    ron_push_fmt(out, cap, &p, "        led_enabled: %s,\n", c->led_enabled ? "true" : "false");
    ron_push_fmt(out, cap, &p, "        led_brightness: %d,\n", c->led_brightness);
    ron_push_fmt(out, cap, &p, "        lcd_enabled: %s,\n", c->lcd_enabled ? "true" : "false");
    ron_push_fmt(out, cap, &p, "        lcd_backlight: %d,\n", c->lcd_backlight);
    ron_push_fmt(out, cap, &p, "        camera_follow_enabled: %s,\n", c->camera_follow_enabled ? "true" : "false");
    ron_push_fmt(out, cap, &p, "        servo_enabled: %s,\n", c->servo_enabled ? "true" : "false");
    ron_push_fmt(out, cap, &p, "        auto_torque_release_ms: %lu,\n", (unsigned long)c->auto_torque_release_ms);
    ron_push_str(out, cap, &p, "        ", "audio_debug_udp_target", c->audio_debug_udp_target);
    ron_push_str(out, cap, &p, "        ", "agent_sidecar_url", c->agent_sidecar_url);
    ron_push_str(out, cap, &p, "        ", "agent_sidecar_token", c->agent_sidecar_token);
    ron_push_str(out, cap, &p, "        ", "follower_leader_hostname", c->follower_leader_hostname);
    ron_push_fmt(out, cap, &p, "        wake_word_enabled: %s,\n", c->wake_word_enabled ? "true" : "false");
    ron_push_str(out, cap, &p, "        ", "wake_word_model", c->wake_word_model);
    ron_push_str(out, cap, &p, "        ", "persona_name", c->persona_name);
    ron_push_str(out, cap, &p, "        ", "speech_locale", c->speech_locale);
    ron_push_fmt(out, cap, &p, "    ),\n");

    ron_push_fmt(out, cap, &p, "    head: (\n");
    ron_push_fmt(out, cap, &p, "        pan_trim_deg: %.6g,\n", c->pan_trim_deg);
    ron_push_fmt(out, cap, &p, "        tilt_trim_deg: %.6g,\n", c->tilt_trim_deg);
    ron_push_fmt(out, cap, &p, "    ),\n");

    ron_push_fmt(out, cap, &p, "    appearance: (\n");
    ron_push_str(out, cap, &p, "        ", "palette", c->palette);
    ron_push_str(out, cap, &p, "        ", "face_geometry", c->face_geometry);
    ron_push_fmt(out, cap, &p, "    ),\n);\n");
    return p >= cap - 8 ? ESP_ERR_INVALID_SIZE : ESP_OK;
}

/* ------------------------------------------------------------------ */
/* JSON renderer — web/src/types.ts::Settings                          */
/* ------------------------------------------------------------------ */
