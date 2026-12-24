#pragma once

#include "bsp_cores3.h"

#include <esp_err.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Init the BM8563 and emit the boot wall-clock log lines (RTC, UTC and
/// configured timezone). Call after app_settings_init().
esp_err_t app_time_init(void);

/// Spawn the SNTP + RTC sync task.
esp_err_t app_time_start(void);

/// Notify the time task of Wi-Fi link transitions (called from the WiFi
/// event context; the task re-syncs on every link-up).
void app_time_notify_link(bool up);

/// Re-read time.sntp_servers / time.tz after PUT /settings.
void app_time_on_settings_changed(void);

/// Port of stackchan_net::tz_offset_minutes. Returns 0 for UTC; returns
/// INT_MIN when the label is unknown (callers fall back to UTC + warn).
int app_time_tz_offset_minutes(const char *tz);

/// Format as "YYYY-MM-DD HH:MM:SS" into a 20-byte buffer.
void app_time_format(const bsp_datetime_t *dt, char out[20]);

/// Apply a signed minutes-from-UTC offset with calendar rollover.
void app_time_apply_offset(const bsp_datetime_t *utc, int offset_minutes,
                           bsp_datetime_t *out);

/// Current UTC from the system clock (synced by SNTP) or the RTC.
bool app_time_now_utc(bsp_datetime_t *out);

/// Current local time using the configured timezone.
bool app_time_now_local(bsp_datetime_t *out);

/// True once an SNTP reply has landed this boot.
bool app_time_synced(void);

/// Spawn the hourly chime task if behavior.hourly_chime_enabled was true at
/// boot (mirrors Rust chime_task; reads the BM8563 wall clock directly).
esp_err_t app_time_start_chime(void);

/// Helpers exposed for tests / diagnostics.
uint32_t app_time_secs_until_top_of_hour(uint8_t minutes, uint8_t seconds);
bool app_time_within_top_of_hour(uint8_t minutes, uint8_t seconds);

#ifdef __cplusplus
}
#endif
