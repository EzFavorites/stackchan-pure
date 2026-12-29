#include "app_sensors.h"
#include "app_health.h"
#include "bsp_cores3.h"

#include "esp_attr.h"
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <string.h>

/*
 * Single-task sensor hub, modelled on crates/stackchan-firmware/src/sensor_hub.rs.
 * One task owns all periodic I2C polling so the bus is uncontended between
 * sensor slots; each device keeps its own period and fixed-grid deadline.
 */

static const char *TAG = "app/sensors";

#define IMU_PERIOD_MS     10
#define TOUCH_PERIOD_MS   50
#define AMBIENT_PERIOD_MS 500
#define BATTERY_PERIOD_MS 1000
#define HISTORY_PERIOD_MS 1000

static app_sensors_snapshot_t s_snap;
static SemaphoreHandle_t s_lock;
static bool s_started;
static app_sensors_body_touch_cb_t s_touch_cb;

void app_sensors_set_body_touch_cb(app_sensors_body_touch_cb_t cb)
{
    s_touch_cb = cb;
}

/* Rolling sensor history (mirrors sensor_history.rs: 60 x 1 Hz). */
typedef struct {
    uint32_t uptime_ms;
    app_sensors_snapshot_t snap;
} history_entry_t;

static history_entry_t s_hist[APP_SENSOR_HISTORY_CAP] EXT_RAM_BSS_ATTR;
static int s_hist_count;
static int s_hist_head; /* next write slot */

static void history_push_locked(void)
{
    s_hist[s_hist_head].uptime_ms = (uint32_t)(esp_timer_get_time() / 1000);
    s_hist[s_hist_head].snap = s_snap;
    s_hist_head = (s_hist_head + 1) % APP_SENSOR_HISTORY_CAP;
    if (s_hist_count < APP_SENSOR_HISTORY_CAP) s_hist_count++;
}

static void snapshot_store(const bsp_sensors_data_t *d)
{
    if (d->imu_valid) {
        memcpy(s_snap.accel_g, d->accel_g, sizeof(s_snap.accel_g));
        memcpy(s_snap.gyro_dps, d->gyro_dps, sizeof(s_snap.gyro_dps));
        s_snap.imu_valid = true;
    }
    if (d->ambient_valid) {
        s_snap.ambient_lux = d->ambient_lux;
        s_snap.ambient_valid = true;
    }
    if (d->touch_valid) {
        s_snap.body_touch[0] = d->touch_left;
        s_snap.body_touch[1] = d->touch_centre;
        s_snap.body_touch[2] = d->touch_right;
        s_snap.body_touch_valid = true;
    }
    if (d->battery_valid) {
        s_snap.battery_percent = d->battery_percent;
        s_snap.battery_valid = true;
    }
    if (d->battery_voltage_valid) {
        s_snap.battery_voltage_mv = d->battery_voltage_mv;
        s_snap.battery_voltage_valid = true;
    }
}

static void sensor_task(void *arg)
{
    (void)arg;

    /* Arm the channels before the slow probe so the loop is visibly alive
     * even while I2C sensor init is still running. */
    app_health_beat(APP_CH_IMU);
    app_health_beat(APP_CH_AMBIENT);
    app_health_beat(APP_CH_POWER);

    /* Slow init runs here, off the boot path. bsp_sensors_init_imu()
     * internally retries the contention-sensitive BMI270 sequence, so a
     * boot I2C burst (camera SCCB STREAMON, display LED, audio codec on the
     * shared I2C1 bus) does not permanently disable head tracking. */
    esp_err_t imu_err = bsp_sensors_init_imu();
    if (imu_err != ESP_OK && imu_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "IMU init: %s", esp_err_to_name(imu_err));
    }
    bsp_sensors_init_aux();
    if (!bsp_sensors_imu_ready()) {
        ESP_LOGW(TAG, "IMU not ready — disabling imu health channel");
        app_health_disable_channel(APP_CH_IMU);
    }
    if (!bsp_sensors_aux_ready()) {
        ESP_LOGW(TAG, "aux sensors not ready — disabling ambient health channel");
        app_health_disable_channel(APP_CH_AMBIENT);
    }

    TickType_t now = xTaskGetTickCount();

    TickType_t imu_due    = now;
    TickType_t touch_due  = now + pdMS_TO_TICKS(200); /* POST_INIT_SETTLE_MS */
    TickType_t amb_due    = now;
    TickType_t bat_due    = now;
    TickType_t hist_due   = now + pdMS_TO_TICKS(HISTORY_PERIOD_MS);

    while (1) {
        bsp_sensors_data_t data = {0};

        if (bsp_sensors_imu_ready() && (int32_t)(now - imu_due) >= 0) {
            /* Beat on attempt, not success: the channel proves the task is
             * still looping, while a missing sensor must not look like a
             * dead task. A blocked I2C transfer still stops the beat. */
            app_health_beat(APP_CH_IMU);
            if (bsp_sensors_poll_imu(&data) == ESP_OK) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                snapshot_store(&data);
                xSemaphoreGive(s_lock);
            }
            imu_due = now + pdMS_TO_TICKS(IMU_PERIOD_MS);
        }
        if (bsp_sensors_aux_ready() && (int32_t)(now - touch_due) >= 0) {
            memset(&data, 0, sizeof(data));
            if (bsp_sensors_poll_touch(&data) == ESP_OK) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                snapshot_store(&data);
                xSemaphoreGive(s_lock);
                if (data.touch_valid &&
                    (data.touch_left + data.touch_centre + data.touch_right) > 0 &&
                    s_touch_cb != NULL) {
                    s_touch_cb(data.touch_left, data.touch_centre, data.touch_right);
                }
            }
            touch_due = now + pdMS_TO_TICKS(TOUCH_PERIOD_MS);
        }
        if (bsp_sensors_aux_ready() && (int32_t)(now - amb_due) >= 0) {
            memset(&data, 0, sizeof(data));
            app_health_beat(APP_CH_AMBIENT);
            if (bsp_sensors_poll_ambient(&data) == ESP_OK) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                snapshot_store(&data);
                xSemaphoreGive(s_lock);
            }
            amb_due = now + pdMS_TO_TICKS(AMBIENT_PERIOD_MS);
        }
        if ((int32_t)(now - bat_due) >= 0) {
            memset(&data, 0, sizeof(data));
            app_health_beat(APP_CH_POWER);
            if (bsp_sensors_poll_battery(&data) == ESP_OK) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                snapshot_store(&data);
                xSemaphoreGive(s_lock);
            }
            bat_due = now + pdMS_TO_TICKS(BATTERY_PERIOD_MS);
        }

        if ((int32_t)(now - hist_due) >= 0) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            history_push_locked();
            xSemaphoreGive(s_lock);
            hist_due = now + pdMS_TO_TICKS(HISTORY_PERIOD_MS);
        }

        /* Advance to the earliest due deadline (fixed grid, no bursts). */
        TickType_t next = imu_due;
        if (touch_due < next) next = touch_due;
        if (amb_due < next) next = amb_due;
        if (bat_due < next) next = bat_due;
        if (hist_due < next) next = hist_due;
        TickType_t delay = next > now ? next - now : 1;
        vTaskDelay(delay);
        now = xTaskGetTickCount();
    }
}

esp_err_t app_sensors_init(void)
{
    if (s_started) return ESP_OK;
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) return ESP_ERR_NO_MEM;
    memset(&s_snap, 0, sizeof(s_snap));

    esp_err_t err = bsp_sensors_init();
    if (err != ESP_OK) {
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        app_health_disable_channel(APP_CH_IMU);
        app_health_disable_channel(APP_CH_AMBIENT);
        app_health_disable_channel(APP_CH_POWER);
        return err;
    }

    /* Pin to core 0 and give it a priority ABOVE the avatar render task.
     * Core 0 hosts wake_word (p4) + app_avatar (p4); core 1 is saturated by
     * dvp_task (p23) + camera/audio_rx (p5), so core 0 it is.
     *
     * Priority 5 (above app_avatar's 4), not 2: this task is I/O-bound —
     * a 12-byte I2C read every 10 ms that then sleeps — so it uses ~1 % of
     * core 0. At priority 2 it could not preempt the p4 avatar task, whose
     * ~120 ms face-render + blit burst burned all of the core, and a
     * vTaskDelay(10 ms) here returned up to ~170 ms late. The result was
     * 32-39 IMU beats per 2 s window against a min_per_window of 40, so
     * app_boot kept declaring the imu channel stale and resetting. Above
     * the avatar the task preempts that burst and holds its 10 ms grid.
     * (STAGED core split + priority — re-evaluate once the seven per-device
     * polls are merged into one sensor_hub task behind a FIFO I2C ticket
     * lock, as in the original Rust build.) */
    /* Stack to PSRAM (fallback INTERNAL) so BLE's 56 KiB boot reserve holds:
     * sensor probing runs I2C, no flash write. */
    if (xTaskCreatePinnedToCoreWithCaps(sensor_task, "sensors", 4096, NULL, 5, NULL, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (xTaskCreatePinnedToCoreWithCaps(sensor_task, "sensors", 4096, NULL, 5, NULL, 0,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            vSemaphoreDelete(s_lock);
            s_lock = NULL;
            app_health_disable_channel(APP_CH_IMU);
            app_health_disable_channel(APP_CH_AMBIENT);
            app_health_disable_channel(APP_CH_POWER);
            return ESP_ERR_NO_MEM;
        }
    }
    s_started = true;
    ESP_LOGI(TAG, "sensor hub started");
    return ESP_OK;
}

void app_sensors_set_audio_rms(float rms)
{
    if (s_lock == NULL) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_snap.audio_rms = rms;
    xSemaphoreGive(s_lock);
}

esp_err_t app_sensors_get(app_sensors_snapshot_t *out)
{
    if (out == NULL || s_lock == NULL) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_snap;
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

int app_sensors_battery_percent(void)
{
    app_sensors_snapshot_t snap;
    if (app_sensors_get(&snap) != ESP_OK || !snap.battery_valid) return -1;
    return (int)snap.battery_percent;
}

int app_sensors_battery_voltage_mv(void)
{
    app_sensors_snapshot_t snap;
    if (app_sensors_get(&snap) != ESP_OK || !snap.battery_voltage_valid) return -1;
    return (int)snap.battery_voltage_mv;
}

int app_sensors_get_history(app_sensors_snapshot_t *out, uint32_t *age_secs, int max)
{
    if (out == NULL || age_secs == NULL || max <= 0 || s_lock == NULL) return 0;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = s_hist_count < max ? s_hist_count : max;
    int start = (s_hist_head - s_hist_count + APP_SENSOR_HISTORY_CAP) % APP_SENSOR_HISTORY_CAP;
    for (int i = 0; i < n; ++i) {
        int idx = (start + i) % APP_SENSOR_HISTORY_CAP;
        out[i] = s_hist[idx].snap;
        age_secs[i] = (now - s_hist[idx].uptime_ms) / 1000;
    }
    xSemaphoreGive(s_lock);
    return n;
}
