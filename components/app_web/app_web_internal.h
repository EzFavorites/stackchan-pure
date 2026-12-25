#pragma once

/* Internal contract between the app_web translation units (HTTP helpers,
 * state, control, system). Not installed for other components; app_mcp uses
 * only the public app_web.h / app_web_http.h surface. */

#include "app_web.h"
#include "app_web_http.h"

#include "app_audio.h"
#include "app_boot.h"
#include "app_camera.h"
#include "app_core.h"
#include "app_health.h"
#include "app_ota.h"
#include "app_sensors.h"
#include "app_settings.h"
#include "bsp_cores3.h"
#include "bsp_sd.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <esp_timer.h>
#include <esp_log.h>

#ifndef TAG
#define TAG "app/web"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern volatile bool s_net_connected;
extern char s_net_ip[20];
extern volatile bool s_web_ready;
extern volatile bool s_ota_in_flight;
extern volatile int s_ws_tasks;
#define WS_MAX_TASKS 3
/* SSE reconnects after this delay (matches the frontend BACKOFF_MIN_MS). */
#define SSE_RETRY_MS 1500

/* OTA in-flight flag: spinlock-protected check-then-set / clear, shared
 * between the OTA handler (app_web_system.c) and the control-plane guard
 * (app_web.c). Returns true when the slot was claimed, false if busy. */
bool web_ota_begin(void);
void web_ota_end(void);
bool web_ota_in_flight(void);

/* Read-only state routes (app_web_state.c). */
esp_err_t h_health(httpd_req_t *req);
esp_err_t h_state(httpd_req_t *req);
esp_err_t h_sensors(httpd_req_t *req);
esp_err_t h_sensor_history(httpd_req_t *req);
esp_err_t h_tasks(httpd_req_t *req);
esp_err_t h_events(httpd_req_t *req);
esp_err_t h_hardware_status(httpd_req_t *req);
esp_err_t h_boot_mode(httpd_req_t *req);
esp_err_t h_head_offsets_get(httpd_req_t *req);
esp_err_t h_state_stream(httpd_req_t *req);
esp_err_t h_state_ws(httpd_req_t *req);
esp_err_t h_audio_metrics(httpd_req_t *req);

/* Everyday control routes (app_web_control.c). */
esp_err_t h_volume(httpd_req_t *req);
esp_err_t h_mute(httpd_req_t *req);
esp_err_t h_speak(httpd_req_t *req);
esp_err_t h_emotion(httpd_req_t *req);
esp_err_t h_look_at(httpd_req_t *req);
esp_err_t h_look_at_point(httpd_req_t *req);
esp_err_t h_face_target(httpd_req_t *req);
esp_err_t h_mood(httpd_req_t *req);
esp_err_t h_palette(httpd_req_t *req);
esp_err_t h_face_geometry(httpd_req_t *req);
esp_err_t h_behavior(httpd_req_t *req);
esp_err_t h_motion(httpd_req_t *req);
esp_err_t h_dance(httpd_req_t *req);
esp_err_t h_reset(httpd_req_t *req);
esp_err_t h_listen(httpd_req_t *req);
esp_err_t h_pair(httpd_req_t *req);
esp_err_t h_sleep(httpd_req_t *req);
esp_err_t h_wake(httpd_req_t *req);
esp_err_t h_toast(httpd_req_t *req);
esp_err_t h_head_offsets_post(httpd_req_t *req);

/* System routes (app_web_system.c). */
esp_err_t h_settings(httpd_req_t *req);
esp_err_t h_settings_backup(httpd_req_t *req);
esp_err_t h_settings_put(httpd_req_t *req);
esp_err_t h_boot_mode_post(httpd_req_t *req);
esp_err_t h_crash_get(httpd_req_t *req);
esp_err_t h_crash_clear(httpd_req_t *req);
esp_err_t h_camera_mode(httpd_req_t *req);
esp_err_t h_camera_capture(httpd_req_t *req);
esp_err_t h_camera_snapshot(httpd_req_t *req);
esp_err_t h_restart(httpd_req_t *req);
esp_err_t h_factory_reset(httpd_req_t *req);
esp_err_t h_firmware_update(httpd_req_t *req);
