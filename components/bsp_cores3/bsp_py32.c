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
#define REG_DRV_LO           0x13
#define REG_DRV_HI           0x14
#define REG_LED_CFG          0x24
#define REG_LED_RAM          0x30
#define LED_COUNT_MASK       0x3F
#define LED_REFRESH_BIT      (1 << 6)
/* The PY32's WS2812 engine bit-bangs the 12-LED ring out on expander pin
 * 13 (high byte, bit 5). It must be an output for the strip to light. */
#define PY32_LED_DATA_PIN    13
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
/* True once the WS2812 data line (pin 13) is configured as output + pull-up
 * + push-pull and the LED count is fixed. bsp_py32_init sets it (best effort,
 * the PY32 may still be booting); bsp_py32_set_leds retries the config lazily
 * on the first push so a missed early config cannot leave the ring dark. */
static bool s_led_ring_ready;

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
/* Open-drain vs push-pull select per pin (high byte = pins 8..13). 0 =
 * push-pull, 1 = open-drain. The WS2812 data line (pin 13) must be
 * push-pull so the PY32's internal bit-banger can shift the ring out. */
static esp_err_t py32_set_drive(uint8_t pin, bool open_drain)
{
    if (pin > 13) return ESP_ERR_INVALID_ARG;
    uint8_t reg = pin < 8 ? REG_DRV_LO : REG_DRV_HI;
    uint8_t mask = (uint8_t)(1u << (pin < 8 ? pin : pin - 8));
    return py32_set_bit(reg, mask, open_drain);
}

/* Configure PY32 pin 13 (the WS2812 data line) exactly as the M5Stack
 * reference io_expander_init does: output + pull-up + push-pull drive.
 * The PY32 bit-bangs the 12-LED ring out on this pin, so a line left in
 * its reset input / high-impedance / open-drain mode shifts nothing and
 * the ring stays dark even though every I2C register write succeeds. */
static esp_err_t py32_config_led_data_pin(void)
{
    uint8_t mask = (uint8_t)(1u << (PY32_LED_DATA_PIN - 8));
    esp_err_t err = py32_set_bit(REG_DIR_HI, mask, true);   /* output */
    if (err != ESP_OK) return err;
    err = py32_set_bit(REG_PULLUP_HI, mask, true);         /* pull-up */
    if (err != ESP_OK) return err;
    return py32_set_drive(PY32_LED_DATA_PIN, false);        /* push-pull */
}

/* Set the active LED count, mirroring the upstream setLedCount: a plain
 * write of `count & 0x3F` that CLEARS the refresh bit (bit 6) so the next
 * refresh produces a clean 0->1 latch edge. */
static esp_err_t py32_set_led_count(uint8_t count)
{
    return py32_write(REG_LED_CFG, (uint8_t)(count & LED_COUNT_MASK));
}
/* Configure the WS2812 data line + fix the LED count. Caller holds s_lock.
 * Idempotent via s_led_ring_ready: a success latches the flag so the one-off
 * config (and its settle, which happens outside the lock) never repeats. */
static esp_err_t py32_ensure_led_ring_locked(void)
{
    if (s_led_ring_ready) return ESP_OK;
    esp_err_t err = py32_config_led_data_pin();
    if (err == ESP_OK) {
        err = py32_set_led_count(BSP_PY32_LED_COUNT);
    }
    if (err == ESP_OK) s_led_ring_ready = true;
    return err;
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

    /* LED ring data line (pin 13): output + pull-up + push-pull, then fix
     * the LED count so the PY32's WS2812 engine knows how many LEDs to
     * shift out. Without this the ring's data line stays in its reset
     * input / high-impedance mode and every set_leds refresh latches into
     * the PY32 but shifts nothing to the strip. Mirrors the M5Stack
     * reference io_expander_init() RGB setup. If the PY32 is not yet ready
     * at this point, bsp_py32_set_leds retries the config lazily on the
     * first push. */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    err = py32_ensure_led_ring_locked();
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) {
        HW_LOGW("py32", "init: LED ring not ready (first set_leds will retry): %s",
                esp_err_to_name(err));
    } else {
        /* Give the PY32 WS2812 engine a moment to settle after the count is
         * fixed (the reference firmware waits 200 ms), then clear the ring
         * to a known-dark start. The settle runs outside s_lock so I2C1
         * (touch/RTC) keeps flowing; bsp_py32_set_leds takes the lock itself. */
        vTaskDelay(pdMS_TO_TICKS(200));
        uint16_t zeros[BSP_PY32_LED_COUNT] = {0};
        err = bsp_py32_set_leds(zeros, BSP_PY32_LED_COUNT);
        HW_LOGI("py32", "init: LED ring ready (pin13 out+pu+pp, count=%u, clear=%s)",
                (unsigned)BSP_PY32_LED_COUNT,
                err == ESP_OK ? "ok" : esp_err_to_name(err));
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
    uint8_t pre_cfg = 0;
    /* Lazy ensure: if the early init missed a not-yet-ready PY32, the WS2812
     * data line was never configured. Now that we are pushing a frame (I2C is
     * proven up here), configure it so the ring can actually light. Idempotent
     * via s_led_ring_ready, so it costs zero I2C in steady state. */
    esp_err_t err = py32_ensure_led_ring_locked();
    /* Set the count exactly like the upstream setLedCount: a plain write of
     * `count & 0x3F` that CLEARS the refresh bit (bit6). That guarantees the
     * refresh below produces a clean 0->1 latch edge on every frame, even
     * if the PY32 firmware does not self-clear bit6 between refreshes. */
    if (err == ESP_OK) {
        err = py32_write(REG_LED_CFG, (uint8_t)(count & LED_COUNT_MASK));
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
        /* Latch: read-modify-write the refresh bit. The count write above
         * cleared it, so this is a guaranteed 0->1 edge. */
        if ((err = py32_read(REG_LED_CFG, &pre_cfg)) == ESP_OK) {
            err = py32_write(REG_LED_CFG, (uint8_t)(pre_cfg | LED_REFRESH_BIT));
        }
    }
    xSemaphoreGive(s_lock);
    /* Rate-limited (5 Hz) trace. px[0] proves the frame is non-zero (a dark
     * ring shows px[0]=0x0000); cfg is the register state right before the
     * latch (count set in bits 0-5, refresh bit clear = ready to edge). */
    if ((esp_timer_get_time() / 1000 - s_last_led_log_ms) >= 200u) {
        s_last_led_log_ms = (uint32_t)(esp_timer_get_time() / 1000);
        HW_LOGI("py32", "set_leds(count=%u px[0]=0x%04X cfg=0x%02X) -> %s",
                (unsigned)count, (unsigned)rgb565[0], (unsigned)pre_cfg,
                err == ESP_OK ? "ok" : esp_err_to_name(err));
    }
    return err;
}
