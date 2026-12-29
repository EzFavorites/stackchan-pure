#pragma once

#include <esp_err.h>
#include <stdbool.h>
#include <stdint.h>

/* Mirrors web/src/types.ts::SensorsSnapshot (audio_rms is mandatory). */
typedef struct {
    bool imu_valid;
    float accel_g[3];
    float gyro_dps[3];
    bool ambient_valid;
    float ambient_lux;
    float audio_rms;          /* linear 0..1; filled by app_audio RX task */
    bool body_touch_valid;
    uint8_t body_touch[3];    /* left, centre, right — 0..3 */
    bool battery_valid;
    uint8_t battery_percent;  /* 0..100 */
    bool battery_voltage_valid;
    uint16_t battery_voltage_mv;  /* AXP2101 VBAT ADC, millivolts */
} app_sensors_snapshot_t;

/// Start the single deadline-driven sensor polling task. Idempotent.
/// Slow BMI270 config-blob upload happens inside that task, never on the
/// boot path, so WiFi/Web come up immediately.
esp_err_t app_sensors_init(void);

/// Read the latest cached snapshot under a short mutex lock.
esp_err_t app_sensors_get(app_sensors_snapshot_t *out);

/// Optional hook invoked after each Si12T body-touch poll when any zone is
/// non-zero (used by app_core to wake the device from operator sleep).
typedef void (*app_sensors_body_touch_cb_t)(uint8_t left, uint8_t centre, uint8_t right);
void app_sensors_set_body_touch_cb(app_sensors_body_touch_cb_t cb);

/// Publish a fresh microphone RMS into the cached snapshot/history.
void app_sensors_set_audio_rms(float rms);

/// Convenience for SSE AvatarSnapshot.battery.percent.
/// Returns -1 when the gauge has not reported a valid reading yet.
int app_sensors_battery_percent(void);

/// Convenience for the /state battery.voltage_mv field (AXP2101 VBAT ADC).
/// Returns -1 when no valid reading is cached yet.
int app_sensors_battery_voltage_mv(void);

#define APP_SENSOR_HISTORY_CAP 60

/// Copy the rolling 60-second, 1 Hz history oldest-first. `out` and
/// `age_secs` receive up to `max` entries; returns the entry count.
int app_sensors_get_history(app_sensors_snapshot_t *out, uint32_t *age_secs, int max);
