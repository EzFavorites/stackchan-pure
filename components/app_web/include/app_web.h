#pragma once

#include <esp_err.h>
#include <esp_http_server.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Start the HTTP server with the frozen web contract.
esp_err_t app_web_init(void);

/// Register an extra URI handler on the main dashboard server. Used by
/// app_mcp so the MCP endpoint lives in its own component while reusing
/// the same httpd instance and route dispatch task.
esp_err_t app_web_register_uri(const httpd_uri_t *uri);

/// Inject current network state for the SSE snapshot (called by app_main).
void app_web_set_net_state(bool connected, const char *ip);

/// Same always-auth rule as destructive routes, for the rescue server:
/// returns false when no token is configured (destructive routes disabled).
bool app_web_bearer_ok(const char *authorization_header);

/// Start the control-plane guard: every 4 s it issues a loopback-style
/// GET /health to the device's own IP. Three consecutive failures (skipped
/// while an OTA upload is in flight or WiFi is down) trigger a counted,
/// safe-stopped controlled reset. No-op if the main server failed to start.
void app_web_start_guard(void);

/// True while a firmware upload/verify is running on the httpd task.
bool app_web_is_busy(void);

#ifdef __cplusplus
}
#endif
