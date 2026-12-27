#pragma once
/* Minimal bsp_cores3.h stub for host-side app_head tests. Only the surface
 * app_head.c uses; fakes live in test_head_lock.c. */
#include <esp_err.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BSP_PY32_LED_COUNT 12

/* Mirrors components/bsp_cores3/include/bsp_cores3.h. */
typedef struct {
    uint8_t year;
    uint8_t month;
    uint8_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
} bsp_datetime_t;

typedef struct {
    bool enabled;
    uint8_t attempts;
    bool settled;
} bsp_servo_power_status_t;

typedef struct {
    struct {
        uint8_t voltage_decivolt;
        uint8_t temp_c;
        bool moving;
        uint8_t fault;
    } yaw;
    struct {
        uint8_t voltage_decivolt;
        uint8_t temp_c;
        bool moving;
        uint8_t fault;
    } pitch;
} bsp_servo_status_t;

esp_err_t bsp_py32_set_servo_power(bool enable);
void bsp_py32_get_servo_power_status(bsp_servo_power_status_t *out);
esp_err_t bsp_servo_init(void);
esp_err_t bsp_servo_anchor_at_boot(void);
esp_err_t bsp_servo_set_pose_timed(float pan_deg, float tilt_deg,
                                   uint16_t move_time_ms, uint16_t moving_speed);
esp_err_t bsp_servo_set_torque(bool enabled);
bool bsp_servo_is_initialized(void);
esp_err_t bsp_servo_set_pose(float pan_deg, float tilt_deg);
esp_err_t bsp_servo_read_pose(float *pan_deg, float *tilt_deg);
esp_err_t bsp_servo_read_status(bsp_servo_status_t *out);

/* Extended surface used by app_core.c. */
esp_err_t bsp_servo_set_trims(float pan_trim_deg, float tilt_trim_deg);
esp_err_t bsp_power_set_backlight(uint8_t brightness);
void bsp_py32_set_leds(const uint16_t *rgb565, size_t count);
int bsp_audio_volume_pct(void);
bool bsp_audio_muted(void);
