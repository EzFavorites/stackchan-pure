#include "bsp_cores3.h"
#include "bmi270_config_blob.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string.h>

/*
 * CoreS3 sensors — ported verbatim from this repository's Rust drivers:
 *   crates/bmi270/src/lib.rs       (BMI270 6-axis IMU, 0x68/0x69)
 *   crates/si12t/src/lib.rs        (Si12T 3-zone body touch, 0x50/0x68)
 *   crates/ltr553/src/lib.rs       (LTR-553 ambient light, 0x23)
 *   crates/axp2101/src/lib.rs      (AXP2101 battery gauge, 0xA4)
 *
 * All probes/inits are non-fatal: a missing or failing sensor only
 * disables its own slot and never touches the P0 audio / Web path.
 */

static const char *TAG = "bsp/sensors";

#define BMI270_CHUNK_BYTES 128
#define BMI270_CHUNK_COUNT (sizeof(bsp_bmi270_config_blob) / BMI270_CHUNK_BYTES)

#define BMI270_CFG_TIMEOUT_MS 300
static i2c_master_dev_handle_t s_dev_23;
static i2c_master_dev_handle_t s_dev_50;
static i2c_master_dev_handle_t s_dev_68;
static i2c_master_dev_handle_t s_dev_69;

static i2c_master_dev_handle_t s_imu_dev;
static i2c_master_dev_handle_t s_touch_dev;
static i2c_master_dev_handle_t s_ambient_dev;

static bool s_imu_ready;
static bool s_touch_ready;
static bool s_ambient_ready;

/* --- I2C helpers ---------------------------------------------------- */
static esp_err_t add_device(uint8_t addr, i2c_master_dev_handle_t *out)
{
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = 100000,
    };
    return i2c_master_bus_add_device(bsp_i2c_bus(), &cfg, out);
}

static esp_err_t reg_write(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t value)
{
    uint8_t buf[2] = {reg, value};
    return i2c_master_transmit(dev, buf, sizeof(buf), pdMS_TO_TICKS(100));
}

static esp_err_t reg_read(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *buf, size_t len)
{
    return i2c_master_transmit_receive(dev, &reg, 1, buf, len, pdMS_TO_TICKS(100));
}

static esp_err_t burst_write(i2c_master_dev_handle_t dev, uint8_t reg,
                             const uint8_t *data, size_t len)
{
    uint8_t buf[BMI270_CHUNK_BYTES + 1];
    if (len + 1 > sizeof(buf)) return ESP_ERR_INVALID_ARG;
    buf[0] = reg;
    memcpy(buf + 1, data, len);
    return i2c_master_transmit(dev, buf, len + 1, pdMS_TO_TICKS(100));
}
/* Same with an explicit bus-wait timeout. The BMI270 config sequence is
 * 195 transactions on the shared I2C1 bus during boot; with the display
 * LED and camera traffic on the same bus, a 100 ms wait makes a chunk
 * time out and aborts the whole upload. Polling paths keep 100 ms so a
 * wedged bus is caught quickly. */
static esp_err_t reg_write_t(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t value,
                             uint32_t timeout_ms)
{
    uint8_t buf[2] = {reg, value};
    return i2c_master_transmit(dev, buf, sizeof(buf), pdMS_TO_TICKS(timeout_ms));
}

static esp_err_t burst_write_t(i2c_master_dev_handle_t dev, uint8_t reg,
                               const uint8_t *data, size_t len, uint32_t timeout_ms)
{
    uint8_t buf[BMI270_CHUNK_BYTES + 1];
    if (len + 1 > sizeof(buf)) return ESP_ERR_INVALID_ARG;
    buf[0] = reg;
    memcpy(buf + 1, data, len);
    return i2c_master_transmit(dev, buf, len + 1, pdMS_TO_TICKS(timeout_ms));
}

static int16_t le_i16(uint8_t lo, uint8_t hi)
{
    return (int16_t)((uint16_t)hi << 8 | lo);
}

/* --- Probe & add devices (fast, boot path) -------------------------- */
esp_err_t bsp_sensors_init(void)
{
    if (bsp_i2c_bus() == NULL) {
        ESP_LOGW(TAG, "I2C bus unavailable; sensors disabled");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t derr;
    if ((derr = add_device(BSP_LTR553_ADDR, &s_dev_23)) != ESP_OK ||
        (derr = add_device(BSP_SI12T_ADDR_PRIMARY, &s_dev_50)) != ESP_OK ||
        (derr = add_device(BSP_SI12T_ADDR_SECONDARY, &s_dev_68)) != ESP_OK ||
        (derr = add_device(BSP_BMI270_ADDR_SECONDARY, &s_dev_69)) != ESP_OK) {
        ESP_LOGW(TAG, "I2C device registration failed: %s; sensors disabled", esp_err_to_name(derr));
        return derr;
    }

    /* BMI270 first: 0x68 is shared with Si12T, so identify by CHIP_ID. */
    uint8_t id = 0;
    if (reg_read(s_dev_68, 0x00, &id, 1) == ESP_OK && id == 0x24) {
        s_imu_dev = s_dev_68;
        ESP_LOGI(TAG, "BMI270 detected at 0x68");
    } else if (reg_read(s_dev_69, 0x00, &id, 1) == ESP_OK && id == 0x24) {
        s_imu_dev = s_dev_69;
        ESP_LOGI(TAG, "BMI270 detected at 0x69");
    } else {
        ESP_LOGW(TAG, "BMI270 not detected; IMU disabled");
    }

    /* Si12T: shares 0x68 with the BMI270's alternate address; on this
     * Stack-chan body the IMU is strapped to 0x69 so Si12T is at 0x68.
     * Probe 0x68 first (when free), then 0x50 as a fallback strap. */
    uint8_t touch = 0;
    if (s_imu_dev != s_dev_68 && reg_read(s_dev_68, 0x10, &touch, 1) == ESP_OK) {
        s_touch_dev = s_dev_68;
        ESP_LOGI(TAG, "Si12T detected at 0x68 (raw=0x%02X)", touch);
    } else if (reg_read(s_dev_50, 0x10, &touch, 1) == ESP_OK) {
        s_touch_dev = s_dev_50;
        ESP_LOGI(TAG, "Si12T detected at 0x50 (raw=0x%02X)", touch);
    } else {
        ESP_LOGW(TAG, "Si12T not detected; body touch disabled");
    }

    /* LTR-553: PART_ID upper nibble 0x9 identifies the family. */
    if (reg_read(s_dev_23, 0x86, &id, 1) == ESP_OK && (id & 0xF0) == 0x90) {
        s_ambient_dev = s_dev_23;
        ESP_LOGI(TAG, "LTR-553 detected at 0x23 (part=0x%02X)", id);
    } else {
        ESP_LOGW(TAG, "LTR-553 not detected; ambient light disabled");
    }
    return ESP_OK;
}

/* --- BMI270 init (~1 s): off the boot path -------------------------- */
/* One full config-upload attempt. Returns ESP_OK only when the sensor's
 * INTERNAL_STATUS settles to 0x01 and the accel/gyro config lands. Keeps
 * s_imu_dev intact so the caller can retry the same device. */
static esp_err_t bmi270_config_once(void)
{
    esp_err_t err;

    /* 1. Soft reset + settle, disable advanced power save. */
    err = reg_write_t(s_imu_dev, 0x7E, 0xB6, BMI270_CFG_TIMEOUT_MS);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(5));
    err = reg_write_t(s_imu_dev, 0x7C, 0x00, BMI270_CFG_TIMEOUT_MS);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(5));

    /* 2. Upload the 8192-byte Bosch config blob in 128-byte chunks. */
    err = reg_write_t(s_imu_dev, 0x59, 0x00, BMI270_CFG_TIMEOUT_MS);
    if (err != ESP_OK) return err;
    for (size_t i = 0; i < BMI270_CHUNK_COUNT; ++i) {
        uint16_t word_offset = (uint16_t)(i * (BMI270_CHUNK_BYTES / 2));
        err = reg_write_t(s_imu_dev, 0x5B, (uint8_t)(word_offset & 0x0F),
                          BMI270_CFG_TIMEOUT_MS);
        if (err != ESP_OK) return err;
        err = reg_write_t(s_imu_dev, 0x5C, (uint8_t)(word_offset >> 4),
                          BMI270_CFG_TIMEOUT_MS);
        if (err != ESP_OK) return err;
        err = burst_write_t(s_imu_dev, 0x5E,
                            bsp_bmi270_config_blob + i * BMI270_CHUNK_BYTES,
                            BMI270_CHUNK_BYTES, BMI270_CFG_TIMEOUT_MS);
        if (err != ESP_OK) return err;
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    /* 3. Trigger init, poll INTERNAL_STATUS low nibble == 0x01.
     *
     * Most contention-sensitive step: the BMI270 applies the blob
     * asynchronously after the 0x59=0x01 trigger and INTERNAL_STATUS
     * settles in ~100-300 ms, while this init shares the single I2C1 bus
     * with the camera SCCB STREAMON + AEC, the display AW9523 and the audio
     * codec. A long window lets the sensor's internal init land even when a
     * boot I2C burst delays a status read. */
    err = reg_write_t(s_imu_dev, 0x59, 0x01, BMI270_CFG_TIMEOUT_MS);
    if (err != ESP_OK) return err;
    for (int attempt = 0; attempt < 50; ++attempt) {
        vTaskDelay(pdMS_TO_TICKS(20));
        uint8_t status = 0;
        if (reg_read(s_imu_dev, 0x21, &status, 1) == ESP_OK &&
            (status & 0x0F) == 0x01) {
            /* 4. ±4 g accel @100 Hz, ±1000 dps gyro @200 Hz, acc+gyr+temp. */
            static const uint8_t cfg[][2] = {
                {0x40, 0xA8}, {0x41, 0x01}, {0x42, 0xE9}, {0x43, 0x01}, {0x7D, 0x0E},
            };
            for (size_t i = 0; i < sizeof(cfg) / sizeof(cfg[0]); ++i) {
                err = reg_write_t(s_imu_dev, cfg[i][0], cfg[i][1],
                                  BMI270_CFG_TIMEOUT_MS);
                if (err != ESP_OK) return err;
            }
            return ESP_OK;
        }
    }
    return ESP_ERR_TIMEOUT;
}

esp_err_t bsp_sensors_init_imu(void)
{
    if (s_imu_dev == NULL) return ESP_ERR_INVALID_STATE;
    if (s_imu_ready) return ESP_OK;

    /* ~1 s I2C transaction on the shared bus. A transient I2C burst (camera
     * SCCB, display LED, audio codec during boot) can make INTERNAL_STATUS
     * miss even though the sensor is healthy, so retry the whole sequence
     * before giving up — disabling head tracking for a one-off bus collision
     * is the wrong outcome. s_imu_dev stays valid across attempts. */
    esp_err_t err = ESP_ERR_TIMEOUT;
    for (int attempt = 0; attempt < 3; ++attempt) {
        err = bmi270_config_once();
        if (err == ESP_OK) {
            s_imu_ready = true;
            ESP_LOGI(TAG, "BMI270 ready (accel ±4g @100Hz, gyro ±1000dps @200Hz)%s",
                     attempt ? " after retry" : "");
            return ESP_OK;
        }
        ESP_LOGW(TAG, "BMI270 init attempt %d: %s", attempt + 1, esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    ESP_LOGW(TAG, "BMI270 init failed after retries; IMU disabled");
    s_imu_dev = NULL;
    return err;
}

/* --- Si12T + LTR-553 init (off boot path) --------------------------- */
esp_err_t bsp_sensors_init_aux(void)
{
    esp_err_t err;

    if (s_touch_dev != NULL) {
        /* Zero-init REF_RST1..CAL_HOLD2 (0x0A..0x0F) in one burst. */
        uint8_t zero_block[7] = {0x0A, 0, 0, 0, 0, 0, 0};
        err = i2c_master_transmit(s_touch_dev, zero_block, sizeof(zero_block),
                                  pdMS_TO_TICKS(100));
        if (err == ESP_OK) err = reg_write(s_touch_dev, 0x09, 0x0F);
        if (err == ESP_OK) vTaskDelay(pdMS_TO_TICKS(1));
        if (err == ESP_OK) err = reg_write(s_touch_dev, 0x09, 0x07);
        if (err == ESP_OK) err = reg_write(s_touch_dev, 0x08, 0x22);
        /* SENS1..SENS5 = 0x33 (TYPE_LOW + LEVEL_3). */
        uint8_t sens_block[6] = {0x02, 0x33, 0x33, 0x33, 0x33, 0x33};
        if (err == ESP_OK) {
            err = i2c_master_transmit(s_touch_dev, sens_block, sizeof(sens_block),
                                      pdMS_TO_TICKS(100));
        }
        if (err == ESP_OK) {
            s_touch_ready = true;
            ESP_LOGI(TAG, "Si12T ready (3-zone body touch)");
        } else {
            ESP_LOGW(TAG, "Si12T init failed: %s; body touch disabled",
                     esp_err_to_name(err));
            s_touch_dev = NULL;
        }
    }

    if (s_ambient_dev != NULL) {
        err = reg_write(s_ambient_dev, 0x80, 0x01); /* ALS active, gain 1x */
        if (err == ESP_OK) err = reg_write(s_ambient_dev, 0x81, 0x03); /* PS active */
        if (err == ESP_OK) {
            s_ambient_ready = true;
            ESP_LOGI(TAG, "LTR-553 ready (ALS gain 1x)");
        } else {
            ESP_LOGW(TAG, "LTR-553 init failed: %s; ambient disabled",
                     esp_err_to_name(err));
            s_ambient_dev = NULL;
        }
    }
    return ESP_OK;
}

bool bsp_sensors_imu_ready(void)    { return s_imu_ready; }
bool bsp_sensors_aux_ready(void)    { return s_touch_ready || s_ambient_ready; }

/* --- Pollers -------------------------------------------------------- */
esp_err_t bsp_sensors_poll_imu(bsp_sensors_data_t *out)
{
    if (!s_imu_ready || out == NULL) return ESP_ERR_INVALID_STATE;
    uint8_t buf[12];
    esp_err_t err = reg_read(s_imu_dev, 0x0C, buf, sizeof(buf));
    if (err != ESP_OK) return err;
    static const float acc_scale = 4.0f / 32768.0f;
    static const float gyr_scale = 1000.0f / 32768.0f;
    for (int i = 0; i < 3; ++i) {
        out->accel_g[i] = le_i16(buf[i * 2], buf[i * 2 + 1]) * acc_scale;
        out->gyro_dps[i] = le_i16(buf[6 + i * 2], buf[7 + i * 2]) * gyr_scale;
    }
    out->imu_valid = true;
    return ESP_OK;
}

/* Lite-On LTR-55x app-note piecewise lux formula at gain 1x / 100 ms. */
static float lux_from_channels(uint16_t ch0, uint16_t ch1)
{
    uint32_t sum = (uint32_t)ch0 + ch1;
    if (sum == 0) return 0.0f;
    float ratio = (float)ch1 / (float)sum;
    if (ratio < 0.45f) return 1.7743f * ch0 + 1.1059f * ch1;
    if (ratio < 0.64f) return 4.2785f * ch0 - 1.9548f * ch1;
    if (ratio < 0.85f) return 0.5926f * ch0 + 0.1185f * ch1;
    return 0.0f;
}

esp_err_t bsp_sensors_poll_ambient(bsp_sensors_data_t *out)
{
    if (!s_ambient_ready || out == NULL) return ESP_ERR_INVALID_STATE;
    uint8_t buf[4];
    esp_err_t err = reg_read(s_ambient_dev, 0x88, buf, sizeof(buf));
    if (err != ESP_OK) return err;
    /* Datasheet order: CH1_LSB, CH1_MSB, CH0_LSB, CH0_MSB. */
    uint16_t ch1 = (uint16_t)(buf[0] | ((uint16_t)buf[1] << 8));
    uint16_t ch0 = (uint16_t)(buf[2] | ((uint16_t)buf[3] << 8));
    out->ambient_lux = lux_from_channels(ch0, ch1);
    out->ambient_valid = true;
    return ESP_OK;
}

esp_err_t bsp_sensors_poll_touch(bsp_sensors_data_t *out)
{
    if (!s_touch_ready || out == NULL) return ESP_ERR_INVALID_STATE;
    uint8_t raw = 0;
    esp_err_t err = reg_read(s_touch_dev, 0x10, &raw, 1);
    if (err != ESP_OK) return err;
    out->touch_left = raw & 0x03;
    out->touch_centre = (raw >> 2) & 0x03;
    out->touch_right = (raw >> 4) & 0x03;
    out->touch_valid = true;
    return ESP_OK;
}

esp_err_t bsp_sensors_poll_battery(bsp_sensors_data_t *out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    uint8_t pct = 0;
    esp_err_t err = bsp_power_read_battery_percent(&pct);
    if (err != ESP_OK) return err;
    out->battery_percent = pct;
    out->battery_valid = true;
    uint16_t mv = 0;
    if (bsp_power_read_battery_voltage_mv(&mv) == ESP_OK) {
        out->battery_voltage_mv = mv;
        out->battery_voltage_valid = true;
    }
    return ESP_OK;
}
