#pragma once

#include <esp_err.h>
#include <stdbool.h>
#include <stdint.h>

#include "audio_queue.h"

#ifdef __cplusplus
extern "C" {
#endif

/// Initialise the audio service (asset table + playback task). Idempotent.
esp_err_t app_audio_init(void);

/// Request playback of a baked phrase. Queued; the playback task owns the
/// actual write. Returns ESP_OK once the request is accepted, not when
/// playback finishes. Priority is chosen per phrase by
/// `app_audio_priority_for_phrase()` (audio_priority.h): the barge-in SFX
/// (wake_chirp / pickup_chirp / startle_chirp / low_battery_chirp /
/// camera_mode_*_chirp) are IMPORTANT so they preempt a playing reply, and
/// baked TTS phrases plus the `__probe__` pseudo-phrase are NORMAL.
esp_err_t app_audio_play_phrase(const char *phrase, const char *locale);

/// Same as `app_audio_play_phrase` with an explicit preemption rank.
/// A strictly higher rank than the in-flight slot preempts it at the next
/// chunk boundary (8 ms fade). Returns ESP_ERR_NO_MEM when the slot is
/// dropped because the queue is full (Rust `DispatchError::QueueFull`).
esp_err_t app_audio_play_phrase_priority(const char *phrase, const char *locale,
                                         app_audio_priority_t priority);

/// Set output volume (0-100), mapped through esp_codec_dev.
esp_err_t app_audio_set_volume_pct(int percent);

/// Mute / unmute output.
esp_err_t app_audio_set_muted(bool muted);

/// Stop the current playback (fade out at next chunk boundary).
esp_err_t app_audio_stop(void);

/// Read-only playback metrics for the four-layer acceptance test.
typedef struct {
    uint32_t samples_written;     ///< Total PCM16 samples written since boot.
    uint32_t codec_write_failures;///< esp_codec_dev_write non-OK returns.
    uint32_t cancel_count;        ///< Playback sessions cancelled.
    uint32_t queue_depth_peak;    ///< Peak pending-playback queue depth.
    uint32_t last_play_ms;        ///< Duration of the last playback, ms.
    uint32_t probe_tone_plays;    ///< 1 kHz probe-tone sessions played.
} app_audio_metrics_t;

esp_err_t app_audio_get_metrics(app_audio_metrics_t *out);

/// Latest microphone RMS (linear 0..1, full-scale = 1.0), updated every
/// ~33 ms window. Returns 0.0 until the RX task is running.
float app_audio_mic_rms(void);

/// Latest TX-side lip-sync envelope while own speech is playing.
/// Returns true only while TX is active and fills *envelope (0..1).
bool app_audio_tx_lip_sync(float *envelope);

/// Sidecar listen capture: record `duration_ms` of 16 kHz mono s16 PCM
/// from the mic RX path (clamped to 30 s; 20 ms frames / 320 samples).
/// Returns ESP_ERR_INVALID_STATE if a capture is already in flight.
esp_err_t app_audio_capture_start(uint32_t duration_ms);

/// Poll the capture window. Returns true when complete and hands the
/// captured PCM buffer (heap_caps_malloc, `count` s16 samples) to the
/// caller, who frees it with heap_caps_free(). Returns false while still
/// capturing or when no capture is active.
bool app_audio_capture_poll(int16_t **out_samples, size_t *out_count);

/// Queue arbitrary s16 mono PCM for TX playback. Takes ownership of
/// `samples` (freed after playback/cancel or on error). Default priority is
/// NORMAL (mirrors Rust sidecar reply enqueue).
esp_err_t app_audio_play_pcm_owned(int16_t *samples, size_t count);

/// Same as `app_audio_play_pcm_owned` with an explicit preemption rank.
esp_err_t app_audio_play_pcm_owned_priority(int16_t *samples, size_t count,
                                            app_audio_priority_t priority);

/// True while own TX playback is active or within the 150 ms TX-gate tail.
/// Used by wake-word / debug consumers that must ignore our own speaker output.
bool app_audio_tx_gate_active(void);

/// Stream raw 16 kHz mic samples to a listener (called from the RX task;
/// callbacks must be short and must not block). Up to 4 listeners.
typedef void (*app_audio_frame_cb_t)(const int16_t *samples, size_t count, void *ctx);
esp_err_t app_audio_add_frame_listener(app_audio_frame_cb_t cb, void *ctx);

#ifdef __cplusplus
}
#endif
