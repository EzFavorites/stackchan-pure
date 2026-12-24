#pragma once

#include <esp_err.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Channel names align with crates/stackchan-firmware/src/watchdog.rs. */
typedef enum {
    APP_CH_AUDIO = 0,
    APP_CH_AUDIO_TX,
    APP_CH_IMU,
    APP_CH_AMBIENT,
    APP_CH_POWER,
    APP_CH_HEAD,
    /* Liveness of control-plane tasks the original six channels did not
     * cover. These are task-loop beats, not service beats: if a task stops
     * looping (deadlock, blocked I/O, stack fault) the supervisor notices. */
    APP_CH_AVATAR,
    APP_CH_INPUT,
    APP_CH_TIME,
    APP_CH_MDNS,
    APP_CH_COUNT,
} app_health_channel_t;

typedef enum {
    APP_EVENT_LIFECYCLE = 0,
    APP_EVENT_CONTROL,
    APP_EVENT_WARN,
} app_event_kind_t;

esp_err_t app_health_init(void);

/// Record one heartbeat on a channel.
void app_health_beat(app_health_channel_t ch);

/// Permanently exempt a channel from staleness checks (min -> 0). Called
/// when the subsystem that feeds it is absent or failed to start, so a
/// missing optional peripheral (e.g. no IMU, empty mDNS hostname) can never
/// put the supervisor into a reset loop.
void app_health_disable_channel(app_health_channel_t ch);

/// Append an event to the 64-entry ring buffer (latest wins, total counts all).
void app_health_record(app_event_kind_t kind, const char *message);

/// Render TasksSnapshot JSON (caller frees).
char *app_health_tasks_json(void);

/// Render EventsResponse JSON (caller frees).
char *app_health_events_json(void);

/// Evaluate the rolling 2 s window for the watchdog supervisor.
/// Returns true when any channel's beat count is below its
/// min_per_window; `stale_names` receives a comma-separated list of the
/// stale channel names (may be NULL).
bool app_health_poll_window(char *stale_names, size_t cap);

#ifdef __cplusplus
}
#endif
