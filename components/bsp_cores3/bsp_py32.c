#include "bsp_cores3.h"
#include "hw_trace.h"
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <string.h>

/*
 * PY32 co-processor on the StackChan CoreS3 base (I2C 0x6F).
 * Ported from crates/py32/src/lib.rs and m5stack/StackChan
 * hal/drivers/PY32IOExpander_Class:
 *   - GPIO pin 0 gates the servo power rail MOSFET (must be HIGH
 *     or the SCServo bus is unpowered and every move is ignored);
 *   - pins 0..=13 expose DIR / OUT / PULLUP registers;
 *   - LED RAM at 0x30 holds 12 little-endian RGB565 pixels driven
 *     by the on-chip WS2812 fan-out; REG_LED_CFG bit6 latches.
 */

static const char *TAG = "bsp/py32";

#define PY32_ADDR            0x6F
#define REG_DIR_LO           0x03
#define REG_DIR_HI           0x04
#define REG_OUT_LO           0x05
#define REG_OUT_HI           0x06
#define REG_PULLUP_LO        0x09
#define REG_PULLUP_HI        0x0A
#define REG_LED_CFG          0x24
#define REG_LED_RAM          0x30
#define LED_COUNT_MASK       0x3F
#define LED_REFRESH_BIT      (1 << 6)
#define SERVO_POWER_ATTEMPTS 4
#define SERVO_POWER_RETRY_MS 10u
/* Rail settle after a power change: the servo rail has a bulk capacitor
 * and needs a moment before torque/pose frames are safe. */
#define SERVO_POWER_SETTLE_MS 200u
static i2c_master_dev_handle_t s_dev;
static SemaphoreHandle_t s_lock;
static bsp_servo_power_status_t s_power;
/* True while a power change's settle (outside s_lock) is in flight; a
 * concurrent set_servo_power sees it and waits instead of re-writing the
 * rail. Guards the single long delay per transition. */
static bool s_power_settling;
/* 5 Hz rate limiter for the set_leds trace (LED ring updates each frame). */
static uint32_t s_last_led_log_ms;

static esp_err_t py32_write(uint8_t reg, uint8_t value)
{
    uint8_t buf[2] = {reg, value};
    return i2c_master_transmit(s_dev, buf, sizeof(buf), pdMS_TO_TICKS(100));
}

static esp_err_t py32_read(uint8_t reg, uint8_t *value)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, value, 1, pdMS_TO_TICKS(100));
}

static esp_err_t py32_set_bit(uint8_t reg, uint8_t mask, bool set)
{
    uint8_t v = 0;
    esp_err_t err = py32_read(reg, &v);
    if (err != ESP_OK) return err;
    v = set ? (uint8_t)(v | mask) : (uint8_t)(v & ~mask);
    return py32_write(reg, v);
}

static esp_err_t py32_config_output_pin(uint8_t pin, bool level)
{
    if (pin > 13) return ESP_ERR_INVALID_ARG;
    uint8_t dir = pin < 8 ? REG_DIR_LO : REG_DIR_HI;
    uint8_t out = pin < 8 ? REG_OUT_LO : REG_OUT_HI;
    uint8_t pull = pin < 8 ? REG_PULLUP_LO : REG_PULLUP_HI;
    uint8_t mask = (uint8_t)(1u << (pin < 8 ? pin : pin - 8));
    esp_err_t err = py32_set_bit(dir, mask, true);
    if (err != ESP_OK) return err;
    err = py32_set_bit(pull, mask, true);
    if (err != ESP_OK) return err;
    return py32_set_bit(out, mask, level);
}

esp_err_t bsp_py32_init(void)
{
    if (s_dev != NULL) return ESP_OK;

    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BSP_PY32_ADDR,
        .scl_speed_hz = 100000,
    };
    esp_err_t err = i2c_master_bus_add_device(bsp_i2c_bus(), &cfg, &s_dev);
    if (err != ESP_OK) return err;
    s_lock = xSemaphoreCreateMutex();

    s_power.enabled = false;
    s_power.attempts = 0;
    s_power.settled = false;

    /* Safe default: servo power pin LOW (off). The upper layer decides
     * after reading settings whether to raise the rail; never energise
     * servos here. */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    err = py32_config_output_pin(BSP_PY32_SERVO_POWER_PIN, false);
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) {
        HW_LOGW("py32", "init: servo power pin (off) failed: %s", esp_err_to_name(err));
    } else {
        HW_LOGI("py32", "init: servo power pin default OFF (caller decides)");
    }
    return ESP_OK;
}

esp_err_t bsp_py32_set_servo_power(bool enable)
{
    if (s_dev == NULL || s_lock == NULL) {
        HW_LOGW("py32", "set_servo_power(%s) rejected: not initialised",
                enable ? "on" : "off");
        return ESP_ERR_INVALID_STATE;
    }

    /* A power transition settles outside s_lock (200 ms). If another
     * transition is already settling, wait for it WITHOUT holding s_lock
     * so the I2C1 bus (touch/RTC/LED fan-out) is never blocked for the
     * settle duration. Bounded: a stuck settle clears itself on the
     * FreeRTOS delay in the owner. */
    if (s_power_settling) {
        for (uint32_t waited = 0; s_power_settling && waited < 3000u;
             waited += SERVO_POWER_RETRY_MS) {
            vTaskDelay(pdMS_TO_TICKS(SERVO_POWER_RETRY_MS));
        }
    }

    /* Retry the write: the PY32 rail is shared with the LED fan-out and a
     * transient I2C error must not leave the servos in an unknown state.
     * s_lock is taken per transaction only, so the 10 ms backoff (and any
     * competing I2C1 user) never waits behind a long hold. */
    esp_err_t err = ESP_OK;
    for (uint8_t attempt = 1; attempt <= SERVO_POWER_ATTEMPTS; ++attempt) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_power.attempts = attempt;
        err = py32_config_output_pin(BSP_PY32_SERVO_POWER_PIN, enable);
        xSemaphoreGive(s_lock);
        if (err == ESP_OK) break;
        ESP_LOGW(TAG, "servo power %s attempt %u/%u failed: %s",
                 enable ? "on" : "off", attempt, SERVO_POWER_ATTEMPTS,
                 esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(SERVO_POWER_RETRY_MS));
    }
    if (err == ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_power.enabled = enable;
        s_power.settled = false;
        s_power_settling = true;
        xSemaphoreGive(s_lock);

        /* Settle AFTER the rail actually changes (the servo power rail has
         * a bulk cap; give it a moment before torque/pose frames). s_lock
         * is NOT held here: I2C1 (touch/RTC/LEDs) must keep flowing. The
         * flag keeps concurrent transitions serialised. */
        vTaskDelay(pdMS_TO_TICKS(SERVO_POWER_SETTLE_MS));
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_power.settled = true;
        s_power_settling = false;
        xSemaphoreGive(s_lock);
        HW_LOGI("py32", "servo power %s (attempt %u)",
                enable ? "ON" : "OFF", s_power.attempts);
    } else {
        HW_LOGW("py32", "servo power %s failed after %u attempts: %s",
                enable ? "ON" : "OFF", s_power.attempts, esp_err_to_name(err));
    }
    return err;
}

void bsp_py32_get_servo_power_status(bsp_servo_power_status_t *out)
{
    if (out != NULL) *out = s_power;
}

esp_err_t bsp_py32_set_leds(const uint16_t *rgb565, size_t count)
{
    if (s_dev == NULL || rgb565 == NULL || count == 0 || count > 32) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_lock == NULL) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint8_t cfg = 0;
    esp_err_t err = py32_read(REG_LED_CFG, &cfg);
    if (err == ESP_OK) {
        cfg = (uint8_t)((cfg & ~LED_COUNT_MASK) | (count & LED_COUNT_MASK));
        err = py32_write(REG_LED_CFG, cfg);
    }
    if (err == ESP_OK) {
        uint8_t buf[1 + 32 * 2];
        buf[0] = REG_LED_RAM;
        for (size_t i = 0; i < count; ++i) {
            buf[1 + i * 2] = (uint8_t)(rgb565[i] & 0xFF);
            buf[2 + i * 2] = (uint8_t)(rgb565[i] >> 8);
        }
        err = i2c_master_transmit(s_dev, buf, 1 + count * 2, pdMS_TO_TICKS(100));
    }
    if (err == ESP_OK) {
        err = py32_set_bit(REG_LED_CFG, LED_REFRESH_BIT, true);
    }
    xSemaphoreGive(s_lock);
    /* Rate-limited (5 Hz) — the LED ring updates every animation frame. */
    if ((esp_timer_get_time() / 1000 - s_last_led_log_ms) >= 200u) {
        s_last_led_log_ms = (uint32_t)(esp_timer_get_time() / 1000);
        HW_LOGI("py32", "set_leds(count=%u) -> %s", (unsigned)count,
                err == ESP_OK ? "ok" : esp_err_to_name(err));
    }
    return err;
}
