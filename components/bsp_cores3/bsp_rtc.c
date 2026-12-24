#include "bsp_cores3.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>

/*
 * BM8563 / PCF8563 real-time clock on the shared I2C1 bus (0x51).
 * Ported from crates/bm8563/src/lib.rs:
 *   - Control_1 / Control_2 zeroed at init (RTC running, IRQs off)
 *   - 7-byte burst at 0x02: sec, min, hour, day, weekday, month+century, year
 *   - BCD fields; VL flag is bit 7 of the seconds byte.
 */

static const char *TAG = "bsp/rtc";

#define BM8563_ADDR       0x51
#define REG_CONTROL_1     0x00
#define REG_CONTROL_2     0x01
#define REG_VL_SECONDS    0x02

static i2c_master_dev_handle_t s_rtc;

static uint8_t bcd_to_u8(uint8_t bcd, uint8_t mask)
{
    uint8_t m = bcd & mask;
    return (uint8_t)(((m >> 4) * 10) + (m & 0x0F));
}

static uint8_t u8_to_bcd(uint8_t v)
{
    if (v > 99) v = 99;
    return (uint8_t)(((v / 10) << 4) | (v % 10));
}

static esp_err_t rtc_write_reg(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = {reg, val};
    return i2c_master_transmit(s_rtc, buf, sizeof(buf), pdMS_TO_TICKS(100));
}

esp_err_t bsp_rtc_init(void)
{
    if (s_rtc != NULL) return ESP_OK;
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BM8563_ADDR,
        .scl_speed_hz = 100000,
    };
    esp_err_t err = i2c_master_bus_add_device(bsp_i2c_bus(), &cfg, &s_rtc);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "BM8563 add_device failed: %s", esp_err_to_name(err));
        return err;
    }
    err = rtc_write_reg(REG_CONTROL_1, 0x00);
    if (err == ESP_OK) err = rtc_write_reg(REG_CONTROL_2, 0x00);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "BM8563 init failed: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t bsp_rtc_read(bsp_datetime_t *out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    if (s_rtc == NULL) return ESP_ERR_INVALID_STATE;
    uint8_t reg = REG_VL_SECONDS;
    uint8_t buf[7] = {0};
    esp_err_t err = i2c_master_transmit_receive(s_rtc, &reg, 1, buf, sizeof(buf),
                                                pdMS_TO_TICKS(100));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "BM8563 read failed: %s", esp_err_to_name(err));
        return err;
    }
    if ((buf[0] & 0x80) != 0) {
        ESP_LOGW(TAG, "BM8563 voltage-low flag set; RTC time unreliable");
        return ESP_ERR_INVALID_STATE;
    }
    out->seconds = bcd_to_u8(buf[0], 0x7F);
    out->minutes = bcd_to_u8(buf[1], 0x7F);
    out->hours = bcd_to_u8(buf[2], 0x3F);
    out->day = bcd_to_u8(buf[3], 0x3F);
    out->weekday = (uint8_t)(buf[4] & 0x07);
    uint8_t month_century = buf[5];
    out->month = bcd_to_u8(month_century, 0x1F);
    uint16_t year_two = bcd_to_u8(buf[6], 0xFF);
    /* CENTURY bit = 1 → 1900s, clear → 2000s (same as the Rust driver). */
    out->year = (uint16_t)(((month_century & 0x80) ? 1900 : 2000) + year_two);
    return ESP_OK;
}

esp_err_t bsp_rtc_write(const bsp_datetime_t *dt)
{
    if (dt == NULL) return ESP_ERR_INVALID_ARG;
    if (s_rtc == NULL) return ESP_ERR_INVALID_STATE;
    uint8_t buf[8];
    buf[0] = REG_VL_SECONDS;
    buf[1] = u8_to_bcd(dt->seconds);
    buf[2] = u8_to_bcd(dt->minutes);
    buf[3] = u8_to_bcd(dt->hours);
    buf[4] = u8_to_bcd(dt->day);
    buf[5] = (uint8_t)(dt->weekday & 0x07);
    uint8_t century = (dt->year < 2000) ? 0x80 : 0x00;
    buf[6] = (uint8_t)(century | u8_to_bcd(dt->month));
    buf[7] = u8_to_bcd((uint8_t)(dt->year % 100));
    return i2c_master_transmit(s_rtc, buf, sizeof(buf), pdMS_TO_TICKS(100));
}

/* Convert a Unix epoch (seconds) to a civil UTC datetime. Uses the
 * proleptic-Gregorian days-from-civil inverse (Howard Hinnant's
 * algorithm) — no libc gmtime dependency. */
static void epoch_to_utc(int64_t epoch, bsp_datetime_t *out)
{
    int64_t days = epoch / 86400;
    int64_t secs = epoch % 86400;
    if (secs < 0) { secs += 86400; days -= 1; }
    /* days_from_civil inverse: 1970-01-01 = day 0. */
    int64_t z = days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = (int64_t)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned d = doy - (153 * mp + 2) / 5 + 1;
    unsigned m = mp < 10 ? mp + 3 : mp - 9;
    y += (m <= 2) ? 1 : 0;
    out->year = (uint16_t)y;
    out->month = (uint8_t)m;
    out->day = (uint8_t)d;
    /* weekday: 1970-01-01 was Thursday. BM8563 weekday 0=Sun..6=Sat. */
    int64_t wd = (days + 4) % 7;
    if (wd < 0) wd += 7;
    out->weekday = (uint8_t)wd;
    out->hours = (uint8_t)(secs / 3600);
    out->minutes = (uint8_t)((secs % 3600) / 60);
    out->seconds = (uint8_t)(secs % 60);
}

esp_err_t bsp_rtc_set_epoch(int64_t epoch_secs)
{
    if (s_rtc == NULL) return ESP_ERR_INVALID_STATE;
    if (epoch_secs < 0) return ESP_ERR_INVALID_ARG;
    bsp_datetime_t dt;
    epoch_to_utc(epoch_secs, &dt);
    return bsp_rtc_write(&dt);
}
