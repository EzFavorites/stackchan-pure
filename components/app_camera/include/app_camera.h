#pragma once

#include <esp_err.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Bring up the GC0308 camera (bsp_camera_init) and start the camera task.
/// Non-fatal: when the camera cannot be initialized the task is not started
/// and app_camera_available() stays false.
esp_err_t app_camera_init(void);

/// True while the camera stream is running.
bool app_camera_available(void);

/// Queue one still capture: the camera task writes the next completed frame
/// as raw RGB565 big-endian to /sd/CAPTURE.565 (the GET /camera/snapshot
/// contract). Non-blocking; safe to call from any task.
void app_camera_request_capture(void);

#ifdef __cplusplus
}
#endif
