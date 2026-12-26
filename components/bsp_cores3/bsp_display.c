#include "bsp_cores3.h"

#include <driver/spi_master.h>
#include <esp_lcd_ili9341.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <string.h>
#include "hw_trace.h"
#include "bsp_display_band.h"

/* Panel wire order. The Rust reference (mipidsi ILI9342CRgb565,
 * ColorOrder::Bgr + ColorInversion::Inverted) emits RGB565 pixels
 * high-byte-first. The C avatar canvas holds native little-endian u16
 * (`(r<<11)|(g<<5)|b`), so every pixel must be byte-swapped before SPI.
 * The camera RGB565X frame is already wire-order, so bsp_display_blit_be
 * memcpys it as-is. bsp_display_blit's contract: native-LE in, BE on the
 * wire; bsp_display_blit_be's: BE bytes in, unchanged on the wire. */

/* Band geometry + the async-transfer wait budget. 240/8 = 30 bands; the
 * counting semaphore holds that many outstanding completions at worst. */
enum {
    BAND_ROWS = BSP_BAND_ROWS, BAND_COUNT_MAX = BSP_BAND_COUNT_MAX,
    BLIT_TX_TIMEOUT_MS = 200,
    /* Give the low-priority sensor hub a scheduling point during a long
     * full-frame blit. The original Rust build yields after each
     * BLIT_YIELD_BUDGET_US of copy+submit work; without it the avatar task
     * (p4) burns all 30 bands back-to-back (~30 ms) and the sensors task
     * (p2) misses its 10 ms IMU beat -> watchdog imu stale. Matches
     * crates/stackchan-firmware/src/main.rs BLIT_YIELD_BUDGET_US. */
    BLIT_YIELD_BUDGET_US = 4000,
};

/*
 * CoreS3 LCD BSP: panel init + full-frame RGB565 blit.
 * All avatar composition / memory allocation lives in app_face / app_avatar;
 * this file only drives the ILI9342 panel over SPI.
 */

#include "bsp_spi_bus.h"

static const char *TAG = "bsp/display";

typedef struct {
    uint8_t command;
    uint8_t data[15];
    uint8_t data_size;
    uint16_t delay_ms;
} lcd_init_cmd_t;

/* ILI9342E panel init sequence (StackChan HAL kIli9342eInitCommands). */
static const lcd_init_cmd_t s_ili9342e_cmds[] = {
    {0xDD, {0x01}, 1, 0},
    {0x3A, {0x55}, 1, 0},
    {0x21, {}, 0, 0},
    {0x36, {0x08}, 1, 0},
    {0xD5, {0x00}, 1, 0},
    {0xB1, {0x22}, 1, 0},
    {0xC8, {0x38}, 1, 0},
    {0xCB, {0x1C}, 1, 0},
    {0xC9, {0x1A}, 1, 0},
    {0xCA, {0x1A}, 1, 0},
    {0xB7, {0x5A, 0x41, 0x11, 0x19}, 4, 0},
    {0xE4, {0x04, 0x08, 0x11, 0x06, 0x12, 0x07, 0x3A, 0x76, 0x47, 0x07, 0x0F, 0x0A, 0x11, 0x19, 0x05}, 15, 0},
    {0xE5, {0x02, 0x03, 0x07, 0x06, 0x12, 0x07, 0x36, 0x5F, 0x48, 0x06, 0x10, 0x0C, 0x16, 0x14, 0x09}, 15, 0},
    {0x11, {}, 0, 120},
    {0x29, {}, 0, 120},
};

static esp_lcd_panel_io_handle_t s_panel_io;
static esp_lcd_panel_handle_t s_panel;
static SemaphoreHandle_t s_lock;
/* Async SPI color-transfer completion. esp_lcd_panel_io_spi enqueues
 * each band's DMA and returns immediately; the band buffer must not be
 * rewritten until the transfer actually finishes. The trans-done
 * callback signals a counting semaphore that bsp_display_blit waits on
 * before reusing `band`. Each draw_bitmap of one band produces exactly
 * one color-trans-done callback, so blit waits exactly once per band and
 * the semaphore count is drained on entry and on any error path (a
 * leftover token would be mistaken for the next band's completion). */
static SemaphoreHandle_t s_tx_done_sem;

static bool lcd_color_trans_done(esp_lcd_panel_io_handle_t io,
                                 esp_lcd_panel_io_event_data_t *edata,
                                 void *user_ctx)
{
    (void)io; (void)edata; (void)user_ctx;
    BaseType_t hi = pdFALSE;
    if (s_tx_done_sem != NULL) {
        xSemaphoreGiveFromISR(s_tx_done_sem, &hi);
    }
    return hi == pdTRUE;
}

/* Drop leftover completion tokens so a stale one cannot be mistaken for a
 * transfer that has not started yet (prior timeout / error path). */
static void drain_tx_done(void)
{
    if (s_tx_done_sem == NULL) return;
    while (xSemaphoreTake(s_tx_done_sem, 0) == pdTRUE) {
    }
}


/* --- AW9523 / FT6336 helpers (I2C1, addrs 0x58 and 0x38) -------------- */
static esp_err_t i2c_add(uint8_t addr, i2c_master_dev_handle_t *dev)
{
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = 100000,
    };
    return i2c_master_bus_add_device(bsp_i2c_bus(), &cfg, dev);
}

static esp_err_t aw9523_reset_lcd(void)
{
    i2c_master_dev_handle_t aw = NULL;
    esp_err_t err = i2c_add(BSP_AW9523_ADDR, &aw);
    if (err != ESP_OK) return err;
    uint8_t low[] = {0x03, 0b10000001};   /* P1_1 low  */
    uint8_t high[] = {0x03, 0b10000011};  /* P1_1 high */
    err = i2c_master_transmit(aw, low, sizeof(low), pdMS_TO_TICKS(100));
    vTaskDelay(pdMS_TO_TICKS(20));
    if (err == ESP_OK) {
        err = i2c_master_transmit(aw, high, sizeof(high), pdMS_TO_TICKS(100));
    }
    vTaskDelay(pdMS_TO_TICKS(10));
    return err;
}

/* FT6336 firmware/vendor detection picks ILI9342E vs ILI9342C init. */
static bool is_ili9342e(void)
{
    i2c_master_dev_handle_t ft = NULL;
    if (i2c_add(0x38, &ft) != ESP_OK) {
        return false;
    }
    const uint8_t work_mode[] = {0x00, 0x00};
    uint8_t info[6] = {0};
    esp_err_t err = i2c_master_transmit(ft, work_mode, sizeof(work_mode), pdMS_TO_TICKS(100));
    if (err == ESP_OK) {
        const uint8_t reg = 0xA3;
        err = i2c_master_transmit_receive(ft, &reg, 1, info, sizeof(info), pdMS_TO_TICKS(100));
    }
    return err == ESP_OK && info[0] != 0 && info[5] != 0 &&
           info[3] == 0x12 && info[5] == 0x11;
}

/* ------------------------------------------------------------------ */
/* Public init                                                          */
/* ------------------------------------------------------------------ */
esp_err_t bsp_display_init(void)
{
    if (s_panel != NULL) {
        return ESP_OK;
    }
    /* SPI3 bus is shared with the SD card (SCK=36, MOSI=37, MISO/DC=35);
     * bsp_spi_bus_init owns the single bus initialisation. */
    bsp_spi_bus_init();
    esp_err_t err = ESP_OK;

    esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = BSP_LCD_SPI_CS,
        .dc_gpio_num = BSP_LCD_SPI_DC,
        /* Rust mipidsi uses SpiMode::_0; the C port was on mode 2 and the
         * panel latched data on the wrong edge. */
        .spi_mode = 0,
        .pclk_hz = 40 * 1000 * 1000,
        .trans_queue_depth = 2,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    err = esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &s_panel_io);
    if (err != ESP_OK) return err;

    /* Register the color-transfer-done callback so bsp_display_blit can
     * wait for each band's DMA before reusing the shared band buffer. */
    esp_lcd_panel_io_callbacks_t io_cbs = {
        .on_color_trans_done = lcd_color_trans_done,
    };
    err = esp_lcd_panel_io_register_event_callbacks(s_panel_io, &io_cbs, NULL);
    if (err != ESP_OK) return err;

    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = GPIO_NUM_NC,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
        .bits_per_pixel = 16,
    };
    err = esp_lcd_new_panel_ili9341(s_panel_io, &panel_config, &s_panel);
    if (err != ESP_OK) return err;
    err = esp_lcd_panel_reset(s_panel);
    if (err != ESP_OK) return err;
    err = aw9523_reset_lcd();
    if (err != ESP_OK) return err;
    err = esp_lcd_panel_init(s_panel);
    if (err != ESP_OK) return err;

    if (is_ili9342e()) {
        ESP_LOGI(TAG, "ILI9342E detected, applying panel init sequence");
        for (size_t i = 0; i < sizeof(s_ili9342e_cmds) / sizeof(s_ili9342e_cmds[0]); ++i) {
            const lcd_init_cmd_t *c = &s_ili9342e_cmds[i];
            err = esp_lcd_panel_io_tx_param(s_panel_io, c->command,
                                            c->data_size ? c->data : NULL,
                                            c->data_size);
            if (err != ESP_OK) return err;
            if (c->delay_ms) {
                vTaskDelay(pdMS_TO_TICKS(c->delay_ms));
            }
        }
    } else {
        ESP_LOGI(TAG, "Using ILI9342C default panel init");
    }

    err = esp_lcd_panel_invert_color(s_panel, true);
    if (err != ESP_OK) return err;
    err = esp_lcd_panel_disp_on_off(s_panel, true);
    if (err != ESP_OK) return err;
    err = bsp_power_set_backlight(60);
    if (err != ESP_OK) return err;
    bsp_spi_bus_lcd_mode();

    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_tx_done_sem = xSemaphoreCreateCounting(BAND_COUNT_MAX, 0);
    if (s_tx_done_sem == NULL) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "ILI9342 display ready (%dx%d)", BSP_LCD_WIDTH, BSP_LCD_HEIGHT);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Full frame blit                                                      */
/* ------------------------------------------------------------------ */
/* HW trace of the blit path: copy (band fill) time vs DMA-wait time,
 * plus a cumulative count of per-band DMA timeouts. One summary every
 * 32 blits; `to` is the running timeout total. */
static int64_t s_blit_copy_sum, s_blit_copy_max;
static int64_t s_blit_dma_sum, s_blit_dma_max;
static uint32_t s_blit_calls, s_blit_timeouts;

/* Shared band loop. `be_copy` selects how one band lands in `band`:
 * false = byte-swap native-LE canvas pixels (avatar face), true =
 * memcpy wire-order BE camera bytes. All lock / DMA-wait / error
 * handling is shared. */
static esp_err_t blit_spans(const uint16_t *frame, bool be_copy,
                            const uint16_t *x0, const uint16_t *x1,
                            bsp_display_should_blit_fn should_blit,
                            const char *tag)
{
    if (s_panel == NULL || s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (frame == NULL) return ESP_ERR_INVALID_ARG;
    bool full = (x0 == NULL || x1 == NULL);
    static uint16_t band[BSP_LCD_WIDTH * BAND_ROWS];

    xSemaphoreTake(s_lock, portMAX_DELAY);
    /* The caller may have decided to push outside the lock; re-check under
     * it so a stale camera frame cannot overwrite a face the avatar just
     * rendered after the camera exited preview mode. */
    if (should_blit != NULL && !should_blit()) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }

    drain_tx_done();

    bsp_spi_bus_lock();
    bsp_spi_bus_lcd_mode();
    esp_err_t ret = ESP_OK;
    int64_t yield_budget = 0;
    for (int bi = 0; bi < BAND_COUNT_MAX; ++bi) {
        int y0 = bi * BAND_ROWS;
        int rows = BSP_LCD_HEIGHT - y0 < BAND_ROWS ? BSP_LCD_HEIGHT - y0 : BAND_ROWS;
        int bx0 = 0, bx1 = BSP_LCD_WIDTH;
        if (!full) {
            int a = x0[bi], b = x1[bi];
            if (a < 0) a = 0;
            if (b > BSP_LCD_WIDTH) b = BSP_LCD_WIDTH;
            if (a >= b) continue;
            bx0 = a;
            bx1 = b;
        }
        int64_t t0 = esp_timer_get_time();
        /* Per-row copy: the band buffer is tightly packed (stride bx1-bx0)
         * while the frame row stride is BSP_LCD_WIDTH. be_copy: camera
         * RGB565X bytes are already wire order -> memcpy; else native-LE
         * canvas -> BE wire swap. */
        bsp_display_band_copy(band, frame, BSP_LCD_WIDTH, y0, rows, bx0, bx1,
                              be_copy);
        int64_t t1 = esp_timer_get_time();
        esp_err_t err = esp_lcd_panel_draw_bitmap(s_panel, bx0, y0, bx1,
                                                  y0 + rows, band);
        int64_t w0 = esp_timer_get_time();
        if (err == ESP_OK) {
            /* Wait for THIS band's DMA. One draw_bitmap -> one
             * color-trans-done, so the wait is unconditional (no
             * in-flight flag: an ISR that runs before the check would
             * leave a stale token the next band would consume too
             * early, shifting 8 rows). */
            if (xSemaphoreTake(s_tx_done_sem, pdMS_TO_TICKS(BLIT_TX_TIMEOUT_MS))
                    != pdTRUE) {
                drain_tx_done();
                ESP_LOGE(TAG, "draw_bitmap x=%d..%d y=%d tx timeout", bx0, bx1, y0);
                s_blit_timeouts++;
                ret = ESP_ERR_TIMEOUT;
                break;
            }
        } else {
            drain_tx_done();
            ESP_LOGE(TAG, "draw_bitmap x=%d..%d y=%d failed: %s",
                     bx0, bx1, y0, esp_err_to_name(err));
            ret = err;
            break;
        }
        int64_t w1 = esp_timer_get_time();
        int64_t copy_us = t1 - t0;
        int64_t dma_us = w1 - w0;
        s_blit_copy_sum += copy_us;
        s_blit_dma_sum += dma_us;
        if (copy_us > s_blit_copy_max) s_blit_copy_max = copy_us;
        if (dma_us > s_blit_dma_max) s_blit_dma_max = dma_us;
        yield_budget += copy_us + dma_us;
        if (yield_budget >= BLIT_YIELD_BUDGET_US) {
            yield_budget = 0;
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
    bsp_spi_bus_unlock();
    xSemaphoreGive(s_lock);
    if (ret == ESP_OK && ++s_blit_calls % 32 == 0) {
        /* copy/dma: average per-blit total; bandmax: worst single band of
         * copy then dma; to: cumulative per-band timeouts. */
        HW_LOGI("display",
                "blit[%s] copy=%lus dma=%lus bandmax %lus/%lus to=%lu",
                tag,
                (unsigned long)(s_blit_copy_sum / 32),
                (unsigned long)(s_blit_dma_sum / 32),
                (unsigned long)s_blit_copy_max,
                (unsigned long)s_blit_dma_max,
                (unsigned long)s_blit_timeouts);
        s_blit_copy_sum = s_blit_copy_max = 0;
        s_blit_dma_sum = s_blit_dma_max = 0;
    }
    return ret;
}

/* Push one full 320x240 RGB565 frame in panel-native little-endian u16
 * (the avatar canvas): the band loop swaps each pixel to wire order. */
esp_err_t bsp_display_blit(const uint16_t *frame)
{
    return blit_spans(frame, false, NULL, NULL, NULL, "sw");
}

/* Push one full 320x240 RGB565 frame whose bytes are ALREADY wire
 * (big-endian) order — i.e. the GC0308 RGB565X mmap buffer: memcpy into
 * the band, no per-pixel conversion, no intermediate buffer. `frame_be`
 * must hold BSP_LCD_WIDTH*BSP_LCD_HEIGHT*2 bytes and be 2-byte aligned.
 * `should_blit` (may be NULL) is re-checked inside the display lock so a
 * caller whose mode flipped off between its check and the push withdraws
 * the frame (returns ESP_ERR_INVALID_STATE) instead of overwriting the
 * display. */
esp_err_t bsp_display_blit_be(const uint8_t *frame_be,
                              bsp_display_should_blit_fn should_blit)
{
    if (frame_be == NULL) return ESP_ERR_INVALID_ARG;
    return blit_spans((const uint16_t *)(const void *)frame_be, true, NULL,
                      NULL, should_blit, "be");
}

/* Push only the dirty bands of a 320x240 native-LE RGB565 frame. `x0`/`x1`
 * are per-band half-open x-spans (`[x0[i], x1[i])`, one per band); a band
 * with `x0[i] >= x1[i]` is skipped. NULL spans push the full frame. */
esp_err_t bsp_display_blit_bands(const uint16_t *frame, const uint16_t *x0,
                                 const uint16_t *x1)
{
    return blit_spans(frame, false, x0, x1, NULL, "dirty");
}
