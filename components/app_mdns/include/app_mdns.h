#pragma once

#include <esp_err.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Start the mDNS responder (`_stackchan._tcp.local`, A/PTR/SRV/TXT) and the
/// mimic-follower hook. Reads mdns.hostname + behavior.follower_leader_hostname
/// from settings once at init (mirrors the Rust task spawn arguments).
esp_err_t app_mdns_init(void);

/// Wi-Fi link state from the connection manager. Announces on every up
/// transition, tears down the socket when the link drops.
void app_mdns_notify_link(bool up, const char *ip);

#ifdef __cplusplus
}
#endif
