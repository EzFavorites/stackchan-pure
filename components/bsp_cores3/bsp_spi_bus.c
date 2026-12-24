#include "bsp_spi_bus.h"

#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

static const char *TAG = "bsp/spibus";

#define SHARED_SPI_HOST SPI3_HOST
#define SHARED_SPI_MOSI GPIO_NUM_37
#define SHARED_SPI_MISO GPIO_NUM_35
#define SHARED_SPI_SCLK GPIO_NUM_36
#define SHARED_SPI_DC   GPIO_NUM_35
#define SHARED_SPI_MAX_TRANSFER (320 * 240 * 2)

static SemaphoreHandle_t s_lock;
static bool s_bus_ready;

void bsp_spi_bus_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateRecursiveMutex();
    }
    if (s_bus_ready) return;

    spi_bus_config_t buscfg = {
        .mosi_io_num = SHARED_SPI_MOSI,
        .miso_io_num = SHARED_SPI_MISO,
        .sclk_io_num = SHARED_SPI_SCLK,
        .quadwp_io_num = GPIO_NUM_NC,
        .quadhd_io_num = GPIO_NUM_NC,
        .max_transfer_sz = SHARED_SPI_MAX_TRANSFER,
    };
    esp_err_t err = spi_bus_initialize(SHARED_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "SPI3 shared bus init failed: %s", esp_err_to_name(err));
        return;
    }
    s_bus_ready = true;
    /* Keep GPIO35's input buffer live so the SPI peripheral can sample SD
     * MISO when the card drives the line. */
    gpio_input_enable(SHARED_SPI_DC);
    ESP_LOGI(TAG, "shared SPI3 bus ready (SCK=36 MOSI=37 MISO/DC=35)");
}

void bsp_spi_bus_lock(void)
{
    if (s_lock == NULL) bsp_spi_bus_init();
    if (s_lock != NULL) xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
}

void bsp_spi_bus_unlock(void)
{
    if (s_lock != NULL) xSemaphoreGiveRecursive(s_lock);
}

void bsp_spi_bus_sd_mode(void)
{
    /* Output driver off; pin floats so the SD card drives MISO. Input
     * buffer stays enabled for the SPI3 MISO matrix path. */
    gpio_set_direction(SHARED_SPI_DC, GPIO_MODE_INPUT);
    gpio_input_enable(SHARED_SPI_DC);
}

void bsp_spi_bus_lcd_mode(void)
{
    /* Output driver back on; the output latch keeps the LCD's last DC
     * level across the SD excursion. */
    gpio_set_direction(SHARED_SPI_DC, GPIO_MODE_INPUT_OUTPUT);
    gpio_input_enable(SHARED_SPI_DC);
}
