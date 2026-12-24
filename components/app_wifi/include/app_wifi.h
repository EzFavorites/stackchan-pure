#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Initialise WiFi through the upstream `78/esp-wifi-connect` manager.
///
/// The manager reads saved credentials from NVS namespace "wifi"
/// (`ssid`/`password`, `ssid1`/`password1`, ...). Before starting station
/// mode this also imports a non-empty `wifi.ssid` / `wifi.psk` pair from
/// `/sd/STACKCHAN.RON` through the upstream `SsidManager`, so the SD config
/// wins without inventing a second credential store.
///
/// Returns true when IP_EVENT_STA_GOT_IP has been observed.
bool app_wifi_connect_blocking(uint32_t timeout_ms);

/// Mount the SD card and import `/sd/STACKCHAN.RON` WiFi credentials into
/// the upstream SsidManager. Missing card/file is non-fatal.
bool app_wifi_load_sd_credentials(void);

/// Add one credential to the upstream SsidManager (C ABI for the C++ bridge).
bool app_wifi_add_credential(const char *ssid, const char *psk);

/// Current station IP as a dotted string, or "0.0.0.0" when disconnected.
const char *app_wifi_ip_string(void);

/// True while the upstream WifiManager reports an active station connection.
bool app_wifi_connected(void);

/// Register a state-change callback (called from the WiFi event context;
/// may fire immediately with the current state).
typedef void (*app_wifi_state_cb_t)(bool connected, const char *ip);
void app_wifi_set_state_cb(app_wifi_state_cb_t cb);

/// True when the station is associated AND has a non-zero IPv4 address.
bool app_wifi_link_ok(void);

/// Force a fresh station session (StopStation -> StartStation). Used by the
/// network watchdog when the link has been down long enough that the
/// upstream exponential scan backoff would keep the device offline.
void app_wifi_reconnect_now(void);

/// Start the always-on network watchdog task: every 2 s it checks the link;
/// when offline for >= 8 s it forces a station restart, retrying every 10 s,
/// and after 120 s offline it performs a controlled restart so a wedged
/// WiFi driver can never leave the device permanently unreachable.
void app_net_watch_start(void);

#ifdef __cplusplus
}
#endif
