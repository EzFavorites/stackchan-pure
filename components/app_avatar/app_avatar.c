#include "avatar_internal.h"
#include "app_head.h"
#include "app_health.h"
#include "app_runtime.h"
#include "app_sensors.h"
#include "app_settings.h"
#include "bsp_cores3.h"
#include "face_dirty.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <esp_heap_caps.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/*
 * Avatar state machine + render task. Mirrors the Rust render-task modifier
 * stack (EmotionCycle -> StyleFromEmotion -> StyleFromMood -> Blink ->
 * Breath -> IdleDrift -> Soliloquy -> DecoratorFromEmotion -> DancePlayer
 * -> BubbleExpiry/DecoratorExpiry) without the modifier framework.
 *
 * The display renderer is a per-pixel software rasteriser: periodic redraws
 * are capped at ~8 fps; state changes (emotion/decorator/bubble/toast/sleep)
 * trigger an immediate frame.
 */

static const char *TAG = "app/avatar";


av_state_t s;
SemaphoreHandle_t s_lock;
static TaskHandle_t s_task;
uint16_t *s_frame;
uint16_t *s_prev_frame;
/* Per-band dirty tracking for the face blit. Owned here; the render task
 * reads/writes it (single writer), health reads the stats. */
face_dirty_state_t s_dirty;
app_avatar_blit_stats_t s_blit_stats;
SemaphoreHandle_t s_blit_stats_lock;

uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

bool due(uint32_t now, uint32_t deadline)
{
    return (int32_t)(now - deadline) >= 0;
}

void copy_str(char *dst, size_t cap, const char *src)
{
    if (src == NULL) src = "";
    strlcpy(dst, src, cap);
}

/* ------------------------------------------------------------------ */
/* Named motion presets (stackchan-core/src/motion.rs)                 */
/* ------------------------------------------------------------------ */
static const app_dance_kf_t k_motion_greet[] = {
    {.at_ms = 0,    .has_tilt = 1, .tilt_deg = 0.0f,   .has_emotion = 1, .emotion = "happy"},
    {.at_ms = 200,  .has_tilt = 1, .tilt_deg = -10.0f},
    {.at_ms = 800,  .has_tilt = 1, .tilt_deg = -10.0f},
    {.at_ms = 1100, .has_tilt = 1, .tilt_deg = 0.0f},
};

static const app_dance_kf_t k_motion_nod[] = {
    {.at_ms = 0,   .has_tilt = 1, .tilt_deg = 0.0f},
    {.at_ms = 180, .has_tilt = 1, .tilt_deg = 12.0f},
    {.at_ms = 360, .has_tilt = 1, .tilt_deg = 0.0f},
    {.at_ms = 540, .has_tilt = 1, .tilt_deg = 12.0f},
    {.at_ms = 720, .has_tilt = 1, .tilt_deg = 0.0f},
};

static const app_dance_kf_t k_motion_shake[] = {
    {.at_ms = 0,   .has_pan = 1, .pan_deg = 0.0f},
    {.at_ms = 150, .has_pan = 1, .pan_deg = 15.0f},
    {.at_ms = 300, .has_pan = 1, .pan_deg = -15.0f},
    {.at_ms = 450, .has_pan = 1, .pan_deg = 15.0f},
    {.at_ms = 600, .has_pan = 1, .pan_deg = -15.0f},
    {.at_ms = 800, .has_pan = 1, .pan_deg = 0.0f},
};

static const app_dance_kf_t k_motion_laugh[] = {
    {.at_ms = 0,   .has_tilt = 1, .tilt_deg = 0.0f, .has_emotion = 1, .emotion = "loved",
     .has_decorator = 1, .decorator = "heart"},
    {.at_ms = 150, .has_tilt = 1, .tilt_deg = 6.0f},
    {.at_ms = 300, .has_tilt = 1, .tilt_deg = -3.0f},
    {.at_ms = 450, .has_tilt = 1, .tilt_deg = 6.0f},
    {.at_ms = 600, .has_tilt = 1, .tilt_deg = -3.0f},
    {.at_ms = 850, .has_tilt = 1, .tilt_deg = 0.0f},
};

/* --- steady-state LED ring (stackchan-core/src/leds.rs::render_leds) --- */

/* The pure colour/brightness math lives in led_ring.c (host-testable);
 * app_avatar.c keeps only the FreeRTOS-backed push wrappers and the
 * state-dependent breath envelope. */

uint8_t led_breath_brightness(uint32_t now)
{
    return led_breath_channel(s.led_peak, now);
}

void leds_clear(void)
{
    uint16_t zeros[BSP_PY32_LED_COUNT] = {0};
    bsp_py32_set_leds(zeros, BSP_PY32_LED_COUNT);
}

/* Push a steady-state LED ring frame (uniform colour, breath-dimmed). */
void leds_push_steady(uint16_t px)
{
    uint16_t buf[BSP_PY32_LED_COUNT];
    for (int i = 0; i < BSP_PY32_LED_COUNT; ++i) buf[i] = px;
    bsp_py32_set_leds(buf, BSP_PY32_LED_COUNT);
}

void leds_set(uint8_t r, uint8_t g, uint8_t b)
{
    uint16_t px = led_rgb_to_565(r, g, b);
    uint16_t buf[BSP_PY32_LED_COUNT];
    for (int i = 0; i < BSP_PY32_LED_COUNT; ++i) buf[i] = px;
    bsp_py32_set_leds(buf, BSP_PY32_LED_COUNT);
}

void apply_flags_locked(void)
{
    app_settings_t cfg;
    if (app_settings_get(&cfg) == ESP_OK) {
        bool led_was = s.led_enabled;
        uint8_t peak_old = s.led_peak;
        s.soliloquy_enabled = cfg.soliloquy_enabled;
        s.battery_icon_enabled = cfg.battery_icon_enabled;
        s.toast_overlay_enabled = cfg.toast_overlay_enabled;
        s.led_enabled = cfg.led_enabled;
        /* peak = round(pct * 255 / 100); default 40 -> 102 (legacy
         * LED_BRIGHTNESS_PEAK). */
        s.led_peak = led_peak_from_percent((uint8_t)cfg.led_brightness);
        if (cfg.led_enabled && !led_was) {
            /* Re-enable: next avatar tick pushes the ring immediately. */
            s.led_force_refresh = true;
        }
        /* Config-change trace (quiet: only when the LED settings actually
         * moved). Lets a device operator confirm the runtime brightness /
         * master-switch values the ring is being driven from. */
        if (cfg.led_enabled != led_was || peak_old != s.led_peak) {
            ESP_LOGI(TAG, "led cfg: enabled=%d brightness=%d peak=%u",
                     (int)cfg.led_enabled, (int)cfg.led_brightness,
                     (unsigned)s.led_peak);
        }
    }
}

int av_rand_offset(uint32_t *rng, int max)
{
    if (max <= 0) return 0;
    uint32_t span = (uint32_t)(max * 2 + 1);
    uint32_t raw = face_xorshift32(rng) % span;
    return (int)raw - max;
}

uint32_t av_next_delay_ms(uint32_t *rng)
{
    const uint32_t span = 6000u - 2000u + 1u;
    return 2000u + (face_xorshift32(rng) % span);
}

uint32_t av_soliloquy_interval_ms(uint32_t *rng)
{
    const uint32_t span = 90000u - 30000u + 1u;
    return 30000u + (face_xorshift32(rng) % span);
}

bool emotion_invites_heart(const char *e)
{
    return strcmp(e, "happy") == 0 || strcmp(e, "loved") == 0 || strcmp(e, "hi") == 0;
}

bool emotion_admits_sweat(const char *e)
{
    return strcmp(e, "sad") == 0 || strcmp(e, "surprised") == 0 ||
           strcmp(e, "angry") == 0 || strcmp(e, "mad") == 0 ||
           strcmp(e, "confused") == 0;
}

app_avatar_attention_t attention_now(const av_state_t *st)
{
    if (st->perception.attention != APP_AVATAR_ATTENTION_NONE) {
        return st->perception.attention;
    }
    if (st->dec_thinking_active) return APP_AVATAR_ATTENTION_THINKING;
    if (st->dec_listen_active) return APP_AVATAR_ATTENTION_LISTENING;
    return APP_AVATAR_ATTENTION_NONE;
}

face_intent_t intent_to_face(app_avatar_intent_t intent)
{
    switch (intent) {
    case APP_AVATAR_INTENT_LISTENING: return FACE_INTENT_LISTENING;
    case APP_AVATAR_INTENT_STARTLED: return FACE_INTENT_STARTLED;
    case APP_AVATAR_INTENT_PETTED: return FACE_INTENT_PETTED;
    case APP_AVATAR_INTENT_PICKED_UP: return FACE_INTENT_PICKED_UP;
    case APP_AVATAR_INTENT_SHAKEN: return FACE_INTENT_SHAKEN;
    case APP_AVATAR_INTENT_TILTED: return FACE_INTENT_TILTED;
    case APP_AVATAR_INTENT_IDLE:
    default: return FACE_INTENT_IDLE;
    }
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */
void app_avatar_set_perception(const app_avatar_perception_t *perception)
{
    if (perception == NULL || s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.perception = *perception;
    xSemaphoreGive(s_lock);
}

esp_err_t app_avatar_init(void)
{
    if (s_lock != NULL) return ESP_OK;
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) return ESP_ERR_NO_MEM;
    s_blit_stats_lock = xSemaphoreCreateMutex();
    face_dirty_state_init(&s_dirty);

    if (s_frame == NULL) {
        s_frame = (uint16_t *)heap_caps_malloc(
            FACE_CANVAS_W * FACE_CANVAS_H * sizeof(uint16_t),
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_frame == NULL) {
            s_frame = (uint16_t *)heap_caps_malloc(
                FACE_CANVAS_W * FACE_CANVAS_H * sizeof(uint16_t), MALLOC_CAP_8BIT);
        }
        if (s_frame == NULL) return ESP_ERR_NO_MEM;
    }
    /* Shadow copy of the previous frame's canvas: the per-band diff
     * reference. SPIRAM-first like s_frame (heap, not internal DRAM
     * static). If it cannot be allocated the render task falls back to
     * full-frame blits (s_dirty.prev stays NULL). */
    s_prev_frame = (uint16_t *)heap_caps_malloc(
        FACE_CANVAS_W * FACE_CANVAS_H * sizeof(uint16_t),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_prev_frame == NULL) {
        s_prev_frame = (uint16_t *)heap_caps_malloc(
            FACE_CANVAS_W * FACE_CANVAS_H * sizeof(uint16_t), MALLOC_CAP_8BIT);
    }
    s_dirty.prev = s_prev_frame;
    s_dirty.have_frame = false;
    s_dirty.force_full = true; /* boot: the LCD holds whatever it held */
    app_face_reset();
    memset(&s, 0, sizeof(s));
    app_runtime_state_t rt;
    app_runtime_get(&rt);
    copy_str(s.palette, sizeof(s.palette), app_runtime_valid_palette(rt.palette) ? rt.palette : "default");
    copy_str(s.mood, sizeof(s.mood), app_runtime_valid_mood(rt.mood) ? rt.mood : "neutral");
    copy_str(s.geometry, sizeof(s.geometry),
             app_runtime_valid_face_geometry(rt.face_geometry) ? rt.face_geometry : "default");
    copy_str(s.emotion, sizeof(s.emotion), "neutral");
    s.cycle_index = 0;
    s.cycle_start = now_ms();
    s.blink_phase_start = now_ms();
    s.drift_rng = 0x12345678u;
    s.micro_rng = 0xCAFEF00Du;
    s.soliloquy_rng = 0xDEADBEEFu;
    face_microsaccade_init(&s.microsaccade, 0xA17E5ACCu);
    face_mouth_from_audio_init(&s.mouth_from_audio);
    apply_flags_locked();
    /* STAGED core split (re-evaluate once detect() is back near the
     * original's ~9.25 ms/chunk): the original Rust build put wake_word and
     * camera on core 1 under an embassy cooperative executor, so the two
     * heavy tasks could not starve each other. FreeRTOS is preemptive, so the
     * same pairing leaves the smaller task unscheduled. Split by measured
     * load instead: this task (avatar render + LCD blit) owns core 0, which
     * is light after the wake-word VAD gate (wake_word ~1 % + app_avatar
     * ~33 % + audio_dbg ~4 % = ~38 %), while core 1 hosts the camera
     * pipeline (camera p5 + dvp_task p23). Unpinned, it migrates onto core
     * 1 and the combined ~97 % load starves IDLE1 at boot. */
     /* Stack to PSRAM (fallback INTERNAL) so BLE's 56 KiB boot reserve holds:
      * the render task owns no flash write. */
    if (xTaskCreatePinnedToCoreWithCaps(avatar_task, "app_avatar", 6144, NULL, 4,
                                        &s_task, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (xTaskCreatePinnedToCoreWithCaps(avatar_task, "app_avatar", 6144, NULL, 4,
                                            &s_task, 0,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            /* No render task: the canvas + shadow are unusable. Free them so a
             * retry can reallocate, and drop the lock so init is idempotent. */
            heap_caps_free(s_frame);
            s_frame = NULL;
            if (s_prev_frame != NULL) {
                heap_caps_free(s_prev_frame);
                s_prev_frame = NULL;
            }
            s_dirty.prev = NULL;
            xSemaphoreGive(s_lock);
            vSemaphoreDelete(s_lock);
            s_lock = NULL;
            return ESP_FAIL;
        }
    }
    ESP_LOGI(TAG, "avatar task started (palette=%s mood=%s geometry=%s)",
             s.palette, s.mood, s.geometry);
    return ESP_OK;
}


void app_avatar_get_blit_stats(app_avatar_blit_stats_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (s_blit_stats_lock == NULL) return;
    xSemaphoreTake(s_blit_stats_lock, portMAX_DELAY);
    *out = s_blit_stats;
    xSemaphoreGive(s_blit_stats_lock);
}

void app_avatar_get(app_avatar_snapshot_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (s_lock == NULL) {
        copy_str(out->emotion, sizeof(out->emotion), "neutral");
        copy_str(out->mood, sizeof(out->mood), "neutral");
        copy_str(out->face_geometry, sizeof(out->face_geometry), "default");
        copy_str(out->palette, sizeof(out->palette), "default");
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    copy_str(out->emotion, sizeof(out->emotion), s.emotion);
    copy_str(out->mood, sizeof(out->mood), s.mood);
    copy_str(out->face_geometry, sizeof(out->face_geometry), s.geometry);
    copy_str(out->palette, sizeof(out->palette), s.palette);
    copy_str(out->decorator, sizeof(out->decorator), s.decorator);
    out->sleeping = s.sleeping;
    out->camera_mode = s.camera_mode;
    out->hold_active = s.hold_active;
    out->has_last_reply = s.reply_valid;
    out->last_reply_ok = s.reply_ok;
    out->last_reply_seq = s.reply_seq;
    copy_str(out->last_reply_text, sizeof(out->last_reply_text), s.reply_text);
    xSemaphoreGive(s_lock);
}

void app_avatar_set_emotion(const char *emotion, uint32_t hold_ms)
{
    if (s_lock == NULL || emotion == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.hold_active = hold_ms > 0;
    copy_str(s.hold_emotion, sizeof(s.hold_emotion), emotion);
    s.hold_until = now_ms() + hold_ms;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "emotion set '%s' hold=%ums", emotion, (unsigned)hold_ms);
}

void app_avatar_tap(void)
{
    if (s_lock == NULL) return;
    uint32_t now = now_ms();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s.hold_active && due(now, s.hold_until)) s.hold_active = false;
    const char *cur = s.hold_active ? s.hold_emotion : s.emotion;
    const char *next = "neutral";
    if (strcmp(cur, "neutral") == 0) next = "happy";
    else if (strcmp(cur, "happy") == 0) next = "sleepy";
    else if (strcmp(cur, "sleepy") == 0) next = "surprised";
    else if (strcmp(cur, "surprised") == 0) next = "sad";
    s.hold_active = true;
    copy_str(s.hold_emotion, sizeof(s.hold_emotion), next);
    s.hold_until = now + 30000u;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "tap -> emotion '%s' hold=30000ms", next);
}

void app_avatar_set_mood(const char *mood)
{
    if (s_lock == NULL || !app_runtime_valid_mood(mood)) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    copy_str(s.mood, sizeof(s.mood), mood);
    xSemaphoreGive(s_lock);
}

void app_avatar_set_palette(const char *palette)
{
    if (s_lock == NULL || !app_runtime_valid_palette(palette)) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    copy_str(s.palette, sizeof(s.palette), palette);
    xSemaphoreGive(s_lock);
}

void app_avatar_set_geometry(const char *geometry)
{
    if (s_lock == NULL || !app_runtime_valid_face_geometry(geometry)) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    copy_str(s.geometry, sizeof(s.geometry), geometry);
    xSemaphoreGive(s_lock);
}

void app_avatar_set_decorator(const char *name, uint32_t hold_ms)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (name == NULL || name[0] == '\0' || hold_ms == 0) {
        s.dec_explicit_active = false;
    } else {
        s.dec_explicit_active = true;
        copy_str(s.dec_explicit, sizeof(s.dec_explicit), name);
        s.dec_explicit_until = now_ms() + hold_ms;
    }
    xSemaphoreGive(s_lock);
}

void app_avatar_clear_decorator(void)
{
    app_avatar_set_decorator(NULL, 0);
}

void app_avatar_set_bubble(const char *text, uint32_t ttl_ms)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (text == NULL || text[0] == '\0' || ttl_ms == 0) {
        s.bubble_active = false;
    } else {
        s.bubble_active = true;
        copy_str(s.bubble, sizeof(s.bubble), text);
        s.bubble_until = now_ms() + ttl_ms;
    }
    xSemaphoreGive(s_lock);
}

void app_avatar_push_toast(const char *level, const char *message)
{
    if (s_lock == NULL) return;
    if (level == NULL) level = "info";
    if (message == NULL) message = "";
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.toast_active = true;
    copy_str(s.toast_level, sizeof(s.toast_level), level);
    copy_str(s.toast_msg, sizeof(s.toast_msg), message);
    s.toast_until = now_ms() + TOAST_TTL_MS;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "toast [%s] %s", level, message);
}

void app_avatar_set_sleeping(bool sleeping)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.sleeping = sleeping;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "sleep -> %s", sleeping ? "sleeping" : "awake");
}

bool app_avatar_is_sleeping(void)
{
    bool v = false;
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        v = s.sleeping;
        xSemaphoreGive(s_lock);
    }
    return v;
}

void app_avatar_set_camera_mode(bool enabled)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.camera_mode = enabled;
    xSemaphoreGive(s_lock);
}

bool app_avatar_camera_mode(void)
{
    bool v = false;
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        v = s.camera_mode;
        xSemaphoreGive(s_lock);
    }
    return v;
}

void app_avatar_force_redraw(void)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.lcd_force_redraw = true;
    xSemaphoreGive(s_lock);
}

void app_avatar_set_lcd_enabled(bool enabled)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool was = s.lcd_enabled;
    s.lcd_enabled = enabled;
    if (enabled && !was) s.lcd_force_redraw = true;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "lcd -> %s", enabled ? "on" : "off");
}

bool app_avatar_lcd_enabled(void)
{
    bool v = true;
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        v = s.lcd_enabled;
        xSemaphoreGive(s_lock);
    }
    return v;
}

void app_avatar_set_camera_follow(bool enabled)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.camera_follow_enabled = enabled;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "camera follow -> %s", enabled ? "on" : "off");
}

bool app_avatar_camera_follow(void)
{
    bool v = true;
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        v = s.camera_follow_enabled;
        xSemaphoreGive(s_lock);
    }
    return v;
}

bool app_avatar_is_awake(void)
{
    bool v = false;
    if (s_lock != NULL) {
        uint32_t now = now_ms();
        xSemaphoreTake(s_lock, portMAX_DELAY);
        /* Raw bot-initiated windows only, checked against their own TTL.
         * NOT attention_now(): the camera publishes TRACKING / POINT into
         * perception.attention on its own frames, and attention_now()
         * returns that first — so gating on it would make the camera stop
         * itself the instant it locks a face. Only the wake-word / bot
         * listen + thinking windows open the camera. */
        v = (s.dec_listen_active && (int32_t)(s.dec_listen_until - now) > 0) ||
            (s.dec_thinking_active && (int32_t)(s.dec_thinking_until - now) > 0);
        xSemaphoreGive(s_lock);
    }
    return v;
}

void app_avatar_start_listen(uint32_t duration_ms)
{
    if (s_lock == NULL) return;
    uint32_t now = now_ms();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.dec_listen_active = true;
    s.dec_listen_until = now + (duration_ms > 0 ? duration_ms : 3000);
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "listen window %ums", (unsigned)duration_ms);
}

void app_avatar_enter_pairing(uint32_t duration_ms)
{
    if (s_lock == NULL) return;
    uint32_t now = now_ms();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.dec_pairing_active = true;
    s.dec_pairing_until = now + (duration_ms > 0 ? duration_ms : 30000);
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "pairing window %ums", (unsigned)duration_ms);
}

bool app_avatar_pairing_active(void)
{
    bool v = false;
    if (s_lock != NULL) {
        uint32_t now = now_ms();
        xSemaphoreTake(s_lock, portMAX_DELAY);
        v = s.dec_pairing_active && (int32_t)(s.dec_pairing_until - now) > 0;
        xSemaphoreGive(s_lock);
    }
    return v;
}

void app_avatar_enter_thinking(uint32_t hold_ms)
{
    if (s_lock == NULL) return;
    uint32_t now = now_ms();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.dec_thinking_active = true;
    s.dec_thinking_until = now + (hold_ms > 0 ? hold_ms : 15000);
    xSemaphoreGive(s_lock);
}

void app_avatar_exit_thinking(void)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.dec_thinking_active = false;
    xSemaphoreGive(s_lock);
}

void app_avatar_reset_holds(void)
{
    if (s_lock == NULL) return;
    bool had_dance = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.hold_active = false;
    s.dec_explicit_active = false;
    s.dec_emotion_active = false;
    s.dec_thinking_active = false;
    s.dec_listen_active = false;
    s.dec_pairing_active = false;
    s.bubble_active = false;
    s.soliloquy_next = 0;
    s.cycle_index = 0;
    s.cycle_start = now_ms();
    if (s.dance_active) {
        had_dance = true;
        heap_caps_free(s.dance_frames);
        s.dance_frames = NULL;
        s.dance_next = 0;
        s.dance_active = false;
        s.d_pan_set = false;
        s.d_tilt_set = false;
        s.d_emo_set = false;
        s.d_dec_set = false;
        s.d_rgb_set = false;
    }
    xSemaphoreGive(s_lock);
    app_head_reset();
    if (had_dance) {
        app_head_set_dance_pose(false, 0.0f, 0.0f);
        leds_clear();
    }
    ESP_LOGI(TAG, "holds released");
}

void app_avatar_set_last_reply(bool ok, uint32_t seq, const char *text)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.reply_valid = true;
    s.reply_ok = ok;
    s.reply_seq = seq;
    copy_str(s.reply_text, sizeof(s.reply_text), text ? text : "");
    xSemaphoreGive(s_lock);
}

void app_avatar_reload_flags(void)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    apply_flags_locked();
    bool led_on = s.led_enabled;
    xSemaphoreGive(s_lock);
    /* Disabling the LED switch must extinguish the ring immediately
     * (the avatar task suppresses further pushes while it is off). */
    if (!led_on) leds_clear();
}

esp_err_t app_avatar_play_dance(const app_dance_kf_t *frames, size_t count)
{
    if (s_lock == NULL) return ESP_ERR_INVALID_STATE;
    if (frames == NULL || count == 0 || count > APP_DANCE_MAX_KEYFRAMES) return ESP_ERR_INVALID_ARG;
    /* Up to 1024 keyframes (~52 KiB) — allocate PSRAM-first so a large
     * script does not eat internal DRAM (mem budget is 56 KiB total).
     * Fall back to the plain heap allocator when PSRAM is unavailable or
     * full; the frame is freed with heap_caps_free below. */
    size_t bytes = count * sizeof(app_dance_kf_t);
    app_dance_kf_t *copy = (app_dance_kf_t *)heap_caps_malloc(
        bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (copy == NULL) {
        copy = (app_dance_kf_t *)heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
    }
    if (copy == NULL) return ESP_ERR_NO_MEM;
    memcpy(copy, frames, bytes);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    heap_caps_free(s.dance_frames);
    s.dance_frames = copy;
    s.dance_count = count;
    s.dance_next = 0;
    s.dance_active = true;
    s.dance_start = now_ms();
    s.d_pan_set = false;
    s.d_tilt_set = false;
    s.d_emo_set = false;
    s.d_dec_set = false;
    s.d_rgb_set = false;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "dance script loaded (%u keyframes)", (unsigned)count);
    return ESP_OK;
}

bool app_avatar_play_motion(const char *motion)
{
    if (motion == NULL) return false;
    if (strcmp(motion, "greet") == 0) {
        return app_avatar_play_dance(k_motion_greet, sizeof(k_motion_greet) / sizeof(k_motion_greet[0])) == ESP_OK;
    }
    if (strcmp(motion, "nod") == 0) {
        return app_avatar_play_dance(k_motion_nod, sizeof(k_motion_nod) / sizeof(k_motion_nod[0])) == ESP_OK;
    }
    if (strcmp(motion, "shake") == 0) {
        return app_avatar_play_dance(k_motion_shake, sizeof(k_motion_shake) / sizeof(k_motion_shake[0])) == ESP_OK;
    }
    if (strcmp(motion, "laugh") == 0) {
        return app_avatar_play_dance(k_motion_laugh, sizeof(k_motion_laugh) / sizeof(k_motion_laugh[0])) == ESP_OK;
    }
    return false;
}
