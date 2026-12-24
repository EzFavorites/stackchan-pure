#include "bsp_cores3.h"

#include <driver/rmt_rx.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string.h>

/*
 * CoreS3 input drivers, ported from the Rust crates:
 *   - FT6336U capacitive touch (I2C 0x38, crates/ft6336u)
 *   - IR receiver on GPIO21 via RMT RX (crates/stackchan-firmware/src/ir.rs)
 * AXP2101 power-key edge IRQs live in bsp_power.c alongside the PMIC.
 */

static const char *TAG = "bsp/input";

#define FT6336U_ADDR            0x38
#define FT6336U_REG_G_MODE      0x00
#define FT6336U_REG_VENDOR_ID   0xA8

static i2c_master_dev_handle_t s_touch;

/* ---- FT6336U -------------------------------------------------------- */

static esp_err_t touch_add_device(void)
{
    if (s_touch != NULL) return ESP_OK;
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = FT6336U_ADDR,
        .scl_speed_hz = 100000,
    };
    return i2c_master_bus_add_device(bsp_i2c_bus(), &cfg, &s_touch);
}

esp_err_t bsp_touch_init(uint8_t *out_vendor_id)
{
    esp_err_t err = touch_add_device();
    if (err != ESP_OK) return err;
    uint8_t reg = FT6336U_REG_VENDOR_ID;
    uint8_t id = 0;
    err = i2c_master_transmit_receive(s_touch, &reg, 1, &id, 1, pdMS_TO_TICKS(100));
    if (err != ESP_OK) return err;
    if (out_vendor_id != NULL) *out_vendor_id = id;
    return ESP_OK;
}

esp_err_t bsp_touch_read(uint8_t *fingers, uint16_t *x, uint16_t *y)
{
    if (s_touch == NULL) return ESP_ERR_INVALID_STATE;
    uint8_t reg = FT6336U_REG_G_MODE;
    uint8_t buf[7] = {0};
    esp_err_t err = i2c_master_transmit_receive(s_touch, &reg, 1, buf, sizeof(buf),
                                                pdMS_TO_TICKS(50));
    if (err != ESP_OK) return err;
    if (fingers != NULL) *fingers = (uint8_t)(buf[2] & 0x0F);
    if (x != NULL) *x = (uint16_t)(((buf[3] & 0x0F) << 8) | buf[4]);
    if (y != NULL) *y = (uint16_t)(((buf[5] & 0x0F) << 8) | buf[6]);
    return ESP_OK;
}

/* ---- IR receiver (RMT RX) ------------------------------------------- */

#define IR_RX_GPIO            GPIO_NUM_21
#define IR_RX_BUFFER_SYMBOLS  64
#define IR_RX_RESOLUTION_HZ   1000000 /* 1 us per tick */
#define IR_RX_FILTER_NS       1000    /* 1 us glitch filter (IDF caps RX filter ~3.1 us) */
#define IR_RX_IDLE_NS         10000000 /* 10 ms idle ends a frame */

static rmt_channel_handle_t s_ir_chan;
static rmt_symbol_word_t s_ir_symbols[IR_RX_BUFFER_SYMBOLS];
static volatile bool s_ir_done;
static volatile size_t s_ir_count;
static TaskHandle_t s_ir_waiter;

static bool IRAM_ATTR ir_rx_done(rmt_channel_handle_t chan, const rmt_rx_done_event_data_t *edata,
                                 void *user_ctx)
{
    (void)chan;
    (void)user_ctx;
    BaseType_t hp = pdFALSE;
    s_ir_count = edata->num_symbols;
    s_ir_done = true;
    if (s_ir_waiter != NULL) vTaskNotifyGiveFromISR(s_ir_waiter, &hp);
    return hp == pdTRUE;
}

esp_err_t bsp_ir_init(void)
{
    if (s_ir_chan != NULL) return ESP_OK;
    rmt_rx_channel_config_t cfg = {
        .gpio_num = IR_RX_GPIO,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = IR_RX_RESOLUTION_HZ,
        .mem_block_symbols = IR_RX_BUFFER_SYMBOLS,
        .flags.invert_in = true, /* IR receiver is active-low; marks read high */
    };
    esp_err_t err = rmt_new_rx_channel(&cfg, &s_ir_chan);
    if (err != ESP_OK) return err;
    rmt_rx_event_callbacks_t cbs = {
        .on_recv_done = ir_rx_done,
    };
    err = rmt_rx_register_event_callbacks(s_ir_chan, &cbs, NULL);
    if (err != ESP_OK) {
        rmt_del_channel(s_ir_chan);
        s_ir_chan = NULL;
        return err;
    }
    err = rmt_enable(s_ir_chan);
    if (err != ESP_OK) {
        rmt_del_channel(s_ir_chan);
        s_ir_chan = NULL;
        return err;
    }
    return ESP_OK;
}

int bsp_ir_receive(uint32_t *dur_us, uint8_t *mark, int max_pulses)
{
    if (s_ir_chan == NULL || dur_us == NULL || mark == NULL || max_pulses <= 0) return -1;
    s_ir_waiter = xTaskGetCurrentTaskHandle();
    s_ir_done = false;
    s_ir_count = 0;
    rmt_receive_config_t rcfg = {
        .signal_range_min_ns = IR_RX_FILTER_NS,
        .signal_range_max_ns = IR_RX_IDLE_NS,
    };
    esp_err_t err = rmt_receive(s_ir_chan, s_ir_symbols, sizeof(s_ir_symbols), &rcfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "rmt_receive failed: %s", esp_err_to_name(err));
        return -2;
    }
    while (!s_ir_done) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
    }
    int out = 0;
    size_t n = s_ir_count;
    if (n > IR_RX_BUFFER_SYMBOLS) n = IR_RX_BUFFER_SYMBOLS;
    for (size_t i = 0; i < n && out < max_pulses; ++i) {
        rmt_symbol_word_t c = s_ir_symbols[i];
        if (c.duration0 == 0) break;
        dur_us[out] = c.duration0;
        mark[out] = c.level0 ? 1 : 0;
        out++;
        if (c.duration1 == 0) break;
        if (out >= max_pulses) break;
        dur_us[out] = c.duration1;
        mark[out] = c.level1 ? 1 : 0;
        out++;
    }
    return out;
}
