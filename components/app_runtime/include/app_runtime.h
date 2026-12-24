#pragma once

#include <esp_err.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Mirrors crates/stackchan-firmware/src/runtime_store.rs: fast-changing
 * operator selections persisted to /sd/RUNTIME.RON (line-based key=value). */
typedef struct {
    char palette[16];       /* default | dark | cute | dog */
    char mood[16];          /* neutral | calm | playful | focus | sleepy */
    char face_geometry[16]; /* default | chibi | wide | sleepy */
    float yaw_offset_deg;   /* head zero-point correction, ±30 */
    float tilt_offset_deg;
} app_runtime_state_t;

bool app_runtime_valid_palette(const char *v);
bool app_runtime_valid_mood(const char *v);
bool app_runtime_valid_face_geometry(const char *v);

/// Load /sd/RUNTIME.RON (seeding palette/geometry from STACKCHAN.RON
/// appearance when absent). Idempotent; never fails boot.
esp_err_t app_runtime_init(void);

void app_runtime_get(app_runtime_state_t *out);

/// Update one field in the cache and persist RUNTIME.RON. Returns true
/// when the disk write succeeded; the in-memory cache is updated even
/// when persistence is unavailable (SD missing), matching Rust.
bool app_runtime_set_palette(const char *palette);
bool app_runtime_set_mood(const char *mood);
bool app_runtime_set_face_geometry(const char *face_geometry);
bool app_runtime_set_head_offsets(float yaw_offset_deg, float tilt_offset_deg);

#ifdef __cplusplus
}
#endif
