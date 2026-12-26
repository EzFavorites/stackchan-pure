/*
 * ESP-SR WakeNet wake word (C port of crates/stackchan-firmware/src/wake_word.rs).
 *
 * Upstream references (the Rust wake-word chain never ran; this is ported
 * from xiaozhi-esp32's EspWakeWord, which is the same shape the official
 * m5stack/StackChan firmware builds):
 *
 *   - model registry:   esp_srmodel_init("model") + esp_srmodel_filter()
 *                       (esp-sr src/model_path.c, mmap path)
 *   - detector:         esp_wn_handle_from_name() -> create(DET_MODE_90)
 *                       -> get_samp_chunksize() -> detect()
 *   - framing:          wake_framer_t (wake_framer.h) — accumulate the
 *                       320-sample/20 ms mic frames into 512-sample/32 ms
 *                       WakeNet chunks; the vendor FFT path behind
 *                       detect() requires 16-byte alignment.
 *
 * The RX callback only copies frames into a bounded ring; the detector runs
 * on the wake task, as in xiaozhi (its WakeWord::Feed runs on the audio
 * engine task, not the codec RX task). Keeping the ~1-3 ms per-chunk
 * wn9 detect off the codec RX task avoids starving the blocking
 * esp_codec_dev_read() that the callback's producer is feeding.
 *
 * Gating ("listen only while silent") mirrors the Rust task: skip detection
 * while our own clip plays through the speaker (plus a 150 ms tail the mic
 * still picks up) and while sleep mode is active. `framer.reset()` on a
 * gate drops any partial chunk so pre/post-gate audio is never stitched.
 *
 * The gate is pause-only, not a permanent disable: `s_wake.running` is never
 * cleared, the wake task keeps polling, and `app_core_wake()` (POST /wake)
 * clears the avatar's sleeping flag so detection resumes immediately after
 * the next frame. A sleep session therefore only suppresses detection for
 * its duration — it does not leave the wake word dead until reboot.
 *
 * A detection fires the same operator path a `POST /listen` uses
 * (app_core_listen(POST_WAKE_CAPTURE_MS)), so wake word and manual listen
 * converge on one capture + sidecar pipeline.
 */

#include "app_wake_word.h"

#include "esp_attr.h"
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_wn_iface.h>   /* esp_wn_iface_t, wakenet_state_t, det_mode_t */
#include <esp_wn_models.h>  /* esp_wn_handle_from_name, ESP_WN_PREFIX */
#include <model_path.h>     /* srmodel_list_t, esp_srmodel_init/_filter/_exists */
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#include <freertos/task.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_audio.h"
#include "app_avatar.h"
#include "app_core.h"
#include "app_settings.h"
#include "wake_framer.h"

#define TAG "wake_word"

/* Model registry partition label (xiaozhi uses "model"). */
#define SRMODEL_PARTITION "model"

/* Mic frame the audio RX task delivers (16 kHz mono, 20 ms). */
#define WAKE_FRAME_SAMPLES 320
/* Frames held before the oldest are dropped; bounds the ring at ~5 KiB. */
#define WAKE_RING_FRAMES 8

/* Listen window opened after a wake fire (Rust POST_WAKE_CAPTURE_MS). */
#define POST_WAKE_CAPTURE_MS 4000u
/* Cooldown: capture + 1 s so a real utterance doesn't re-fire mid-window. */
#define POST_WAKE_COOLDOWN_MS (POST_WAKE_CAPTURE_MS + 1000u)

/* Default model when behavior.wake_word_model is empty. */
#define DEFAULT_WAKE_MODEL "wn9_hiesp"

/* Poll period of the wake task: one drain per 10 ms keeps detection within
 * half a frame period of real time without burning CPU. */
#define WAKE_POLL_MS 10u

/* VAD threshold (linear RMS, 0..1) on the same mic stream detect() consumes.
 * wn9 detect() costs ~12 ms per 512-sample chunk at 240 MHz (the 25.3 ms
 * figure was integer-ms quantization of a true ~18.5 ms at 160 MHz; raising
 * the CPU to 240 MHz brings it in line with stackchan-kai). Run every 32 ms
 * it burns ~38 % of one core in silence. app_audio_mic_rms() is the most
 * recent 528-sample block RMS (~33 ms, refreshed by the audio RX task), not
 * a sliding window. Measured room noise floor is ~0.001, so 0.005 keeps a
 * 5x noise margin while still catching soft speech onset. A 1-chunk lag drops
 * only a run of >=2 silent chunks, so a word's onset is never lost. */
#define WAKE_VAD_RMS_MIN 0.005f

/* Default model when behavior.wake_word_model is empty. */
typedef struct {
    const esp_wn_iface_t *iface;
    model_iface_data_t *model;
    wake_framer_t framer;
    int16_t ring_buf[WAKE_RING_FRAMES * WAKE_FRAME_SAMPLES];
    wake_ring_t ring;
    bool running;
    bool detected;
    uint32_t next_fire_ms;
    uint32_t channel_verified;
    uint32_t gated;
    uint32_t detect_chunks;
    uint64_t detect_us;
} wake_state_t;

static wake_state_t s_wake EXT_RAM_BSS_ATTR = {0};
/* Spinlock for the mic ring. It must live in internal DRAM — an
 * EXT_RAM_BSS_ATTR struct that embeds a portMUX_TYPE puts the spinlock in
 * PSRAM, and entering the critical section there trips the interrupt WDT
 * (spinlock_acquire spins on an external-bus read). Keep it file-scope in
 * normal .bss and out of s_wake. */
static portMUX_TYPE s_ring_lock = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t s_task;

static uint32_t s_silent_runs;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* Runs on the audio RX task (must stay short / non-blocking). */
static void on_frame(const int16_t *samples, size_t count, void *ctx)
{
    wake_state_t *w = (wake_state_t *)ctx;
    if (w == NULL || !w->running) return;

    /* Gate: skip detection while our own clip plays (plus the tail the mic
     * still picks up) and while sleeping. Pause-only — see the file-top
     * comment; `running` stays true so `/wake` resumes detection. The ring
     * is flushed and the framer resets, so pre/post-gate audio is never
     * stitched. */
    if (app_audio_tx_gate_active() || app_avatar_is_sleeping()) {
        w->gated++;
        taskENTER_CRITICAL(&s_ring_lock);
        w->ring.len = 0;
        taskEXIT_CRITICAL(&s_ring_lock);
        wake_framer_reset(&w->framer);
        return;
    }

    taskENTER_CRITICAL(&s_ring_lock);
    wake_ring_push(&w->ring, samples, count);
    taskEXIT_CRITICAL(&s_ring_lock);
}

static void on_chunk(int16_t *chunk, void *ctx)
{
    wake_state_t *w = (wake_state_t *)ctx;
    /* WAKE/CAMERA 2选1 (owner): while the bot is awake (a wake word opened
     * a listen window, or the bot is thinking) the camera-follow pipeline
     * owns core 1 and detect() is paused. `running` stays true so detection
     * resumes the moment the window closes; the framer keeps producing
     * chunks but they are dropped here, so no stale audio is ever stitched.
     * The VAD gate below stays: at idle (camera off) detect() still runs at
     * full rate during real speech and only skips sustained silence. */
    if (app_avatar_is_awake()) {
        s_silent_runs = 0;
        return;
    }
    /* VAD gate: skip detect() on sustained silence. wn9 detect() costs
     * ~12 ms per 512-sample chunk at 240 MHz; running it 31.25x/s in silence
     * burns ~38 % of one core and keeps IDLE starved at boot. RMS is the
     * latest 528-sample block from the audio RX task (≈ aligned to this
     * chunk, ~1 ms skew), so it tracks a chunk's level closely. A 1-chunk lag
     * keeps the opening chunk of a real wake word: only a run of >=2 silent
     * chunks is dropped, so a word starting from silence still reaches the
     * model. */
    if (app_audio_mic_rms() < WAKE_VAD_RMS_MIN) {
        if (++s_silent_runs < 2) {
            /* First silent chunk: still detect so the word's onset is seen. */
        } else {
            return;
        }
    } else {
        s_silent_runs = 0;
    }
    /* µs, not ms: now_ms() would quantise a ~25 ms detect to ±1 ms. */
    int64_t t0 = esp_timer_get_time();
    wakenet_state_t r = w->iface->detect(w->model, chunk);
    w->detect_us += esp_timer_get_time() - t0;
    w->detect_chunks++;
    if (r == WAKENET_CHANNEL_VERIFIED) {
        w->channel_verified++;
    } else if (r == WAKENET_DETECTED) {
        w->detected = true;
        ESP_LOGI(TAG, "DETECTED (verified=%u)", w->channel_verified);
    }
    /* Throttled perf line, one per 100 detected chunks (~3 s): reports
     * detect cost so a stalled or slow detector is visible (mirrors the
     * Rust wake_word.rs `wake-word: consuming` probe). Cumulative
     * counters reset here; the fields stay so a debugger can read them. */
    if (w->detect_chunks >= 100u) {
        ESP_LOGI(TAG,
                 "wake perf chunks=%u avg_us=%u total_us=%u",
                 (unsigned)w->detect_chunks,
                 (unsigned)(w->detect_us / w->detect_chunks),
                 (unsigned)w->detect_us);
        w->detect_chunks = 0;
        w->detect_us = 0;
    }
}

static void drain_ring(wake_state_t *w)
{
    /* One 512-sample chunk (32 ms) of scratch, not the whole ring: the
     * wake task stack is 4096 B and a 2560-sample scratch (5 KiB) would
     * overflow it. The ring holds at most WAKE_RING_FRAMES (8) frames, so
     * at most 5120 samples; loop here instead of one big buffer, draining
     * under the lock in ≤512-sample slices. */
    int16_t scratch[WAKE_CHUNK_SAMPLES];
    for (;;) {
        taskENTER_CRITICAL(&s_ring_lock);
        size_t n = wake_ring_drain(&w->ring, scratch,
                                   sizeof(scratch) / sizeof(int16_t));
        taskEXIT_CRITICAL(&s_ring_lock);
        if (n == 0) return;
        wake_framer_push(&w->framer, scratch, n, on_chunk, w);
    }
}

static void wake_task(void *arg)
{
    wake_state_t *w = (wake_state_t *)arg;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(WAKE_POLL_MS));
        if (!w->running) continue;
        drain_ring(w);
        if (!w->detected) continue;

        uint32_t now = now_ms();
        if ((int32_t)(now - w->next_fire_ms) < 0) {
            continue;   /* Still inside the previous capture window. */
        }
        w->detected = false;
        w->next_fire_ms = now + POST_WAKE_COOLDOWN_MS;
        ESP_LOGI(TAG, "fired; requesting %u ms listen window",
                 (unsigned)POST_WAKE_CAPTURE_MS);
        app_core_listen(POST_WAKE_CAPTURE_MS);
    }
}

static esp_err_t setup_detector(const char *model_name, wake_state_t *w)
{
    srmodel_list_t *models = esp_srmodel_init(SRMODEL_PARTITION);
    if (models == NULL || models->num <= 0) {
        ESP_LOGE(TAG, "no srmodels registry in '%s' partition", SRMODEL_PARTITION);
        return ESP_FAIL;
    }
    char *name = esp_srmodel_filter(models, ESP_WN_PREFIX, NULL);
    if (name == NULL) {
        ESP_LOGE(TAG, "no WakeNet model found");
        return ESP_FAIL;
    }
    /* Prefer the configured model when present in the registry. */
    if (model_name != NULL && model_name[0] != '\0' &&
        esp_srmodel_exists(models, (char *)model_name) >= 0) {
        name = (char *)model_name;
    }
    w->iface = esp_wn_handle_from_name(name);
    if (w->iface == NULL) {
        ESP_LOGE(TAG, "no WakeNet interface for '%s'", name);
        return ESP_FAIL;
    }
    w->model = w->iface->create(name, DET_MODE_90);
    if (w->model == NULL) {
        ESP_LOGE(TAG, "WakeNet create failed for '%s'", name);
        return ESP_FAIL;
    }
    int chunk = w->iface->get_samp_chunksize(w->model);
    int freq = w->iface->get_samp_rate(w->model);
    if (chunk != WAKE_CHUNK_SAMPLES) {
        ESP_LOGE(TAG, "model chunk %d != framer %d; idle", chunk,
                 WAKE_CHUNK_SAMPLES);
        w->iface->destroy(w->model);
        w->model = NULL;
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "wakenet ready (model=%s, freq=%d, chunk=%d)", name, freq,
             chunk);
    return ESP_OK;
}

esp_err_t app_wake_word_init(void)
{
    app_settings_t cfg;
    if (app_settings_get(&cfg) != ESP_OK) {
        ESP_LOGW(TAG, "settings unavailable; wake word disabled");
        return ESP_OK;
    }
    if (!cfg.wake_word_enabled) {
        ESP_LOGI(TAG, "disabled (wake_word_enabled=false); idle");
        return ESP_OK;
    }
    const char *model = cfg.wake_word_model[0] ? cfg.wake_word_model
                                               : DEFAULT_WAKE_MODEL;
    if (setup_detector(model, &s_wake) != ESP_OK) {
        ESP_LOGE(TAG, "wake-word setup failed; idle");
        return ESP_OK;
    }
    wake_ring_init(&s_wake.ring, s_wake.ring_buf,
                   sizeof(s_wake.ring_buf) / sizeof(int16_t));
    /* WAKE/CAMERA 2选1 (owner): wake and camera are mutually exclusive and
     * both live on core 1. At idle the camera is stopped and wake_word owns
     * core 1 (wake_word ~59 %); when the bot is woken the camera-follow
     * pipeline takes over core 1 (camera + dvp_task ~91 %) and detect() is
     * paused by the on_chunk awake gate, so the two never coexist on core 1.
     * Core 0 then only carries app_avatar (~36 %) + sensors (~3 %). */
    if (xTaskCreatePinnedToCore(wake_task, "wake_word", 4096, &s_wake, 4,
                                &s_task, 1) != pdPASS) {
        ESP_LOGW(TAG, "task create failed; idle");
        return ESP_OK;
    }
    esp_err_t err = app_audio_add_frame_listener(on_frame, &s_wake);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "frame listener add failed (%d); idle", (int)err);
        return ESP_OK;
    }
    s_wake.running = true;
    ESP_LOGI(TAG, "running (model=%s, listen=%ums)", model,
             (unsigned)POST_WAKE_CAPTURE_MS);
    return ESP_OK;
}
