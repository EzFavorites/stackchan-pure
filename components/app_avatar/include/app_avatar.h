#pragma once

#include <esp_err.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Mirrors stackchan-core::dance::Keyframe (flat JSON fields). */
typedef struct {
    uint32_t at_ms;
    uint8_t has_pan;
    uint8_t has_tilt;
    uint8_t has_emotion;
    uint8_t has_decorator;
    uint8_t has_rgb;
    float pan_deg;
    float tilt_deg;
    char emotion[16];
    char decorator[16];
    uint8_t r;
    uint8_t g;
    uint8_t b;
} app_dance_kf_t;

#define APP_DANCE_MAX_KEYFRAMES 1024
#define APP_DANCE_TAIL_MS 200
#define APP_DANCE_MAX_BYTES (128 * 1024)

typedef struct {
    char emotion[16];
    char mood[16];
    char face_geometry[16];
    char palette[24];
    char decorator[16];      /* "" = none */
    bool sleeping;
    bool camera_mode;
    bool hold_active;
    bool has_last_reply;
    bool last_reply_ok;
    uint32_t last_reply_seq;
    char last_reply_text[128];
} app_avatar_snapshot_t;

/* Blit-band statistics for the dirty-band blit (per-frame, last completed
 * blit). `bands` is the count of pushed bands (30 = full frame), `bytes`
 * the total pushed (full frame = 320*240*2 = 153600), `us` the measured
 * blit duration. */
typedef struct {
    int bands;
    int bytes;
    int us;
    bool full;
} app_avatar_blit_stats_t;

/// Latest dirty-band blit statistics (thread-safe).
void app_avatar_get_blit_stats(app_avatar_blit_stats_t *out);

/// Attention kind for perception-driven expression modifiers.
typedef enum {
    APP_AVATAR_ATTENTION_NONE = 0,
    APP_AVATAR_ATTENTION_LISTENING,
    APP_AVATAR_ATTENTION_THINKING,
    APP_AVATAR_ATTENTION_TRACKING,
    APP_AVATAR_ATTENTION_POINT,
} app_avatar_attention_t;

/// Intent enum matching stackchan-core::Intent order.
typedef enum {
    APP_AVATAR_INTENT_IDLE = 0,
    APP_AVATAR_INTENT_LISTENING,
    APP_AVATAR_INTENT_STARTLED,
    APP_AVATAR_INTENT_PETTED,
    APP_AVATAR_INTENT_PICKED_UP,
    APP_AVATAR_INTENT_SHAKEN,
    APP_AVATAR_INTENT_TILTED,
} app_avatar_intent_t;

/// Perception snapshot consumed by the expression modifiers (gaze,
/// microsaccades, engagement blink boost, StyleFromIntent, body-touch /
/// loud / shake decorators). Perception producers are layered on later;
/// zero-initialised fields mean "no perception" and leave the face on the
/// autonomous animation path.
typedef struct {
    app_avatar_attention_t attention;
    float track_pan_deg;       ///< Tracking target pan
    float track_tilt_deg;      ///< Tracking target tilt
    bool has_point;            ///< Point attention valid (3D look-at)
    float point_x, point_y, point_z;
    bool engaged;              ///< Engagement Locked / Releasing
    bool has_face_centroid;    ///< Face centroid in [-1, 1] per axis
    float face_nx, face_ny;
    app_avatar_intent_t intent;
    bool body_touch_any;       ///< Back-of-head Si12T any zone touched
    float audio_rms;           ///< Microphone RMS (0..1 scale)
} app_avatar_perception_t;

/// Replace the latest perception snapshot (latest-wins, thread-safe).
void app_avatar_set_perception(const app_avatar_perception_t *perception);

/// Start the render/autonomy task. Display must already be initialised.
esp_err_t app_avatar_init(void);

void app_avatar_get(app_avatar_snapshot_t *out);

/// Remote-set emotion with hold timer (0 = immediate release to autonomy).
void app_avatar_set_emotion(const char *emotion, uint32_t hold_ms);

/// EmotionFromTouch: advance along the touch cycle (neutral -> happy ->
/// sleepy -> surprised -> sad -> neutral; reactive-only emotions reset to
/// neutral) and pin the result for 30 s.
void app_avatar_tap(void);
void app_avatar_set_mood(const char *mood);
void app_avatar_set_palette(const char *palette);
void app_avatar_set_geometry(const char *geometry);

/// Explicit decorator hold (8 names; "" clears).
void app_avatar_set_decorator(const char *name, uint32_t hold_ms);
void app_avatar_clear_decorator(void);

/// Speech bubble text with TTL (also used by soliloquy).
void app_avatar_set_bubble(const char *text, uint32_t ttl_ms);

/// Toast band (info/warn/error), fixed 3 s TTL.
void app_avatar_push_toast(const char *level, const char *message);

void app_avatar_set_sleeping(bool sleeping);
bool app_avatar_is_sleeping(void);
void app_avatar_set_camera_mode(bool enabled);
bool app_avatar_camera_mode(void);

/// Camera preview owns the LCD while on; after it exits the avatar must
/// repaint the face on the next render cycle. `app_avatar_force_redraw`
/// flags that repaint (clears the dirty-band state so the diff is
/// meaningless against the camera preview pixels) and is also used when
/// a camera preview blit fails/withdraws.
void app_avatar_force_redraw(void);

/// LCD master switch: false pauses every LCD blit (avatar + camera preview)
/// and turns the backlight off; true restores the backlight to
/// behavior.lcd_backlight and forces the next avatar frame to redraw.
void app_avatar_set_lcd_enabled(bool enabled);
bool app_avatar_lcd_enabled(void);

/// Camera-follow master switch: false stops the camera tracker / face cascade
/// from driving the head or the avatar gaze (preview + capture keep running).
void app_avatar_set_camera_follow(bool enabled);
bool app_avatar_camera_follow(void);

/// True while the avatar is in a bot-initiated "awake" window (listen /
/// thinking). Used by the wake/camera 2选1 gate: the wake-word detector and
/// the camera-follow pipeline are mutually exclusive, both on core 1, so the
/// camera may only stream while the bot is awake (a wake word opened a
/// listen window) and the wake detector pauses while it does. Deliberately
/// excludes the camera-driven TRACKING / POINT attention kinds so a tracked
/// face cannot hold the camera on after the listen window closes.
bool app_avatar_is_awake(void);

void app_avatar_start_listen(uint32_t duration_ms);
void app_avatar_enter_pairing(uint32_t duration_ms);
/// True while the pairing window armed by `app_avatar_enter_pairing` is
/// still open. Read by the ESP-NOW allowlist gate (mirrors Rust
/// `esp_now::PAIR_WINDOW`).
bool app_avatar_pairing_active(void);
void app_avatar_enter_thinking(uint32_t hold_ms);
void app_avatar_exit_thinking(void);

/// Release all holds/overlays and return to autonomous behaviour.
void app_avatar_reset_holds(void);

void app_avatar_set_last_reply(bool ok, uint32_t seq, const char *text);

/// Re-read behavior flags (soliloquy/battery icon/toast overlay) from settings.
void app_avatar_reload_flags(void);

/// Play a validated dance script (copied). Takes over head/emotion/decorator/LED
/// channels for the duration of the script.
esp_err_t app_avatar_play_dance(const app_dance_kf_t *frames, size_t count);

/// Play a named preset: greet / nod / shake / laugh.
bool app_avatar_play_motion(const char *motion);

#ifdef __cplusplus
}
#endif
