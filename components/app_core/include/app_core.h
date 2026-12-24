#pragma once

#include "app_avatar.h"

#include <esp_err.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APP_EMOTION_HOLD_DEFAULT_MS 30000u
#define APP_LISTEN_DEFAULT_MS 3000u
#define APP_PAIR_DEFAULT_MS 30000u
#define APP_THINKING_DEFAULT_MS 15000u
#define APP_HEAD_OFFSET_LIMIT_DEG 30.0f

/// Apply persisted config to running subsystems. Idempotent.
esp_err_t app_core_init(void);

void app_core_set_net_state(bool connected, const char *ip);

bool app_core_valid_emotion(const char *v);
bool app_core_valid_decorator(const char *v);
bool app_core_valid_motion(const char *v);

/* Control-plane commands (mirror the Rust HTTP handlers). */
esp_err_t app_core_set_audio(int volume_pct, bool muted);
esp_err_t app_core_set_volume(int volume_pct);
esp_err_t app_core_set_muted(bool muted);
esp_err_t app_core_set_emotion(const char *emotion, uint32_t hold_ms);
esp_err_t app_core_look_at(float pan_deg, float tilt_deg, uint32_t hold_ms);
esp_err_t app_core_look_at_point(float x, float y, float z, uint32_t hold_ms);
esp_err_t app_core_face_target(float x, float y, uint32_t hold_ms);
esp_err_t app_core_set_mood(const char *mood);
esp_err_t app_core_set_palette(const char *palette);
esp_err_t app_core_set_geometry(const char *geometry);
esp_err_t app_core_set_head_offsets(float yaw_offset_deg, float tilt_offset_deg);
esp_err_t app_core_play_motion(const char *motion);
esp_err_t app_core_play_dance(const app_dance_kf_t *frames, size_t count);
esp_err_t app_core_play_dance_json(const char *body);
esp_err_t app_core_apply_settings(void);
esp_err_t app_core_sleep(void);
esp_err_t app_core_wake(void);
esp_err_t app_core_reset(void);
esp_err_t app_core_push_toast(const char *level, const char *message);
esp_err_t app_core_set_camera_mode(bool enabled);
esp_err_t app_core_listen(uint32_t duration_ms);
esp_err_t app_core_pair(uint32_t duration_ms);
esp_err_t app_core_enter_thinking(uint32_t hold_ms);
esp_err_t app_core_exit_thinking(void);
void app_core_set_last_reply(bool ok, const char *text);

/* Reminders (runtime-only scheduler; mirrors stackchan-firmware/src/reminders.rs). */
bool app_core_valid_phrase(const char *v);
esp_err_t app_core_reminder_add_phrase(uint32_t fire_in_secs, const char *phrase, uint32_t *out_id);
esp_err_t app_core_reminder_add_motion(uint32_t fire_in_secs, const char *motion, uint32_t *out_id);
bool app_core_reminder_cancel(uint32_t id);
char *app_core_reminders_json(void);

/* JSON body builders shared by HTTP routes and the MCP endpoint.
 * Caller frees the returned string. */
char *app_core_state_json(void);
char *app_core_health_json(void);
char *app_core_sensors_json(void);
char *app_core_sensor_history_json(void);
char *app_core_tasks_json(void);
char *app_core_events_json(void);
char *app_core_boot_mode_json(void);
char *app_core_hardware_status_json(void);
char *app_core_head_offsets_json(void);

#ifdef __cplusplus
}
#endif
