#include "avatar_internal.h"
#include "app_audio.h"
#include "app_ble.h"
#include "app_head.h"
#include "app_health.h"
#include "app_sensors.h"
#include "bsp_cores3.h"
#include "face_dirty.h"
#include "hw_trace.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "app/avatar";

static const char *const k_cycle[] = {
    "neutral", "happy", "sleepy", "surprised", "sad",
};
#define CYCLE_LEN (sizeof(k_cycle) / sizeof(k_cycle[0]))

static const char *const k_soliloquy[] = {
    "hmm...", "I wonder...", "interesting.", "what was that?", "...",
    "hello?", "let's see.", "oh!", "huh.", "okay.",
};
#define SOLILOQUY_LEN (sizeof(k_soliloquy) / sizeof(k_soliloquy[0]))


typedef struct {
    char emotion[16];
    char palette[24];
    char geometry[16];
    char decorator[16];
    char bubble[64];
    bool has_bubble;
    char toast[64];
    char toast_level[8];
    bool has_toast;
    int intent;
    bool sleeping;
    bool eye_closed;
    int battery_percent;
    bool usb_power;
    int drift_x;
    int drift_y;
    int breath_px;
    int mouth_micro_y;
    float mouth_open;
} render_req_t;

static bool important_differs(const render_req_t *a, const render_req_t *b)
{
    return strcmp(a->emotion, b->emotion) != 0 ||
           strcmp(a->palette, b->palette) != 0 ||
           strcmp(a->geometry, b->geometry) != 0 ||
           strcmp(a->decorator, b->decorator) != 0 ||
           strcmp(a->bubble, b->bubble) != 0 ||
           a->has_bubble != b->has_bubble ||
           strcmp(a->toast, b->toast) != 0 ||
           strcmp(a->toast_level, b->toast_level) != 0 ||
           a->has_toast != b->has_toast ||
           a->intent != b->intent ||
           a->sleeping != b->sleeping ||
           a->battery_percent != b->battery_percent ||
           a->usb_power != b->usb_power;
}

void avatar_task(void *arg)
{
    (void)arg;
    render_req_t last;
    memset(&last, 0, sizeof(last));
    last.battery_percent = -2;
    bool have_last = false;
    uint32_t last_render_ms = 0;
    uint32_t last_led_ms = 0;
    /* Wake-edge detector: `/wake` resets the LED throttle so the correct
     * ring colour returns on the very next tick (fixes the sleep gap where
     * the 33 ms steady push re-lit the emotion colour during sleep). */
    bool was_sleeping = false;
    /* LED master-switch edge: when the switch drops we clear the ring once
     * so no stale colour stays lit; on re-enable the throttle is reset so
     * the correct colour returns immediately. */
    bool was_led_on = true;
    uint32_t last_usb_poll_ms = 0;
    bool usb_power = false;
    /* External writer (camera preview) last owned the LCD. */
    bool last_camera_view = false;
    /* Periodic observability: dirty-band stats vs a full-frame blit. */
    uint32_t stats_next_ms = 0;
    face_dirty_state_t *ds = &s_dirty;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(AVATAR_TASK_MS));
        app_health_beat(APP_CH_AVATAR);
        uint32_t now = now_ms();
        int battery = app_sensors_battery_percent();
        if (last_usb_poll_ms == 0 || (uint32_t)(now - last_usb_poll_ms) >= 1000u) {
            bool present = false;
            if (bsp_power_read_usb_present(&present) == ESP_OK) usb_power = present;
            last_usb_poll_ms = now;
        }

        bool apply_led = false;
        uint8_t led_r = 0, led_g = 0, led_b = 0;
        bool clear_led = false;
        bool steady_led = false;
        uint16_t steady_px = 0;
        bool dance_head = false;
        bool dance_ended = false;
        float dance_pan = 0.0f, dance_tilt = 0.0f;

        app_sensors_snapshot_t snap;
        bool have_snap = app_sensors_get(&snap) == ESP_OK;

        xSemaphoreTake(s_lock, portMAX_DELAY);

        /* --- live perception inputs from already-running sensor/audio tasks --- */
        if (have_snap) {
            s.perception.audio_rms = snap.audio_rms;
            s.perception.body_touch_any = snap.body_touch_valid &&
                (snap.body_touch[0] > 0 || snap.body_touch[1] > 0 || snap.body_touch[2] > 0);
        }

        /* --- hold / decorator / bubble / toast expiry --- */
        if (s.hold_active && due(now, s.hold_until)) s.hold_active = false;
        if (s.dec_explicit_active && due(now, s.dec_explicit_until)) s.dec_explicit_active = false;
        if (s.dec_emotion_active && due(now, s.dec_emotion_until)) s.dec_emotion_active = false;
        if (s.dec_thinking_active && due(now, s.dec_thinking_until)) s.dec_thinking_active = false;
        if (s.dec_listen_active && due(now, s.dec_listen_until)) s.dec_listen_active = false;
        if (s.dec_pairing_active && due(now, s.dec_pairing_until)) s.dec_pairing_active = false;
        if (s.dec_body_active && due(now, s.dec_body_until)) s.dec_body_active = false;
        if (s.dec_loud_active && due(now, s.dec_loud_until)) s.dec_loud_active = false;
        if (s.dec_shake_active && due(now, s.dec_shake_until)) s.dec_shake_active = false;
        if (s.bubble_active && due(now, s.bubble_until)) s.bubble_active = false;
        if (s.toast_active && due(now, s.toast_until)) s.toast_active = false;

        /* --- dance player --- */
        if (s.dance_active) {
            uint32_t elapsed = now - s.dance_start;
            while (s.dance_next < s.dance_count &&
                   s.dance_frames[s.dance_next].at_ms <= elapsed) {
                const app_dance_kf_t *kf = &s.dance_frames[s.dance_next++];
                if (kf->has_pan) { s.d_pan_set = true; s.d_pan = kf->pan_deg; }
                if (kf->has_tilt) { s.d_tilt_set = true; s.d_tilt = kf->tilt_deg; }
                if (kf->has_emotion) { s.d_emo_set = true; copy_str(s.d_emo, sizeof(s.d_emo), kf->emotion); }
                if (kf->has_decorator) { s.d_dec_set = true; copy_str(s.d_dec, sizeof(s.d_dec), kf->decorator); }
                if (kf->has_rgb) {
                    s.d_rgb_set = true;
                    s.d_r = kf->r; s.d_g = kf->g; s.d_b = kf->b;
                    apply_led = true;
                    /* Dance RGB obeys the brightness control too: scale the
                     * raw 0..255 keyframe by the runtime peak. */
                    led_r = led_scale_channel(kf->r, s.led_peak);
                    led_g = led_scale_channel(kf->g, s.led_peak);
                    led_b = led_scale_channel(kf->b, s.led_peak);
                }
            }
            if (s.d_pan_set || s.d_tilt_set) {
                dance_head = true;
                dance_pan = s.d_pan_set ? s.d_pan : 0.0f;
                dance_tilt = s.d_tilt_set ? s.d_tilt : 0.0f;
            }
            if (s.dance_count > 0 &&
                elapsed >= s.dance_frames[s.dance_count - 1].at_ms + APP_DANCE_TAIL_MS) {
                free(s.dance_frames);
                s.dance_frames = NULL;
                s.dance_count = 0;
                s.dance_next = 0;
                s.dance_active = false;
                s.d_pan_set = false;
                s.d_tilt_set = false;
                s.d_emo_set = false;
                s.d_dec_set = false;
                s.d_rgb_set = false;
                clear_led = true;
                dance_ended = true;
                ESP_LOGI(TAG, "dance script finished");
            }
        }

        /* --- emotion selection --- */
        char next_emotion[16];
        copy_str(next_emotion, sizeof(next_emotion), s.emotion);
        if (s.hold_active) {
            copy_str(next_emotion, sizeof(next_emotion), s.hold_emotion);
        } else if (s.dance_active && s.d_emo_set) {
            copy_str(next_emotion, sizeof(next_emotion), s.d_emo);
        } else if (!s.sleeping) {
            if (due(now, s.cycle_start + EMOTION_CYCLE_DWELL_MS)) {
                s.cycle_start = now;
                s.cycle_index = (s.cycle_index + 1) % (int)CYCLE_LEN;
            }
            copy_str(next_emotion, sizeof(next_emotion), k_cycle[s.cycle_index]);
        }
        if (strcmp(next_emotion, s.emotion) != 0) {
            /* DecoratorFromEmotion: rising edge into angry / loved. */
            if (strcmp(next_emotion, "angry") == 0) {
                s.dec_emotion_active = true;
                copy_str(s.dec_emotion, sizeof(s.dec_emotion), "angry");
                s.dec_emotion_until = now + DECORATOR_EMOTION_HOLD_MS;
            } else if (strcmp(next_emotion, "loved") == 0) {
                s.dec_emotion_active = true;
                copy_str(s.dec_emotion, sizeof(s.dec_emotion), "shy");
                s.dec_emotion_until = now + DECORATOR_EMOTION_HOLD_MS;
            }
            copy_str(s.emotion, sizeof(s.emotion), next_emotion);
            ESP_LOGI(TAG, "emotion -> %s", s.emotion);
        }

        /* --- perception-driven decorator triggers (rising edges) --- */
        bool touched = s.perception.body_touch_any;
        bool touch_rose = touched && !s.touch_was;
        s.touch_was = touched;
        if (touch_rose && emotion_invites_heart(s.emotion)) {
            s.dec_body_active = true;
            s.dec_body_until = now + FACE_DECOR_HEART_HOLD_MS;
        }
        float rms = s.perception.audio_rms;
        bool loud_above = isfinite(rms) && rms > FACE_SWEAT_RMS_THRESHOLD;
        bool loud_rose = loud_above && !s.loud_armed;
        s.loud_armed = loud_above;
        if (loud_rose && emotion_admits_sweat(s.emotion)) {
            s.dec_loud_active = true;
            s.dec_loud_until = now + FACE_DECOR_SWEAT_HOLD_MS;
        }
        bool was_shaken = s.last_intent_valid &&
                          s.last_intent == APP_AVATAR_INTENT_SHAKEN;
        bool is_shaken = s.perception.intent == APP_AVATAR_INTENT_SHAKEN;
        if (is_shaken && !was_shaken) {
            s.dec_shake_active = true;
            s.dec_shake_until = now + FACE_DECOR_DIZZY_HOLD_MS;
        }
        s.last_intent = s.perception.intent;
        s.last_intent_valid = true;

        /* --- effective decorator (priority order; later Rust trigger wins) --- */
        const char *dec = "";
        if (s.dec_thinking_active) dec = "thinking";
        else if (s.dec_pairing_active) dec = "pairing";
        else if (s.dec_listen_active) dec = "ear";
        else if (s.dance_active && s.d_dec_set) dec = s.d_dec;
        else if (s.dec_explicit_active) dec = s.dec_explicit;
        else if (s.dec_shake_active) dec = "dizzy";
        else if (s.dec_loud_active) dec = "sweat";
        else if (s.dec_body_active) dec = "heart";
        else if (s.dec_emotion_active) dec = s.dec_emotion;
        if (strcmp(dec, s.decorator) != 0) {
            copy_str(s.decorator, sizeof(s.decorator), dec);
            ESP_LOGI(TAG, "decorator -> '%s'", s.decorator[0] ? s.decorator : "none");
        }

        /* --- soliloquy (Rust Soliloquy: xorshift32, 30-90 s) --- */
        if (s.soliloquy_enabled) {
            if (s.soliloquy_next == 0) {
                s.soliloquy_next = now + av_soliloquy_interval_ms(&s.soliloquy_rng);
            } else if (due(now, s.soliloquy_next)) {
                if (s.bubble_active) {
                    s.soliloquy_next = now + av_soliloquy_interval_ms(&s.soliloquy_rng);
                } else {
                    const char *line = k_soliloquy[face_xorshift32(&s.soliloquy_rng) % SOLILOQUY_LEN];
                    s.bubble_active = true;
                    copy_str(s.bubble, sizeof(s.bubble), line);
                    s.bubble_until = now + BUBBLE_TTL_MS;
                    ESP_LOGI(TAG, "soliloquy \"%s\"", line);
                    s.soliloquy_next = now + av_soliloquy_interval_ms(&s.soliloquy_rng);
                }
            }
        }

        /* --- cadence scales (StyleFromEmotion -> Mood -> Intent) --- */
        face_style_t cadence;
        face_style_target(s.emotion, &cadence);
        face_style_apply_mood(&cadence, s.mood);
        face_style_apply_intent(&cadence, intent_to_face(s.perception.intent));
        app_avatar_attention_t attn = attention_now(&s);
        bool attention_active = attn != APP_AVATAR_ATTENTION_NONE;
        bool engaged = s.perception.engaged;

        /* --- gaze (GazeFromAttention) + microsaccades --- */
        bool tracking = attn == APP_AVATAR_ATTENTION_TRACKING;
        bool has_point = attn == APP_AVATAR_ATTENTION_POINT && s.perception.has_point;
        bool has_centroid = s.perception.engaged && s.perception.has_face_centroid;
        face_gaze_target_offset(has_centroid, s.perception.face_nx, s.perception.face_ny,
                                tracking, s.perception.track_pan_deg,
                                s.perception.track_tilt_deg, has_point,
                                s.perception.point_x, s.perception.point_y,
                                s.perception.point_z, &s.gaze_dx, &s.gaze_dy);
        face_microsaccade_step(&s.microsaccade, now, tracking,
                               &s.saccade_dx, &s.saccade_dy);

        /* --- blink (Rust Blink: scale-driven open window, 180 ms closed) --- */
        {
            int rate = face_blink_effective_rate(cadence.blink_rate_scale, engaged,
                                                 attention_active);
            int open_ms = face_blink_open_ms(rate, BLINK_OPEN_BASE_MS);
            if (open_ms <= 0) {
                s.blink_closed = false;
                s.blink_phase_start = now;
            } else if (s.blink_closed) {
                if (due(now, s.blink_phase_start + BLINK_CLOSED_MS)) {
                    s.blink_closed = false;
                    s.blink_phase_start = now;
                }
            } else if (due(now, s.blink_phase_start + (uint32_t)open_ms)) {
                s.blink_closed = true;
                s.blink_phase_start = now;
            }
        }

        /* --- breathing + idle drift + idle micro-expression --- */
        s.breath_px = face_breath_offset_px((int)now, cadence.breath_depth_scale,
                                            attention_active);
        if (!s.drift_init) {
            s.drift_init = true;
            s.drift_next = now + DRIFT_INTERVAL_MS;
        } else if (due(now, s.drift_next)) {
            s.drift_x = av_rand_offset(&s.drift_rng, 6);
            s.drift_y = av_rand_offset(&s.drift_rng, 4);
            s.drift_next = now + DRIFT_INTERVAL_MS;
        }
        if (!s.micro_init) {
            s.micro_init = true;
            s.micro_next = now + av_next_delay_ms(&s.micro_rng);
        } else if (due(now, s.micro_next)) {
            s.mouth_micro_y = av_rand_offset(&s.micro_rng, 3);
            s.micro_next = now + av_next_delay_ms(&s.micro_rng);
        }

        /* --- lip-sync: TX envelope while speaking, mic RMS while idle --- */
        float tx_env = 0.0f;
        bool tx_active = app_audio_tx_lip_sync(&tx_env);
        s.mouth_open = face_mouth_from_audio_step(&s.mouth_from_audio, now,
                                                  tx_active, tx_env,
                                                  s.perception.audio_rms);

        /* --- snapshot the frame request --- */
        render_req_t req;
        memset(&req, 0, sizeof(req));
        copy_str(req.emotion, sizeof(req.emotion), s.emotion);
        copy_str(req.palette, sizeof(req.palette), s.palette);
        copy_str(req.geometry, sizeof(req.geometry), s.geometry);
        copy_str(req.decorator, sizeof(req.decorator), s.decorator);
        if (s.bubble_active) {
            copy_str(req.bubble, sizeof(req.bubble), s.bubble);
            req.has_bubble = true;
        }
        if (s.toast_active && s.toast_overlay_enabled) {
            copy_str(req.toast, sizeof(req.toast), s.toast_msg);
            copy_str(req.toast_level, sizeof(req.toast_level), s.toast_level);
            req.has_toast = true;
        }
        req.intent = (int)intent_to_face(s.perception.intent);
        req.sleeping = s.sleeping;
        req.eye_closed = s.blink_closed;
        if (s.battery_icon_enabled && battery >= 0) {
            req.battery_percent = (battery / 5) * 5;
        } else {
            req.battery_percent = -1;
        }
        req.usb_power = usb_power;
        req.drift_x = s.drift_x + s.gaze_dx + s.saccade_dx;
        req.drift_y = s.drift_y + s.gaze_dy + s.saccade_dy;
        req.breath_px = s.breath_px;
        req.mouth_micro_y = s.mouth_micro_y;
        req.mouth_open = s.mouth_open;
        /* Camera preview owns the LCD while camera_mode is on (app_camera
         * blits frames); the avatar modifiers keep ticking in the background. */
        bool camera_view = s.camera_mode;
        /* Camera just exited: repaint the face on this render cycle (the
         * LCD holds preview pixels, so the dirty-band diff is stale). */
        bool camera_exited = !camera_view && last_camera_view;
        /* Runtime display/LED switches (app_core_apply_settings writes them
         * under this same lock; the flags below are consumed here). */
        bool lcd_on = s.lcd_enabled;
        bool lcd_force = s.lcd_force_redraw || camera_exited;
        if (lcd_force) s.lcd_force_redraw = false;
        bool led_on = s.led_enabled;
        bool led_refresh = s.led_force_refresh;
        if (led_refresh) s.led_force_refresh = false;

        /* Steady-state LED ring: emotion palette with breath envelope unless
         * a dance keyframe holds an explicit RGB override. */
        if (!s.dance_active || !s.d_rgb_set) {
            uint32_t base = s.dec_listen_active ? LED_LISTEN_PALETTE
                                                : led_palette_for(s.emotion);
            uint8_t br = (strcmp(s.emotion, "surprised") == 0)
                             ? s.led_peak
                             : led_breath_brightness(now);
            uint8_t r8 = (uint8_t)((base >> 16) & 0xFF);
            uint8_t g8 = (uint8_t)((base >> 8) & 0xFF);
            uint8_t b8 = (uint8_t)(base & 0xFF);
            steady_px = led_rgb_to_565(led_scale_channel(r8, br),
                                       led_scale_channel(g8, br),
                                       led_scale_channel(b8, br));
            steady_led = true;
        }

        xSemaphoreGive(s_lock);

        /* --- side effects outside the avatar lock ---
         * Sleep and the LED master switch both suppress every LED output
         * (steady, dance RGB, listen). The clear path runs on dance-end and
         * is idempotent, so it stays live. */
        bool led_visible = !req.sleeping && led_on;
        if (was_sleeping && !req.sleeping) last_led_ms = 0;
        if (was_led_on && !led_on) leds_clear();   /* disable edge: dark ring */
        if (!was_led_on && led_on) last_led_ms = 0; /* re-enable: push next tick */
        was_led_on = led_on;
        if (led_refresh && led_visible) last_led_ms = 0;
        if (clear_led) leds_clear();
        else if (apply_led && led_visible) leds_set(led_r, led_g, led_b);
        if (led_visible && steady_led && !apply_led && !clear_led &&
            (last_led_ms == 0 ||
             (uint32_t)(now - last_led_ms) >= LED_STEADY_PERIOD_MS)) {
            leds_push_steady(steady_px);
            last_led_ms = now;
        }
        was_sleeping = req.sleeping;
        if (dance_head) app_head_set_dance_pose(true, dance_pan, dance_tilt);
        else if (dance_ended) app_head_set_dance_pose(false, 0.0f, 0.0f);
        bool important = !have_last || important_differs(&req, &last);
        bool animation_due = !req.sleeping && (uint32_t)(now - last_render_ms) >= AVATAR_RENDER_PERIOD_MS;
        /* lcd_force = the lcd_enabled re-enable edge: redraw the whole face
         * once (the LCD held stale pixels, so the per-band diff is stale). */
        if ((important || animation_due || lcd_force) && lcd_on) {
            if (!camera_view) {
                if (lcd_force) face_dirty_state_invalidate(ds);
                app_face_frame_t face = {
                    .emotion = req.emotion,
                    .palette = req.palette,
                    .geometry = req.geometry,
                    .decorator = req.decorator[0] ? req.decorator : NULL,
                    .bubble = req.has_bubble ? req.bubble : NULL,
                    .toast = req.has_toast ? req.toast : NULL,
                    .toast_level = req.has_toast ? req.toast_level : NULL,
                    .intent = req.intent,
                    .sleeping = req.sleeping,
                    .eye_closed = req.eye_closed,
                    .battery_percent = req.battery_percent,
                    .charging = req.usb_power,
                    .drift_x = req.drift_x,
                    .drift_y = req.drift_y,
                    .breath_px = req.breath_px,
                    .mouth_micro_y = req.mouth_micro_y,
                    .mouth_open = req.mouth_open,
                };
                if (s_frame != NULL) {
                    /* Camera just exited: the LCD holds camera preview
                     * pixels, so the diff against the last face frame is
                     * meaningless — force a full blit. */
                    if (last_camera_view) face_dirty_state_invalidate(ds);
                    app_face_render_frame(&face, s_frame, esp_timer_get_time());
                    /* Pairing passkey overlay (BLE numeric-compare). */
                    uint32_t pk = app_ble_passkey();
                    if (pk != 0 && !req.sleeping) {
                        face_canvas_t cv = {
                            .pixels = s_frame,
                            .width = FACE_CANVAS_W,
                            .height = FACE_CANVAS_H,
                        };
                        face_draw_passkey(&cv, (unsigned)pk);
                    }
                    /* Per-band diff against the previous frame's contents.
                     * `prev == NULL` (boot or failed shadow alloc) forces a
                     * full-frame blit. */
                    face_dirty_state_diff(ds, s_frame,
                                         face_dirty_state_needs_full(ds));

                    /* Copy the freshly rendered frame into the shadow
                     * reference so the next frame's diff compares against
                     * exactly what was pushed. */
                    if (ds->prev != NULL) {
                        memcpy(ds->prev, s_frame,
                               FACE_CANVAS_W * FACE_CANVAS_H * sizeof(uint16_t));
                    }

                    bool full = face_dirty_state_needs_full(ds);
                    esp_err_t err;
                    int64_t t0 = esp_timer_get_time();
                    if (full) {
                        err = bsp_display_blit(s_frame);
                    } else {
                        face_dirty_t spans;
                        face_dirty_state_spans(ds, &spans);
                        err = bsp_display_blit_bands(s_frame, spans.x0, spans.x1);
                    }
                    int64_t t1 = esp_timer_get_time();
                    face_dirty_state_commit(ds, err == ESP_OK);

                    /* Observability: bands + bytes pushed vs a full frame. */
                    int bands = 0, bytes = 0;
                    if (full) {
                        bands = FACE_DIRTY_BANDS;
                        bytes = FACE_DIRTY_CANVAS_W * FACE_DIRTY_CANVAS_H * 2;
                    } else {
                        bands = face_dirty_count(&ds->cur);
                        for (int b = 0; b < FACE_DIRTY_BANDS; ++b) {
                            if (ds->cur.x0[b] < ds->cur.x1[b]) {
                                bytes += (int)(ds->cur.x1[b] - ds->cur.x0[b]) *
                                        FACE_DIRTY_BAND_ROWS * 2;
                            }
                        }
                    }
                    if (s_blit_stats_lock != NULL) {
                        xSemaphoreTake(s_blit_stats_lock, portMAX_DELAY);
                        s_blit_stats.bands = bands;
                        s_blit_stats.bytes = bytes;
                        s_blit_stats.us = (int)(t1 - t0);
                        s_blit_stats.full = full;
                        xSemaphoreGive(s_blit_stats_lock);
                    }
                    if (stats_next_ms == 0 || (uint32_t)(now - stats_next_ms) >= 2000u) {
                        HW_LOGI("display",
                                "face blit: bands=%d/%d bytes=%d/%d us=%lld%s",
                                bands, FACE_DIRTY_BANDS, bytes,
                                FACE_DIRTY_CANVAS_W * FACE_DIRTY_CANVAS_H * 2,
                                (long long)(t1 - t0),
                                full ? " (full)" : "");
                        stats_next_ms = now;
                    }
                }
            }
            last = req;
            have_last = true;
            last_render_ms = now;
        }
        last_camera_view = camera_view;
    }
}

