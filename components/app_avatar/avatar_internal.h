#pragma once

#include "app_avatar.h"
#include "app_face.h"
#include "face_dirty.h"

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AVATAR_TASK_MS 50
#define AVATAR_RENDER_PERIOD_MS 120
#define EMOTION_CYCLE_DWELL_MS 4000
#define DECORATOR_EMOTION_HOLD_MS 3000
#define TOAST_TTL_MS 3000
#define BUBBLE_TTL_MS 4000
#define DRIFT_INTERVAL_MS 4000
#define BLINK_CLOSED_MS 180
#define BLINK_OPEN_BASE_MS 5200

#define LED_BRIGHTNESS_PEAK      102
#define LED_BREATH_TROUGH_NUM    6
#define LED_BREATH_TROUGH_DEN    10
#define LED_BREATH_CYCLE_MS      6000
#define LED_LISTEN_PALETTE       0x10C0A0u
#define LED_STEADY_PERIOD_MS     33

typedef struct {
    char emotion[16];
    char mood[16];
    char geometry[16];
    char palette[24];

    bool hold_active;
    char hold_emotion[16];
    uint32_t hold_until;

    int cycle_index;
    uint32_t cycle_start;

    bool dec_explicit_active;
    char dec_explicit[16];
    uint32_t dec_explicit_until;
    bool dec_emotion_active;
    char dec_emotion[16];
    uint32_t dec_emotion_until;
    bool dec_thinking_active;
    uint32_t dec_thinking_until;
    bool dec_listen_active;
    uint32_t dec_listen_until;
    bool dec_pairing_active;
    uint32_t dec_pairing_until;
    bool dec_body_active;
    uint32_t dec_body_until;
    bool dec_loud_active;
    uint32_t dec_loud_until;
    bool dec_shake_active;
    uint32_t dec_shake_until;
    char decorator[16];

    app_avatar_perception_t perception;
    bool touch_was;
    bool loud_armed;
    bool last_intent_valid;
    app_avatar_intent_t last_intent;

    bool bubble_active;
    char bubble[64];
    uint32_t bubble_until;

    bool toast_active;
    char toast_level[8];
    char toast_msg[64];
    uint32_t toast_until;

    bool soliloquy_enabled;
    bool battery_icon_enabled;
    bool toast_overlay_enabled;
    uint32_t soliloquy_next;

    bool sleeping;
    bool camera_mode;

    bool blink_closed;
    uint32_t blink_phase_start;

    int drift_x;
    int drift_y;
    uint32_t drift_next;
    bool drift_init;
    uint32_t drift_rng;
    int breath_px;
    int mouth_micro_y;
    bool micro_init;
    uint32_t micro_next;
    uint32_t micro_rng;
    uint32_t soliloquy_rng;

    face_microsaccade_t microsaccade;
    int gaze_dx;
    int gaze_dy;
    int saccade_dx;
    int saccade_dy;

    face_mouth_from_audio_t mouth_from_audio;
    float mouth_open;

    bool reply_valid;
    bool reply_ok;
    uint32_t reply_seq;
    char reply_text[128];

    app_dance_kf_t *dance_frames;
    size_t dance_count;
    size_t dance_next;
    bool dance_active;
    uint32_t dance_start;
    bool d_pan_set;
    float d_pan;
    bool d_tilt_set;
    float d_tilt;
    bool d_emo_set;
    char d_emo[16];
    bool d_dec_set;
    char d_dec[16];
    bool d_rgb_set;
    uint8_t d_r, d_g, d_b;
} av_state_t;

extern av_state_t s;
extern SemaphoreHandle_t s_lock;
extern uint16_t *s_frame;
/* Previous-rendered face canvas (shadow) and the per-band dirty tracker. */
extern uint16_t *s_prev_frame;
extern face_dirty_state_t s_dirty;
extern app_avatar_blit_stats_t s_blit_stats;
extern SemaphoreHandle_t s_blit_stats_lock;

uint32_t now_ms(void);
bool due(uint32_t now, uint32_t deadline);
void copy_str(char *dst, size_t cap, const char *src);
void apply_flags_locked(void);

uint32_t led_palette_for(const char *e);
uint8_t led_breath_brightness(uint32_t now);
uint16_t led_rgb_to_565(uint8_t r, uint8_t g, uint8_t b);
uint8_t led_scale_channel(uint8_t ch, uint8_t mul);
void leds_clear(void);
void leds_push_steady(uint16_t px);
void leds_set(uint8_t r, uint8_t g, uint8_t b);

int av_rand_offset(uint32_t *rng, int max);
uint32_t av_next_delay_ms(uint32_t *rng);
uint32_t av_soliloquy_interval_ms(uint32_t *rng);
bool emotion_invites_heart(const char *e);
bool emotion_admits_sweat(const char *e);
app_avatar_attention_t attention_now(const av_state_t *st);
face_intent_t intent_to_face(app_avatar_intent_t intent);

void avatar_task(void *arg);
