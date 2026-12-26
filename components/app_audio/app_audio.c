#include "app_audio.h"
#include "app_health.h"
#include "app_sensors.h"
#include "assets.h"
#include "audio_queue.h"
#include "audio_priority.h"
#include "bsp_cores3.h"

#include "esp_attr.h"
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <math.h>
#include <stdbool.h>
#include <string.h>

/*
 * Playback runs in its OWN task (review F3): esp_codec_dev_write is
 * blocking, so it must not live on the app_core dispatcher.
 *
 * Queue policy mirrors Rust `crates/stackchan-firmware/src/audio.rs`
 * (`Priority` + `AUDIO_TX_QUEUE` + `AUDIO_TX_PREEMPT`, see audio_queue.h):
 * a bounded FIFO of 4 slots, an incoming strictly higher rank preempts the
 * in-flight slot, and a Critical slot evicts the oldest non-Critical one
 * when the queue is full. The playback task owns the preemption/stop flags
 * and observes them at each chunk boundary, fading out over ~8 ms before
 * switching sources — never disabling the I2S channel (that would pop).
 *
 * `app_audio_stop()` bumps the stop epoch so the in-flight slot fades out
 * at its next chunk boundary and the queue is drained.
 */

static const char *TAG = "app/audio";

#define PLAY_CHUNK       240                 /* samples per write (one DMA frame) */
#define FADE_SAMPLES     192                 /* 8 ms @ 24 kHz */
#define PROBE_SAMPLES    12000               /* 0.5 s @ 24 kHz */
#define PROBE_PEAK       0.5f                /* -6 dBFS */

static audio_queue_t s_queue;
/* In-flight slot rank (Background = 0 while idle), guarded by s_lock. */
static uint8_t s_current_priority;
/* Set under s_lock when an incoming rank exceeds s_current_priority; read
 * by the playback task at each chunk boundary. */
static volatile bool s_preempt;
/* Stop epoch: app_audio_stop() bumps it, the in-flight slot compares. */
static volatile uint32_t s_stop_gen;
static TaskHandle_t s_play_task;
static SemaphoreHandle_t s_lock;

static app_audio_metrics_t s_metrics;
static int s_volume_pct = CONFIG_AUDIO_DEFAULT_VOLUME_PCT;
static bool s_muted;

/* Microphone RX / TX lip-sync state. 32-bit aligned volatile reads/writes
 * are atomic on the ESP32-S3; consumers only need latest-wins values. */
#define MIC_RMS_WINDOW_SAMPLES ((BSP_MIC_SAMPLE_RATE_HZ * 33) / 1000)
#define TX_GATE_TAIL_MS        150
#define FULL_SCALE_SQ           (32768.0f * 32768.0f)

static volatile bool s_tx_playing;
static volatile uint32_t s_tx_end_ms;
static volatile float s_mic_rms;
static volatile float s_tx_lip_envelope;
static volatile bool s_mic_ready;

/* Sidecar listen capture state (one window at a time). */
#define CAPTURE_DURATION_CAP_MS 30000u
#define CAPTURE_FRAME_SAMPLES   320u
typedef struct {
    int16_t *buf;
    size_t cap;
    size_t len;
    bool active;
    bool done;
} capture_state_t;
static capture_state_t s_capture;
static SemaphoreHandle_t s_capture_lock;

/* Raw mic frame listeners (wake-word, audio debug tee). */
#define AUDIO_FRAME_LISTENERS_MAX 4
typedef struct {
    app_audio_frame_cb_t cb;
    void *ctx;
} frame_listener_t;
static frame_listener_t s_listeners[AUDIO_FRAME_LISTENERS_MAX];
static SemaphoreHandle_t s_frame_lock;

static uint32_t audio_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* --- asset lookup ---------------------------------------------------- */
static const asset_entry_t *find_asset(const char *phrase, const char *locale)
{
    for (uint32_t i = 0; i < g_assets_len; ++i) {
        if (strcmp(g_assets[i].phrase, phrase) == 0 &&
            strcmp(g_assets[i].locale, locale) == 0) {
            return &g_assets[i];
        }
    }
    return NULL;
}

/* --- runtime-synthesised chirps (mirrors Rust stackchan-tts/baked.rs) -- */
/* Sine-cycle tables — 24 kHz mono i16, amplitude 8192 (≈ -12 dBFS). */
static const int16_t SINE_1KHZ[24] = {
    0, 2120, 4096, 5793, 7094, 7913, 8192, 7913, 7094, 5793, 4096, 2120,
    0, -2120, -4096, -5793, -7094, -7913, -8192, -7913, -7094, -5793, -4096, -2120,
};
static const int16_t SINE_2KHZ[12] = {
    0, 4096, 7094, 8192, 7094, 4096, 0, -4096, -7094, -8192, -7094, -4096,
};
static const int16_t SINE_4KHZ[6] = {0, 7094, 7094, 0, -7094, -7094};
static const int16_t SILENCE_12[12] = {0};

typedef struct {
    const int16_t *table;
    int len;
    int cycles;
} chirp_segment_t;

typedef struct {
    const char *phrase;
    chirp_segment_t segs[3];
    int nseg;
} chirp_def_t;

static const chirp_def_t k_chirps[] = {
    /* 100 ms of 1 kHz. Voice-wake confirmation. */
    {"wake_chirp", {{SINE_1KHZ, 24, 100}, {NULL, 0, 0}, {NULL, 0, 0}}, 1},
    /* 50 ms of 2 kHz then 100 ms of 4 kHz — upward sweep on pickup. */
    {"pickup_chirp", {{SINE_2KHZ, 12, 100}, {SINE_4KHZ, 6, 200}, {NULL, 0, 0}}, 2},
    /* 50 ms of 4 kHz — sharp single-tone startle. */
    {"startle_chirp", {{SINE_4KHZ, 6, 200}, {NULL, 0, 0}, {NULL, 0, 0}}, 1},
    /* 100 ms of 2 kHz, 80 ms silence, 100 ms of 2 kHz — two-pulse alert. */
    {"low_battery_chirp",
     {{SINE_2KHZ, 12, 200}, {SILENCE_12, 12, 160}, {SINE_2KHZ, 12, 200}}, 3},
    /* 50 ms of 1 kHz then 80 ms of 2 kHz — upward "doot-DEE." */
    {"camera_mode_entered_chirp",
     {{SINE_1KHZ, 24, 50}, {SINE_2KHZ, 12, 160}, {NULL, 0, 0}}, 2},
    /* 80 ms of 2 kHz then 50 ms of 1 kHz — downward "DEE-doot." */
    {"camera_mode_exited_chirp",
     {{SINE_2KHZ, 12, 160}, {SINE_1KHZ, 24, 50}, {NULL, 0, 0}}, 2},
};

static const chirp_def_t *find_chirp(const char *phrase)
{
    for (size_t i = 0; i < sizeof(k_chirps) / sizeof(k_chirps[0]); ++i) {
        if (strcmp(k_chirps[i].phrase, phrase) == 0) {
            return &k_chirps[i];
        }
    }
    return NULL;
}

static uint32_t chirp_samples(const chirp_def_t *c)
{
    uint32_t total = 0;
    for (int i = 0; i < c->nseg; ++i) {
        total += (uint32_t)(c->segs[i].len * c->segs[i].cycles);
    }
    return total;
}

/* Synthesise into `out`; returns sample count (0 if it doesn't fit). */
static uint32_t chirp_render(const chirp_def_t *c, int16_t *out, uint32_t cap)
{
    uint32_t total = chirp_samples(c);
    if (total > cap) {
        return 0;
    }
    uint32_t w = 0;
    for (int i = 0; i < c->nseg; ++i) {
        const chirp_segment_t *sg = &c->segs[i];
        for (int cyc = 0; cyc < sg->cycles; ++cyc) {
            memcpy(out + w, sg->table, (size_t)sg->len * sizeof(int16_t));
            w += (uint32_t)sg->len;
        }
    }
    return w;
}

/* --- write one PCM16 chunk through the BSP (PCM16 -> int32 high half) */
static esp_err_t write_chunk(const int16_t *src, size_t count)
{
    if (count > 0) {
        float sum_sq = 0.0f;
        for (size_t i = 0; i < count; ++i) {
            float v = (float)src[i];
            sum_sq += v * v;
        }
        float rms = sqrtf((sum_sq / (float)count) / FULL_SCALE_SQ);
        if (!isfinite(rms) || rms < 0.0f) rms = 0.0f;
        if (rms > 1.0f) rms = 1.0f;
        s_tx_lip_envelope = rms;
    }
    esp_err_t err = bsp_audio_play_pcm16(src, count);
    if (err == ESP_OK) {
        s_metrics.samples_written += count;
        app_health_beat(APP_CH_AUDIO_TX);
    } else {
        s_metrics.codec_write_failures++;
    }
    return err;
}

/* --- fade-out on cancellation ---------------------------------------- */
/* Ramp the last up-to-FADE_SAMPLES samples to zero so a cancelled playback
 * ends without a DC step (pop). Writes a copy; never mutates the asset. */
static void write_fade_tail(const int16_t *samples, uint32_t count, uint32_t from)
{
    uint32_t n = count - from;
    if (n > FADE_SAMPLES) {
        n = FADE_SAMPLES;
    }
    if (n == 0) {
        return;
    }
    int16_t tail[FADE_SAMPLES];
    for (uint32_t i = 0; i < n; ++i) {
        tail[i] = (int16_t)(samples[from + i] * (float)(n - i) / (float)n);
    }
    write_chunk(tail, n);
}

/* --- generic playback of an int16 sample stream ---------------------- */
static void play_stream(const int16_t *samples, uint32_t count, uint32_t my_stop_gen)
{
    int64_t t0 = esp_timer_get_time();
    uint32_t written = 0;
    s_tx_playing = true;
    while (written < count) {
        /* Cancellation is observed only at a chunk boundary (review F3).
         * If nothing has been written yet there is no discontinuity to
         * smooth, so skip the fade tail. Never touch the I2S channel. */
        if (s_stop_gen != my_stop_gen || s_preempt) {
            if (written > 0) {
                write_fade_tail(samples, count, written);
            }
            s_metrics.cancel_count++;
            if (s_stop_gen != my_stop_gen) {
                ESP_LOGI(TAG, "playback stopped at %u/%u (stop gen %u -> %u)",
                         written, count, my_stop_gen, s_stop_gen);
            } else {
                ESP_LOGI(TAG, "playback preempted at %u/%u (prio %u)",
                         written, count, (unsigned)s_current_priority);
            }
            break;
        }
        uint32_t chunk = count - written;
        if (chunk > PLAY_CHUNK) {
            chunk = PLAY_CHUNK;
        }
        esp_err_t err = write_chunk(samples + written, chunk);
        if (err != ESP_OK) {
            break;
        }
        written += chunk;
        app_health_beat(APP_CH_AUDIO);
        taskYIELD();
    }
    s_metrics.last_play_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    s_tx_playing = false;
    s_tx_end_ms = audio_now_ms() + TX_GATE_TAIL_MS;
}

/* --- 1 kHz probe tone, synthesised at runtime ------------------------ */
static void play_probe_tone(uint32_t my_stop_gen)
{
    /* 24 KiB synth tone; internal DRAM is scarce, keep it in PSRAM
     * (play_stream only reads it — no DMA descriptor requirement). */
    static int16_t tone[PROBE_SAMPLES] EXT_RAM_BSS_ATTR;
    static bool tone_ready = false;
    if (!tone_ready) {
        for (uint32_t i = 0; i < PROBE_SAMPLES; ++i) {
            float v = sinf(2.0f * 3.14159265f * 1000.0f * (float)i / BSP_AUDIO_SAMPLE_RATE_HZ);
            tone[i] = (int16_t)(v * PROBE_PEAK * 32767.0f);
        }
        tone_ready = true;
    }
    s_metrics.probe_tone_plays++;
    play_stream(tone, PROBE_SAMPLES, my_stop_gen);
}

/* Pop the next slot to play (highest rank, oldest-first on ties) and make
 * its rank the in-flight rank. Called by the playback task only. */
static bool pop_next_item(audio_queue_item_t *out, uint32_t *my_stop_gen)
{
    bool ok;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ok = audio_queue_pop(&s_queue, out);
    if (ok) {
        s_current_priority = (uint8_t)out->priority;
        s_preempt = false;
        *my_stop_gen = s_stop_gen;
    } else {
        s_current_priority = (uint8_t)APP_AUDIO_PRIORITY_BACKGROUND;
        s_preempt = false;
    }
    xSemaphoreGive(s_lock);
    return ok;
}

static void play_item(const audio_queue_item_t *item, uint32_t my_stop_gen)
{
    if (item->pcm != NULL) {
        ESP_LOGI(TAG, "playing sidecar PCM samples=%u (prio %u)",
                 (unsigned)item->pcm_count, (unsigned)item->priority);
        play_stream(item->pcm, (uint32_t)item->pcm_count, my_stop_gen);
        return;
    }
    if (item->phrase[0] == '\0') {
        return;
    }
    if (strcmp(item->phrase, "__probe__") == 0) {
        ESP_LOGI(TAG, "playing 1 kHz probe tone (prio %u)",
                 (unsigned)item->priority);
        play_probe_tone(my_stop_gen);
        return;
    }
    const asset_entry_t *a = find_asset(item->phrase, item->locale);
    if (a != NULL) {
        ESP_LOGI(TAG, "playing phrase='%s' locale='%s' samples=%u (prio %u)",
                 item->phrase, item->locale, a->count, (unsigned)item->priority);
        play_stream(a->samples, a->count, my_stop_gen);
        return;
    }
    const chirp_def_t *c = find_chirp(item->phrase);
    if (c == NULL) {
        ESP_LOGW(TAG, "no asset for phrase='%s' locale='%s'",
                 item->phrase, item->locale);
        return;
    }
    /* Chirps are locale-independent SFX. 16 KiB synth buffer lives in
     * PSRAM (played through the small internal chunk copies). */
    static int16_t chirp_buf[8192] EXT_RAM_BSS_ATTR;
    uint32_t n = chirp_render(c, chirp_buf, sizeof(chirp_buf) / sizeof(chirp_buf[0]));
    if (n == 0) {
        ESP_LOGW(TAG, "chirp '%s' too long for synth buffer", item->phrase);
        return;
    }
    ESP_LOGI(TAG, "playing chirp='%s' samples=%u (prio %u)",
             item->phrase, (unsigned)n, (unsigned)item->priority);
    play_stream(chirp_buf, n, my_stop_gen);
}

/* --- playback task --------------------------------------------------- */
static void playback_task(void *arg)
{
    (void)arg;
    for (;;) {
        /* Wait for a queued request (or a stop/preempt notification). */
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        /* Drain the queue: each slot plays until done, preempted, or
         * stopped. A preemption exits the current slot at its next chunk
         * boundary; the loop then promotes the highest-rank queued item. */
        for (;;) {
            audio_queue_item_t item;
            uint32_t my_stop_gen = 0;
            if (!pop_next_item(&item, &my_stop_gen)) {
                break;
            }
            play_item(&item, my_stop_gen);
            if (item.pcm != NULL) {
                heap_caps_free(item.pcm);
            }
        }
    }
}

/* --- microphone RX task: 16 kHz RMS every ~33 ms --------------------- */
static void audio_rx_task(void *arg)
{
    (void)arg;
    static int16_t buf[512];
    float sum_sq = 0.0f;
    uint32_t count = 0;
    uint32_t windows = 0;

    while (1) {
        app_health_beat(APP_CH_AUDIO);
        size_t n = 0;
        esp_err_t err = bsp_audio_mic_read(buf, sizeof(buf) / sizeof(buf[0]), &n);
        if (err != ESP_OK) {
            s_mic_rms = 0.0f;
            sum_sq = 0.0f;
            count = 0;
            app_sensors_set_audio_rms(0.0f);
            xSemaphoreTake(s_capture_lock, portMAX_DELAY);
            if (s_capture.active) {
                s_capture.active = false;
                s_capture.done = true;
            }
            xSemaphoreGive(s_capture_lock);
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        /* Sidecar capture consumes raw mic samples regardless of the TX RMS gate. */
        xSemaphoreTake(s_capture_lock, portMAX_DELAY);
        if (s_capture.active && s_capture.buf != NULL) {
            size_t room = s_capture.cap - s_capture.len;
            size_t take = n < room ? n : room;
            if (take > 0) {
                memcpy(s_capture.buf + s_capture.len, buf, take * sizeof(int16_t));
                s_capture.len += take;
            }
            if (s_capture.len >= s_capture.cap) {
                s_capture.active = false;
                s_capture.done = true;
            }
        }
        xSemaphoreGive(s_capture_lock);
        /* Fan out raw frames to registered listeners (wake-word / debug tee). */
        {
            frame_listener_t snap[AUDIO_FRAME_LISTENERS_MAX];
            xSemaphoreTake(s_frame_lock, portMAX_DELAY);
            memcpy(snap, s_listeners, sizeof(snap));
            xSemaphoreGive(s_frame_lock);
            for (int li = 0; li < AUDIO_FRAME_LISTENERS_MAX; ++li) {
                if (snap[li].cb != NULL) snap[li].cb(buf, n, snap[li].ctx);
            }
        }
        bool gated = s_tx_playing ||
                     (int32_t)(s_tx_end_ms - audio_now_ms()) > 0;
        if (gated) {
            /* TX gate: discard the speaker's own audio and publish silence. */
            sum_sq = 0.0f;
            count = 0;
            s_mic_rms = 0.0f;
            app_sensors_set_audio_rms(0.0f);
            continue;
        }
        for (size_t i = 0; i < n; ++i) {
            float v = (float)buf[i];
            sum_sq += v * v;
            count++;
            if (count >= MIC_RMS_WINDOW_SAMPLES) {
                float mean_sq = sum_sq / (float)count;
                float rms = sqrtf(mean_sq / FULL_SCALE_SQ);
                if (!isfinite(rms) || rms < 0.0f) rms = 0.0f;
                if (rms > 1.0f) rms = 1.0f;
                s_mic_rms = rms;
                app_sensors_set_audio_rms(rms);
                sum_sq = 0.0f;
                count = 0;
                if (++windows % 60u == 0u) {
                    ESP_LOGI(TAG, "audio: mic RMS %.3f (linear, full-scale = 1.0)",
                             (double)rms);
                }
            }
        }
    }
}

/* --- public API ------------------------------------------------------ */
esp_err_t app_audio_init(void)
{
    if (s_play_task != NULL) {
        return ESP_OK;
    }
    /* Create the mutexes one at a time and roll back on any failure: a
     * caller must be able to call app_audio_stop()/play_* safely even when
     * init failed (s_lock stays NULL, never a half-built set). */
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_capture_lock = xSemaphoreCreateMutex();
    if (s_capture_lock == NULL) {
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        return ESP_ERR_NO_MEM;
    }
    s_frame_lock = xSemaphoreCreateMutex();
    if (s_frame_lock == NULL) {
        vSemaphoreDelete(s_capture_lock);
        s_capture_lock = NULL;
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        return ESP_ERR_NO_MEM;
    }
    audio_queue_init(&s_queue);
    s_current_priority = (uint8_t)APP_AUDIO_PRIORITY_BACKGROUND;
    s_preempt = false;
    s_stop_gen = 0;
    BaseType_t rc = xTaskCreate(playback_task, "audio_play", 4096, NULL, 6, &s_play_task);
    if (rc != pdPASS) {
        s_play_task = NULL;
        vSemaphoreDelete(s_frame_lock);
        s_frame_lock = NULL;
        vSemaphoreDelete(s_capture_lock);
        s_capture_lock = NULL;
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        return ESP_FAIL;
    }
    esp_err_t mic_err = bsp_audio_mic_open(BSP_MIC_SAMPLE_RATE_HZ);
    if (mic_err == ESP_OK) {
        /* STAGED core split: audio_rx sits on core 1 with the camera
         * pipeline (camera p5 + dvp_task p23), where its ~5 % load leaves
         * IDLE1 a 16 % share. Core 0 is owned by wake_word + app_avatar, so
         * leaving audio_rx unpinned lets it migrate there and starve one of
         * them. Pinning it is the deterministic choice (opposite the
         * original's core-0 audio, but that was under a cooperative
         * executor; re-evaluate when detect() returns to ~9.25 ms). */
        if (xTaskCreatePinnedToCore(audio_rx_task, "audio_rx", 4096, NULL, 5,
                                    NULL, 1) != pdPASS) {
            ESP_LOGW(TAG, "mic RX task create failed; audio_rms stays 0");
        } else {
            s_mic_ready = true;
        }
    } else {
        ESP_LOGW(TAG, "mic open failed (%s); audio_rms stays 0", esp_err_to_name(mic_err));
    }
    ESP_LOGI(TAG, "playback task started; %u baked assets", g_assets_len);
    return ESP_OK;
}

/* Enqueue one slot under s_lock, raise the preempt flag per the Rust rule
 * (incoming rank strictly greater than the in-flight rank), and wake the
 * playback task. Returns false when the slot was dropped. Owned PCM of an
 * evicted slot is freed here; the caller keeps ownership of `item->pcm`
 * when this returns false. */
static bool enqueue_item(const audio_queue_item_t *item)
{
    audio_queue_item_t evicted;
    memset(&evicted, 0, sizeof(evicted));
    bool accepted;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    accepted = audio_queue_push(&s_queue, item, &evicted);
    if (accepted &&
        audio_queue_should_preempt(item->priority,
                                   (app_audio_priority_t)s_current_priority)) {
        s_preempt = true;
    }
    size_t depth = s_queue.len;
    xSemaphoreGive(s_lock);
    if (evicted.pcm != NULL) {
        heap_caps_free(evicted.pcm);
    }
    if (!accepted) {
        return false;
    }
    if (depth > s_metrics.queue_depth_peak) {
        s_metrics.queue_depth_peak = depth;
    }
    xTaskNotifyGive(s_play_task);
    return true;
}

static esp_err_t submit(const char *phrase, const char *locale,
                        app_audio_priority_t priority)
{
    if (s_play_task == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    audio_queue_item_t item;
    memset(&item, 0, sizeof(item));
    item.priority = priority;
    strlcpy(item.phrase, phrase, sizeof(item.phrase));
    strlcpy(item.locale, locale, sizeof(item.locale));
    return enqueue_item(&item) ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t app_audio_play_phrase_priority(const char *phrase, const char *locale,
                                         app_audio_priority_t priority)
{
    if (phrase == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    /* Validate against the asset table (or probe pseudo-phrase) up front so
     * HTTP can return 404 for unsupported combos instead of silently OK. */
    if (strcmp(phrase, "__probe__") != 0 && find_asset(phrase, locale) == NULL &&
        find_chirp(phrase) == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    return submit(phrase, locale ? locale : "en", priority);
}

esp_err_t app_audio_play_phrase(const char *phrase, const char *locale)
{
    /* Barge-in chirps get IMPORTANT so they preempt a normal reply that is
     * already playing; baked TTS phrases / the probe stay NORMAL. */
    return app_audio_play_phrase_priority(phrase, locale,
                                          app_audio_priority_for_phrase(phrase));
}

esp_err_t app_audio_set_volume_pct(int percent)
{
    s_volume_pct = percent;
    return bsp_audio_set_volume_pct(percent);
}

esp_err_t app_audio_set_muted(bool muted)
{
    s_muted = muted;
    return bsp_audio_set_muted(muted);
}

esp_err_t app_audio_stop(void)
{
    /* Guard the half-initialised case: s_lock is NULL while
     * app_audio_init() never finished (a NULL mutex must never be taken),
     * and nothing can be playing before the playback task exists. */
    if (s_lock == NULL) {
        ESP_LOGW(TAG, "stop requested before audio init; ignoring");
        return ESP_ERR_INVALID_STATE;
    }
    /* Bump the stop epoch so the in-flight slot sees it at its next chunk
     * boundary and fades out; drop everything still queued. Never touch
     * the I2S channel itself. */
    audio_queue_item_t dropped[AUDIO_QUEUE_CAPACITY];
    size_t n;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_stop_gen++;
    s_preempt = false;
    n = audio_queue_drain(&s_queue, dropped, AUDIO_QUEUE_CAPACITY);
    uint32_t gen = s_stop_gen;
    xSemaphoreGive(s_lock);
    for (size_t i = 0; i < n; ++i) {
        if (dropped[i].pcm != NULL) {
            heap_caps_free(dropped[i].pcm);
        }
    }
    ESP_LOGI(TAG, "stop requested (gen -> %u, dropped %u queued)",
             (unsigned)gen, (unsigned)n);
    return ESP_OK;
}

esp_err_t app_audio_get_metrics(app_audio_metrics_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = s_metrics;
    return ESP_OK;
}

float app_audio_mic_rms(void)
{
    return s_mic_rms;
}

bool app_audio_tx_lip_sync(float *envelope)
{
    if (!s_tx_playing) return false;
    if (envelope != NULL) *envelope = s_tx_lip_envelope;
    return true;
}

esp_err_t app_audio_capture_start(uint32_t duration_ms)
{
    if (!s_mic_ready || s_capture_lock == NULL) return ESP_ERR_INVALID_STATE;
    if (duration_ms == 0) duration_ms = 20;
    if (duration_ms > CAPTURE_DURATION_CAP_MS) duration_ms = CAPTURE_DURATION_CAP_MS;
    uint32_t frames = duration_ms / 20u;
    if (frames == 0) frames = 1;
    size_t cap = (size_t)frames * CAPTURE_FRAME_SAMPLES;
    int16_t *buf = (int16_t *)heap_caps_malloc(cap * sizeof(int16_t),
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = (int16_t *)heap_caps_malloc(cap * sizeof(int16_t), MALLOC_CAP_8BIT);
    }
    if (buf == NULL) return ESP_ERR_NO_MEM;

    xSemaphoreTake(s_capture_lock, portMAX_DELAY);
    if (s_capture.buf != NULL) {
        /* A capture window is already in flight. Freeing s_capture.buf here
         * would swap the active buffer out from under the earlier waiter:
         * its app_audio_capture_poll() would never see its own samples (or
         * would collect a mix of two windows). Report busy and leave the
         * running capture untouched; the caller treats non-OK as a failed
         * capture. */
        xSemaphoreGive(s_capture_lock);
        heap_caps_free(buf);
        ESP_LOGW(TAG, "capture already in progress; request rejected");
        return ESP_ERR_INVALID_STATE;
    }
    s_capture.buf = buf;
    s_capture.cap = cap;
    s_capture.len = 0;
    s_capture.done = false;
    s_capture.active = true;
    xSemaphoreGive(s_capture_lock);
    ESP_LOGI(TAG, "capture started: %ums (%u samples)", (unsigned)duration_ms, (unsigned)cap);
    return ESP_OK;
}

bool app_audio_capture_poll(int16_t **out_samples, size_t *out_count)
{
    if (s_capture_lock == NULL || out_samples == NULL || out_count == NULL) return false;
    xSemaphoreTake(s_capture_lock, portMAX_DELAY);
    bool ready = s_capture.done && s_capture.buf != NULL;
    if (ready) {
        *out_samples = s_capture.buf;
        *out_count = s_capture.len;
        s_capture.buf = NULL;
        s_capture.cap = 0;
        s_capture.len = 0;
        s_capture.active = false;
        s_capture.done = false;
    }
    xSemaphoreGive(s_capture_lock);
    return ready;
}

esp_err_t app_audio_play_pcm_owned_priority(int16_t *samples, size_t count,
                                            app_audio_priority_t priority)
{
    if (samples == NULL || count == 0 || s_play_task == NULL) {
        if (samples != NULL) heap_caps_free(samples);
        return ESP_ERR_INVALID_STATE;
    }
    audio_queue_item_t item;
    memset(&item, 0, sizeof(item));
    item.priority = priority;
    item.pcm = samples;
    item.pcm_count = count;
    if (!enqueue_item(&item)) {
        heap_caps_free(samples);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t app_audio_play_pcm_owned(int16_t *samples, size_t count)
{
    return app_audio_play_pcm_owned_priority(samples, count,
                                             APP_AUDIO_PRIORITY_NORMAL);
}

bool app_audio_tx_gate_active(void)
{
    if (s_tx_playing) return true;
    return (int32_t)(s_tx_end_ms - audio_now_ms()) > 0;
}

esp_err_t app_audio_add_frame_listener(app_audio_frame_cb_t cb, void *ctx)
{
    if (cb == NULL) return ESP_ERR_INVALID_ARG;
    /* Distinguish "audio not initialised" (INVALID_STATE) from a bad arg so
     * callers can skip cleanly when the audio RX path is absent (e.g. a
     * failed app_audio_init leaves s_frame_lock NULL). */
    if (s_frame_lock == NULL) return ESP_ERR_INVALID_STATE;
    esp_err_t err = ESP_ERR_NO_MEM;
    xSemaphoreTake(s_frame_lock, portMAX_DELAY);
    for (int i = 0; i < AUDIO_FRAME_LISTENERS_MAX; ++i) {
        if (s_listeners[i].cb == NULL) {
            s_listeners[i].cb = cb;
            s_listeners[i].ctx = ctx;
            err = ESP_OK;
            break;
        }
    }
    xSemaphoreGive(s_frame_lock);
    return err;
}
