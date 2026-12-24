#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "face_dirty.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Pure software renderer for the StackChan avatar face.
 *
 * Pixel-for-pixel port of the Rust reference renderer
 * (crates/stackchan-core/src/{face.rs,draw.rs,palette.rs} and
 * crates/stackchan-firmware/src/main.rs overlays). No ESP-IDF, FreeRTOS or
 * libm dependency, so the same source builds on the host for golden tests.
 */

#define SCALE_DEFAULT 128
#define FACE_CANVAS_W 320
#define FACE_CANVAS_H 240

/* Perception-driven decorator hold times + loud RMS threshold (Rust). */
#define FACE_DECOR_HEART_HOLD_MS 2000
#define FACE_DECOR_SWEAT_HOLD_MS 3000
#define FACE_DECOR_DIZZY_HOLD_MS 4000
#define FACE_SWEAT_RMS_THRESHOLD 0.4f

typedef struct {
    uint16_t *pixels; /* RGB565, row-major, `width * height` words */
    int width;
    int height;
} face_canvas_t;

typedef struct {
    int eye_curve;          /* -100..100 */
    int mouth_curve;        /* -100..100 */
    int cheek_blush;        /* 0..255 */
    int eye_scale;          /* 0..255, 128 = baseline */
    int blink_rate_scale;   /* 0..255, 128 = baseline */
    int breath_depth_scale; /* 0..255, 128 = baseline */
    int open_weight;        /* 0..100 */
    int mouth_weight;       /* 0..100 */
} face_style_t;

typedef struct {
    const char *palette;         /* NULL/"default", "dark", "cute", "dog" */
    const char *geometry;        /* NULL/"default", "chibi", "wide", "sleepy" */
    const char *decorator;       /* NULL/"" = none, plus the 8 decorator names */
    const char *bubble;          /* NULL = no bubble; "" = empty bubble */
    int battery_percent;         /* < 0 = no overlay, else 0..100 */
    bool battery_charging;
    int eye_curve;
    int mouth_curve;
    int cheek_blush;
    int eye_scale;
    bool left_closed;
    bool right_closed;
    int left_weight;             /* 0..100 */
    int right_weight;            /* 0..100 */
    int mouth_weight;            /* 0..100 */
    float mouth_open;            /* 0..1 */
    int eye_dx;                  /* eye centre offsets (drift + breath) */
    int eye_dy;
    int mouth_dx;                /* mouth centre offsets (breath + micro) */
    int mouth_dy;
} face_model_t;

/* Render the face into `c` (equivalent to Rust Face::draw). */
void face_draw(face_canvas_t *c, const face_model_t *m);

/* Firmware overlays (crates/stackchan-firmware/src/main.rs). */
void face_draw_toast(face_canvas_t *c, const char *level, const char *text);
void face_draw_passkey(face_canvas_t *c, unsigned passkey);

/* Firmware sleep override (crates/stackchan-firmware/src/sleep.rs). */
void face_apply_sleep(face_model_t *m);

/* StyleFromEmotion target table + linear 300 ms easing. */
void face_style_target(const char *emotion, face_style_t *out);
void face_style_ease(face_style_t *out, const face_style_t *from,
                     const face_style_t *to, int elapsed_ms, int duration_ms);

/* StyleFromMood: scale blink/breath cadence fields by the mood multiplier. */
void face_style_apply_mood(face_style_t *st, const char *mood);

/* Animation math shared with the Rust modifiers (host-testable). */
uint32_t face_xorshift32(uint32_t *state);
int face_blink_effective_rate(int blink_rate_scale, bool engaged, bool attention_active);
int face_blink_open_ms(int blink_rate_scale, int base_open_ms);
int face_breath_offset_px(int now_ms, int breath_depth_scale, bool attention_active);

/* StyleFromIntent (Rust Intent enum order). Petted adds blush/eye-curve
 * and caps open_weight; every other intent is a no-op today. */
typedef enum {
    FACE_INTENT_IDLE = 0,
    FACE_INTENT_LISTENING,
    FACE_INTENT_STARTLED,
    FACE_INTENT_PETTED,
    FACE_INTENT_PICKED_UP,
    FACE_INTENT_SHAKEN,
    FACE_INTENT_TILTED,
} face_intent_t;
void face_style_apply_intent(face_style_t *st, face_intent_t intent);

/* GazeFromAttention target -> eye-centre offset (both eyes, clamped ±6 px).
 * Face centroid wins when present; otherwise Tracking pan/tilt; otherwise a
 * 3D Point converted via Pose::from_xyz_lookat. */
void face_gaze_target_offset(bool has_centroid, float nx, float ny,
                             bool tracking, float pan_deg, float tilt_deg,
                             bool has_point, float px, float py, float pz,
                             int *dx, int *dy);

/* MicrosaccadeFromAttention state machine (0.5-1.5 s darts, 66 ms hold). */
typedef struct {
    uint32_t rng_state;
    int last_x;
    int last_y;
    bool has_until;
    uint32_t until_ms;
    bool has_next;
    uint32_t next_ms;
} face_microsaccade_t;
void face_microsaccade_init(face_microsaccade_t *st, uint32_t seed);
void face_microsaccade_step(face_microsaccade_t *st, uint32_t now_ms,
                            bool tracking, int *dx, int *dy);

/* MouthFromAudio: TX lip-sync envelope or mic RMS -> dB-mapped, attack/release
 * smoothed, 1/64-quantised mouth_open (matches Rust modifier). */
typedef struct {
    float current;
    bool has_last;
    uint32_t last_ms;
} face_mouth_from_audio_t;

void face_mouth_from_audio_init(face_mouth_from_audio_t *st);
float face_mouth_from_audio_step(face_mouth_from_audio_t *st, uint32_t now_ms,
                                 bool tx_active, float tx_envelope, float mic_rms);


/* Full-frame composition (style easing, sleep override, toast overlay).
 * Pure C: `now_us` is injected so the caller owns the clock. Maintains the
 * 300 ms StyleFromEmotion transition state internally. */
typedef struct {
    const char *emotion;
    const char *palette;
    const char *geometry;
    const char *decorator;
    const char *bubble;
    const char *toast;
    const char *toast_level;   /* "info" / "warn" / "error" */
    int intent;                /* stackchan-core Intent enum (0..6) */
    bool sleeping;
    bool eye_closed;
    int battery_percent;       /* 0..100, or -1 = hide */
    int drift_x;               /* eyes only */
    int drift_y;
    int breath_px;             /* eyes + mouth */
    int mouth_micro_y;         /* mouth only */
    bool charging;
    float mouth_open;          /* 0..1 lip-sync opening */
} app_face_frame_t;

void app_face_reset(void);
/* Render one composed frame into `pixels` (full clear + elements + overlays,
 * exactly the plain-renderer output). The per-band dirty diff is computed
 * separately by the caller against the previous frame. */
void app_face_render_frame(const app_face_frame_t *frame, uint16_t *pixels,
                           int64_t now_us);

#ifdef __cplusplus
}
#endif
