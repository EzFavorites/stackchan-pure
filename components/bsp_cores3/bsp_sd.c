#include "bsp_sd.h"
#include "bsp_spi_bus.h"

#include <driver/gpio.h>
#include <driver/sdspi_host.h>
#include <driver/spi_master.h>
#include <esp_log.h>
#include <esp_vfs_fat.h>
#include <freertos/FreeRTOS.h>
#include <sdmmc_cmd.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *TAG = "bsp/sd";

/*
 * CoreS3 SD slot on the shared SPI3 bus (CS=GPIO4, SCK=GPIO36,
 * MOSI=GPIO37, MISO=GPIO35 which doubles as LCD DC). Mounted lazily and
 * shared by the upstream WiFi credential import, settings/runtime
 * persistence, crash/capture files. Mirrors
 * crates/stackchan-firmware/src/storage.rs + sd_spi.rs.
 */

#define SD_HOST      SPI3_HOST
#define SD_PIN_MISO  GPIO_NUM_35
#define SD_PIN_MOSI  GPIO_NUM_37
#define SD_PIN_SCK   GPIO_NUM_36
#define SD_PIN_CS    GPIO_NUM_4

static bool s_mounted;
static sdmmc_card_t *s_card;

/* Public lock helpers for direct file access outside this module
 * (web crash/capture/factory-reset paths). */
void bsp_sd_bus_begin(void)
{
    bsp_spi_bus_lock();
    bsp_spi_bus_sd_mode();
}

void bsp_sd_bus_end(void)
{
    bsp_spi_bus_lcd_mode();
    bsp_spi_bus_unlock();
}

/* Assumes the bus lock is held and GPIO35 is in SD MISO mode. */
static esp_err_t mount_locked(void)
{
    if (s_mounted) return ESP_OK;

    /* SPI3 is owned by bsp_spi_bus (shared with the LCD); callers must
     * have brought it up via bsp_spi_bus_init() before taking the bus. */
    esp_err_t err;

    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.host_id = SD_HOST;
    slot.gpio_cs = SD_PIN_CS;

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SD_HOST;
    host.max_freq_khz = 20000;

    esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 16 * 1024,
    };
    err = esp_vfs_fat_sdspi_mount(BSP_SD_MOUNT_POINT, &host, &slot, &mount_cfg, &s_card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SD mount failed: %s", esp_err_to_name(err));
        return err;
    }
    s_mounted = true;
    ESP_LOGI(TAG, "SD mounted at %s", BSP_SD_MOUNT_POINT);
    return ESP_OK;
}

esp_err_t bsp_sd_mount(void)
{
    if (s_mounted) return ESP_OK;
    bsp_spi_bus_init();
    bsp_sd_bus_begin();
    esp_err_t err = mount_locked();
    bsp_sd_bus_end();
    return err;
}

bool bsp_sd_mounted(void) { return s_mounted; }

esp_err_t bsp_sd_read_text(const char *path, char *buf, size_t cap, size_t *out_len)
{
    if (path == NULL || buf == NULL || cap < 2) return ESP_ERR_INVALID_ARG;
    bsp_spi_bus_init();
    bsp_sd_bus_begin();
    esp_err_t err = mount_locked();
    if (err != ESP_OK) {
        bsp_sd_bus_end();
        return err;
    }
    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        bsp_sd_bus_end();
        return ESP_ERR_NOT_FOUND;
    }
    size_t n = fread(buf, 1, cap - 1, fp);
    fclose(fp);
    buf[n] = '\0';
    if (out_len != NULL) *out_len = n;
    bsp_sd_bus_end();
    return ESP_OK;
}

esp_err_t bsp_sd_write_bytes_atomic(const char *path, const void *data, size_t len)
{
    if (path == NULL || (data == NULL && len > 0)) return ESP_ERR_INVALID_ARG;
    bsp_spi_bus_init();
    bsp_sd_bus_begin();
    esp_err_t err = mount_locked();
    if (err != ESP_OK) {
        bsp_sd_bus_end();
        return err;
    }

    /* Always stage to the same 8.3 short name as the Rust firmware. */
    FILE *fp = fopen(BSP_SD_STAGING_PATH, "wb");
    if (fp == NULL) {
        ESP_LOGW(TAG, "cannot create %s", BSP_SD_STAGING_PATH);
        bsp_sd_bus_end();
        return ESP_FAIL;
    }
    size_t written = (data != NULL && len > 0)
                         ? fwrite(data, 1, len, fp)
                         : 0;
    int flush_err = fflush(fp);
    fclose(fp);
    if (written != len || flush_err != 0) {
        ESP_LOGW(TAG, "staging write failed (%zu/%zu)", written, len);
        bsp_sd_bus_end();
        return ESP_FAIL;
    }

    if (rename(BSP_SD_STAGING_PATH, path) == 0) {
        ESP_LOGI(TAG, "wrote %s (%zu bytes)", path, len);
        bsp_sd_bus_end();
        return ESP_OK;
    }
    /* Some FATFS implementations refuse rename over an existing LFN. */
    if (unlink(path) == 0 && rename(BSP_SD_STAGING_PATH, path) == 0) {
        ESP_LOGI(TAG, "wrote %s (%zu bytes, replace)", path, len);
        bsp_sd_bus_end();
        return ESP_OK;
    }
    ESP_LOGW(TAG, "rename %s -> %s failed", BSP_SD_STAGING_PATH, path);
    bsp_sd_bus_end();
    return ESP_FAIL;
}

esp_err_t bsp_sd_write_text_atomic(const char *path, const char *text)
{
    if (path == NULL || text == NULL) return ESP_ERR_INVALID_ARG;
    return bsp_sd_write_bytes_atomic(path, text, strlen(text));
}

/* Open-or-create /sd/desktop/<char>/ and write <file> inside it.
 * Mirrors the Rust FirmwareStorage::write_desktop_file path. */
esp_err_t bsp_sd_write_desktop_file(const char *char_name,
                                    const char *file_name,
                                    const void *data, size_t len)
{
    if (char_name == NULL || file_name == NULL ||
        (data == NULL && len > 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    bsp_spi_bus_init();
    bsp_sd_bus_begin();
    esp_err_t err = mount_locked();
    if (err != ESP_OK) {
        bsp_sd_bus_end();
        return err;
    }
    char dir[128];
    snprintf(dir, sizeof(dir), "%s/desktop", BSP_SD_MOUNT_POINT);
    mkdir(dir, 0755);
    snprintf(dir, sizeof(dir), "%s/desktop/%s", BSP_SD_MOUNT_POINT, char_name);
    mkdir(dir, 0755);
    char path[256];
    snprintf(path, sizeof(path), "%s/desktop/%s/%s",
             BSP_SD_MOUNT_POINT, char_name, file_name);
    bsp_sd_bus_end();
    return bsp_sd_write_bytes_atomic(path, data, len);
}
