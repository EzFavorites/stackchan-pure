#pragma once

#include <esp_err.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Mirrors stackchan_net::Config (schema v1) on /sd/STACKCHAN.RON and
 * web/src/types.ts::Settings over HTTP. */
typedef struct {
    char ssid[33];
    char psk[65];
    char country[8];

    char hostname[64];

    char tz[64];
    char sntp_servers[4][64];
    int sntp_count;

    char token[128];

    int volume_pct;
    bool muted;

    float fov_h_deg;
    float fov_v_deg;
    float target_smoothing_alpha;
    bool flip_x;
    bool flip_y;

    bool esp_now_enabled;
    char pmk_hex[65];
    char peer_mac[24];
    char lmk_hex[65];
    int esp_now_channel;      /* -1 = None */
    int tx_rate_hz;

    bool soliloquy_enabled;
    bool hourly_chime_enabled;
    bool battery_icon_enabled;
    bool toast_overlay_enabled;   ///< warn/error toast band on the LCD
    bool led_enabled;             ///< LED ring master switch (off = no LED output)
    int led_brightness;           ///< LED peak brightness percent 0..100 (default 40)
    bool lcd_enabled;             ///< LCD master switch (off = backlight 0 + no blits)
    int lcd_backlight;            ///< LCD backlight brightness percent 0..100 (default 60)
    bool camera_follow_enabled;   ///< camera tracking/face-cascade drives head+gaze
    bool servo_enabled;           ///< master servo switch
    uint32_t auto_torque_release_ms;
    char audio_debug_udp_target[64];
    char agent_sidecar_url[160];
    char agent_sidecar_token[128];
    char follower_leader_hostname[64];
    bool wake_word_enabled;
    char wake_word_model[32];
    char persona_name[64];
    char speech_locale[16];

    float pan_trim_deg;
    float tilt_trim_deg;

    char palette[32];
    char face_geometry[32];
} app_settings_t;

/// Load /sd/STACKCHAN.RON (or defaults when absent), cache in memory,
/// and apply the persisted audio volume/mute to the codec. Idempotent.
esp_err_t app_settings_init(void);

/// Re-read /sd/STACKCHAN.RON after a late power/SD recovery. When the
/// settings were already loaded, or the SD is still unavailable, this is a
/// no-op returning the current state (ESP_OK only when loaded). Callers use
/// it after a late bsp_power_init() success to re-mount the card that was
/// cold at the first read and recover the persisted config + servo switch.
esp_err_t app_settings_reload(void);

/// Copy the cached configuration under a short mutex lock.
/// Bounded-latency token lookup for auth paths (HTTP + rescue): returns the
/// effective Bearer token (compiled CONFIG_APP_WEB_TOKEN wins; otherwise the
/// persisted settings token) without ever waiting on a stuck SD writer for
/// more than 100 ms. Returns false when no token is configured.
bool app_settings_current_token(char *out, size_t cap);

esp_err_t app_settings_get(app_settings_t *out);

/// True once a STACKCHAN.RON has actually been read from the SD (or
/// persisted to it). False on a settings-unreadable boot: `app_settings_get()`
/// then still returns ESP_OK, but with the compile-time defaults, so callers
/// that must act only on a *confirmed* persisted value (the servo master
/// switch at boot) test this separately instead of trusting ESP_OK.
bool app_settings_loaded(void);
/// Render the cached configuration as Settings JSON. When `redact` is
/// true, non-empty secrets are replaced by "***" (GET /settings).
/// Caller frees the returned heap string.
char *app_settings_render_json(bool redact);

/// Merge a PUT /settings JSON body against the current config (omitted
/// blocks and "***" sentinels preserve current values), atomically
/// persist to /sd/STACKCHAN.RON, and apply audio changes.
/// Returns ESP_ERR_INVALID_ARG on malformed body, ESP_FAIL/503 when SD
/// is unavailable. Sets *reboot_required when a change needs a restart.
esp_err_t app_settings_put_json(const char *body, bool *reboot_required);

/// Persist one behavior flag toggle (bool fields). led_enabled, lcd_enabled,
/// camera_follow_enabled and servo_enabled apply immediately via
/// app_core_apply_settings; the remaining flags need a reboot.
esp_err_t app_settings_set_behavior_flag(const char *field, bool value);
/// Update audio volume/mute in the cached config, atomically persist
/// STACKCHAN.RON, then apply to the codec. ESP_ERR_INVALID_STATE = no SD,
/// ESP_ERR_INVALID_ARG = out of range, ESP_FAIL = SD write failed.
esp_err_t app_settings_set_audio(int volume_pct, bool muted);

/// Apply cached volume/mute to the codec (used at boot).
esp_err_t app_settings_apply_audio(void);

#ifdef __cplusplus
}
#endif
