#include "bsp_cores3.h"
#include "bsp_power_vbat.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "hw_trace.h"

/*
 * Power / IO-expander init, ported verbatim from xiaozhi-esp32 CoreS3:
 *   main/boards/m5stack/core-s3/m5stack_core_s3.cc
 *     - Pmic  (AXP2101) constructor  : lines 23-34
 *     - Aw9523 constructor           : lines 58-66
 *     - Aw9523::ResetAw88298()       : lines 68-74
 *
 * These writes are what make the CoreS3 audio path produce clean output.
 * The Rust firmware skipped most of them; this is the P0-b fix.
 */

static const char *TAG = "bsp/power";

static i2c_master_dev_handle_t s_axp2101;
static i2c_master_dev_handle_t s_aw9523;

/* AXP2101 VBAT ADC: 14-bit reading split over REG 0x34[5:0]/0x35[7:0],
 * 1 mV/LSB (datasheet §6.10). */
#define AXP_REG_VBAT_H       0x34
#define AXP_REG_VBAT_L       0x35
#define AXP_VBAT_MIN_MV      2500u
#define AXP_VBAT_MAX_MV      4400u

static esp_err_t add_device(uint8_t addr, i2c_master_dev_handle_t *out)
{
    if (bsp_i2c_bus() == NULL) return ESP_ERR_INVALID_STATE;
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

static esp_err_t reg_read(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *value)
{
    return i2c_master_transmit_receive(dev, &reg, 1, value, 1, pdMS_TO_TICKS(100));
}

/* AXP2101 power rails — must happen before the codec is enabled. */
static esp_err_t pmic_init(void)
{
    esp_err_t err = add_device(BSP_AXP2101_ADDR, &s_axp2101);
    if (err != ESP_OK) return err;

    uint8_t data = 0;
    if ((err = reg_read(s_axp2101, 0x90, &data)) != ESP_OK) return err;
    data |= 0b10110100;
    if ((err = reg_write(s_axp2101, 0x90, data)) != ESP_OK) return err;
    if ((err = reg_write(s_axp2101, 0x99, 0b11110 - 5)) != ESP_OK) return err;
    if ((err = reg_write(s_axp2101, 0x97, 0b11110 - 2)) != ESP_OK) return err;
    if ((err = reg_write(s_axp2101, 0x69, 0b00110101)) != ESP_OK) return err;
    if ((err = reg_write(s_axp2101, 0x30, 0b111111)) != ESP_OK) return err;
    if ((err = reg_write(s_axp2101, 0x90, 0xBF)) != ESP_OK) return err;
    if ((err = reg_write(s_axp2101, 0x94, 33 - 5)) != ESP_OK) return err;
    if ((err = reg_write(s_axp2101, 0x95, 33 - 5)) != ESP_OK) return err;
    ESP_LOGI(TAG, "AXP2101 power rails configured");
    return ESP_OK;
}

/* AW9523 IO expander: P0_2 drives the AW88298 hardware reset (active low). */
static esp_err_t aw9523_init(void)
{
    esp_err_t err = add_device(BSP_AW9523_ADDR, &s_aw9523);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(50));

    static const struct { uint8_t reg; uint8_t val; } seq[] = {
        {0x02, 0b00000111}, /* P0 */
        {0x03, 0b10001111}, /* P1 */
        {0x04, 0b00011000}, /* CONFIG_P0 */
        {0x05, 0b00001100}, /* CONFIG_P1 */
        {0x11, 0b00010000}, /* GCR: P0 push-pull */
        {0x12, 0xFF},       /* LEDMODE_P0 */
        {0x13, 0xFF},       /* LEDMODE_P1 */
    };
    for (size_t i = 0; i < sizeof(seq) / sizeof(seq[0]); ++i) {
        if ((err = reg_write(s_aw9523, seq[i].reg, seq[i].val)) != ESP_OK) return err;
    }
    ESP_LOGI(TAG, "AW9523 configured");
    return ESP_OK;
}

/* Explicit hardware reset of the AW88298 before codec open.
 * xiaozhi leaves reset_pin=NC and relies on AW9523 P0 idle state, but an
 * explicit low->high pulse guarantees a clean power-on state — the exact
 * thing the intermittent-distortion investigation pointed at. */
esp_err_t bsp_audio_reset_amp(void)
{
    if (s_aw9523 == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "Reset AW88298 (P0_2 low 10ms / high 50ms)");
    esp_err_t err = reg_write(s_aw9523, 0x02, 0b00000011); // P0_2 low
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(10));
    err = reg_write(s_aw9523, 0x02, 0b00000111); // P0_2 high
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(50));
    return ESP_OK;
}

/* Backlight brightness via AXP2101 DLDO1, ported from StackChan
 * main/hal/board/stackchan.cc Pmic::SetBrightness(). 1..100 -> reg 20..28. */
esp_err_t bsp_power_set_backlight(uint8_t brightness)
{
    if (s_axp2101 == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t val = 0;
    esp_err_t err = reg_read(s_axp2101, 0x90, &val);
    if (err != ESP_OK) return err;
    if (brightness == 0) {
        return reg_write(s_axp2101, 0x90, val & 0x7F);
    }
    if (brightness > 100) {
        brightness = 100;
    }
    uint8_t reg_val = 20 + ((uint16_t)brightness * 8 / 100);
    err = reg_write(s_axp2101, 0x99, reg_val);
    if (err != ESP_OK) return err;
    if (!(val & 0x80)) {
        err = reg_write(s_axp2101, 0x90, val | 0x80);
    }
    return err;
}

/* AXP2101 BAT_GAUGE register 0xA4 reads 0..=100; clamp transient
 * warm-up noise (same as crates/axp2101::read_battery_percent). */
esp_err_t bsp_power_read_battery_percent(uint8_t *out_percent)
{
    if (s_axp2101 == NULL || out_percent == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t val = 0;
    esp_err_t err = reg_read(s_axp2101, 0xA4, &val);
    if (err != ESP_OK) return err;
    *out_percent = val > 100 ? 100 : val;
    return ESP_OK;
}

/* AXP2101 PMU_STATUS_1 (0x00) bit 5 = VBUSGD: USB VBUS good. Same source
 * as crates/axp2101::read_usb_power_good (Rust perception.usb_power_present). */
esp_err_t bsp_power_read_usb_present(bool *out_present)
{
    if (s_axp2101 == NULL || out_present == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t val = 0;
    esp_err_t err = reg_read(s_axp2101, 0x00, &val);
    if (err != ESP_OK) return err;
    *out_present = (val & (1u << 5)) != 0;
    return ESP_OK;
}

/* AXP2101 VBAT ADC (REG 0x34/0x35). Conversion is pure (host-testable);
 * here we add the I2C read and a plausible-range gate so a dead bus or a
 * missing cell yields an error (caller reports null) instead of a garbage
 * millivolt value. */
esp_err_t bsp_power_read_battery_voltage_mv(uint16_t *out_mv)
{
    if (s_axp2101 == NULL || out_mv == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t hi = 0, lo = 0;
    esp_err_t err = reg_read(s_axp2101, AXP_REG_VBAT_H, &hi);
    if (err != ESP_OK) return err;
    err = reg_read(s_axp2101, AXP_REG_VBAT_L, &lo);
    if (err != ESP_OK) return err;

    uint16_t mv = bsp_power_vbat_raw_to_mv(hi, lo);
    if (mv < AXP_VBAT_MIN_MV || mv > AXP_VBAT_MAX_MV) {
        /* Rate-limit: a missing/unpowered cell otherwise spams the log at
         * the 1 Hz poll rate and drags the sensor task. */
        static int64_t s_last_warn_us;
        int64_t now = esp_timer_get_time();
        if (now - s_last_warn_us >= 2000000) {
            s_last_warn_us = now;
            HW_LOGW("power",
                    "battery voltage out of range: %u mV (0x%02x/0x%02x)",
                    (unsigned)mv, hi, lo);
        }
        return ESP_ERR_INVALID_SIZE;
    }
    *out_mv = mv;
    return ESP_OK;
}

esp_err_t bsp_power_init(void)
{
    /* Non-fatal bring-up: a missing PMIC/expander must leave the control
     * plane reachable instead of aborting the boot. */
    esp_err_t err = pmic_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "AXP2101 init failed: %s (audio/display power may be degraded)",
                 esp_err_to_name(err));
        return err;
    }
    err = aw9523_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "AW9523 init failed: %s", esp_err_to_name(err));
        return err;
    }
    err = bsp_audio_reset_amp();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "AW88298 reset failed: %s", esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* AXP2101 power-key edge IRQs (mirrors crates/axp2101)                */
/* ------------------------------------------------------------------ */
#define AXP_REG_IRQ_EN_1      0x41
#define AXP_REG_IRQ_STATUS_1  0x49
#define AXP_IRQ_PRESS_EDGE_BIT   (1u << 1)
#define AXP_IRQ_RELEASE_EDGE_BIT (1u << 0)

esp_err_t bsp_power_enable_button_irqs(void)
{
    if (s_axp2101 == NULL) return ESP_ERR_INVALID_STATE;
    uint8_t current = 0;
    esp_err_t err = reg_read(s_axp2101, AXP_REG_IRQ_EN_1, &current);
    if (err != ESP_OK) return err;
    return reg_write(s_axp2101, AXP_REG_IRQ_EN_1,
                     (uint8_t)(current | AXP_IRQ_PRESS_EDGE_BIT | AXP_IRQ_RELEASE_EDGE_BIT));
}

esp_err_t bsp_power_take_button_edges(bool *press, bool *release)
{
    if (s_axp2101 == NULL || press == NULL || release == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t status = 0;
    esp_err_t err = reg_read(s_axp2101, AXP_REG_IRQ_STATUS_1, &status);
    if (err != ESP_OK) return err;
    *press = (status & AXP_IRQ_PRESS_EDGE_BIT) != 0;
    *release = (status & AXP_IRQ_RELEASE_EDGE_BIT) != 0;
    uint8_t clear = 0;
    if (*press) clear |= AXP_IRQ_PRESS_EDGE_BIT;
    if (*release) clear |= AXP_IRQ_RELEASE_EDGE_BIT;
    if (clear != 0) {
        err = reg_write(s_axp2101, AXP_REG_IRQ_STATUS_1, clear);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}
