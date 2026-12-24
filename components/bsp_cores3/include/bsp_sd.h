#pragma once

#include <esp_err.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BSP_SD_MOUNT_POINT "/sd"
#define BSP_SD_CONFIG_PATH "/sd/STACKCHAN.RON"
#define BSP_SD_RUNTIME_PATH "/sd/RUNTIME.RON"
#define BSP_SD_CRASH_PATH "/sd/CRASH.LOG"
#define BSP_SD_CAPTURE_PATH "/sd/CAPTURE.565"
#define BSP_SD_STAGING_PATH "/sd/STKCFG.NEW"
#define BSP_SD_MAX_CONFIG_BYTES 4096

/// Mount SPI2 SD card at /sd (idempotent). Safe to call from any task.
esp_err_t bsp_sd_mount(void);

bool bsp_sd_mounted(void);

/// Read a text file from /sd into caller buffer (NUL-terminated).
esp_err_t bsp_sd_read_text(const char *path, char *buf, size_t cap, size_t *out_len);

/// Serialize direct SD file access (camera capture, crash log, factory
/// reset) with LCD rendering on the shared SPI3 bus. Always pair.
void bsp_sd_bus_begin(void);
void bsp_sd_bus_end(void);

/// Atomically replace `path` with `text`: write STKCFG.NEW first, then
/// rename onto the target so a mid-write power loss leaves the old
/// config intact (mirrors crates/stackchan-firmware/src/storage.rs).
esp_err_t bsp_sd_write_text_atomic(const char *path, const char *text);

/// Write `len` bytes to `path` atomically (stage STKCFG.NEW, rename).
esp_err_t bsp_sd_write_bytes_atomic(const char *path, const void *data, size_t len);

/// Open-or-create `/sd/desktop/<char_name>/` and write `<file_name>`
/// inside it (mirrors the Rust desktop folder-push path).
esp_err_t bsp_sd_write_desktop_file(const char *char_name,
                                    const char *file_name,
                                    const void *data, size_t len);

#ifdef __cplusplus
}
#endif
