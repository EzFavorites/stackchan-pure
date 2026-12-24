#pragma once

#include <esp_err.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Always-on rescue HTTP server.
 *
 * A second, deliberately tiny HTTP server that only depends on NVS, lwIP,
 * app_health and app_boot. It runs on its own priority-6 task:
 *
 *   - Normal boot:   listens on CONFIG_APP_RESCUE_PORT (default 8081)
 *                    alongside the full dashboard server on port 80.
 *   - Recovery mode: listens on CONFIG_APP_WEB_PORT (80), the only HTTP
 *                    surface in recovery, so the device stays reachable over
 *                    WiFi even when the full stack is not brought up.
 *
 * Routes:
 *   GET  /            short help text
 *   GET  /health      boot mode, reset reason, streak, faults, heap, IP
 *   GET  /boot/mode   {"mode":"normal"|"recovery","crash_streak":n}
 *   GET  /tasks       app_health snapshot if available (else available=false)
 *   GET  /crash       last panic snapshot from RTC (404 when none)
 *   POST /restart     always-auth (Bearer token required); 202 then reboot
 */

esp_err_t app_rescue_start(uint16_t port);

#ifdef __cplusplus
}
#endif
