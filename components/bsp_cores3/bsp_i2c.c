#include "bsp_cores3.h"

#include <esp_log.h>
#include <esp_rom_sys.h>
#include <driver/gpio.h>

static const char *TAG = "bsp/i2c";
static i2c_master_bus_handle_t s_bus;

/* Bit-bang the I2C bus clear (9 SCL pulses + STOP) on the raw GPIOs before
 * the driver owns them. A slave that was mid-transaction when the master
 * reset (USB reset, brownout, crash) can still be driving SDA low, which
 * wedges the bus for every later transaction. i2c_new_master_bus() does NOT
 * probe, so it would report ready and the first AXP access would hit the
 * 100 ms timeout -> ESP_ERR_INVALID_STATE. This mirrors the IDF driver's
 * own s_i2c_master_clear_bus() but runs before the bus is created. */
static void bitbang_recover_pins(void)
{
    gpio_set_direction(BSP_PIN_I2C_SCL, GPIO_MODE_OUTPUT_OD);
    gpio_set_direction(BSP_PIN_I2C_SDA, GPIO_MODE_INPUT_OUTPUT_OD);
    gpio_set_level(BSP_PIN_I2C_SCL, 0);
    gpio_set_level(BSP_PIN_I2C_SDA, 1);
    esp_rom_delay_us(5);
    int i = 0;
    while (!gpio_get_level(BSP_PIN_I2C_SDA) && (i++ < 9)) {
        gpio_set_level(BSP_PIN_I2C_SCL, 1);
        esp_rom_delay_us(5);
        gpio_set_level(BSP_PIN_I2C_SCL, 0);
        esp_rom_delay_us(5);
    }
    gpio_set_level(BSP_PIN_I2C_SDA, 0);  /* setup for STOP */
    gpio_set_level(BSP_PIN_I2C_SCL, 1);
    esp_rom_delay_us(5);
    gpio_set_level(BSP_PIN_I2C_SDA, 1);  /* STOP: SDA low->high while SCL high */
    esp_rom_delay_us(5);
}

esp_err_t bsp_i2c_init(void)
{
    if (s_bus != NULL) {
        return ESP_OK;
    }
    /* Clear a slave that may be holding the bus from before this boot. */
    bitbang_recover_pins();
    i2c_master_bus_config_t cfg = {
        .i2c_port = BSP_I2C_PORT,
        .sda_io_num = BSP_PIN_I2C_SDA,
        .scl_io_num = BSP_PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    /* A busy/held bus can make even bus creation report a transient error.
     * Retry once after another clear; the bus create itself is idempotent
     * on s_bus == NULL. */
    esp_err_t err = i2c_new_master_bus(&cfg, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "I2C%d init attempt 1 failed: %s; recovering pins and retrying",
                 BSP_I2C_PORT, esp_err_to_name(err));
        s_bus = NULL;
        bitbang_recover_pins();
        err = i2c_new_master_bus(&cfg, &s_bus);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2C%d init failed: %s", BSP_I2C_PORT, esp_err_to_name(err));
        s_bus = NULL;
        return err;
    }
    ESP_LOGI(TAG, "I2C%d ready (SDA=%d SCL=%d)", BSP_I2C_PORT, BSP_PIN_I2C_SDA, BSP_PIN_I2C_SCL);
    return ESP_OK;
}

/* Recover the I2C bus after a transaction failure. IDF 5.5
 * i2c_master_bus_reset() resets the hardware FSM and clocks out 9 SCL
 * pulses + a STOP so a slave that is holding SDA/SCL after an interrupted
 * transaction (NACK / 100 ms timeout -> ESP_ERR_INVALID_STATE) releases
 * the bus. Boot-time only (or an error-recovery path with no concurrent
 * bus user): it does not take the bus lock. */
esp_err_t bsp_i2c_recover_bus(void)
{
    if (s_bus == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = i2c_master_bus_reset(s_bus);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "I2C%d bus reset failed: %s", BSP_I2C_PORT, esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "I2C%d bus recovered (FSM reset + 9-pulse clear + STOP)",
             BSP_I2C_PORT);
    return ESP_OK;
}

i2c_master_bus_handle_t bsp_i2c_bus(void) { return s_bus; }
