#include "app_time.h"

#include "app_audio.h"
#include "app_health.h"
#include "app_settings.h"

#include <esp_log.h>
#include <esp_sntp.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>
#include <time.h>

/*
 * Time services mirroring crates/stackchan-firmware/src/{wallclock,net/sntp}.rs:
 *   - BM8563 is the persisted UTC clock; the boot log prints RTC UTC and
 *     (when time.tz resolves) the local wall-clock line.
 *   - SNTP (LWIP sntp client) queries time.sntp_servers on every Wi-Fi
 *     link-up, writes the synced UTC time into the BM8563 and re-syncs
 *     hourly (CONFIG_LWIP_SNTP_UPDATE_DELAY = 3600000).
 */

static const char *TAG = "app/time";

static bool s_synced;
static volatile bool s_link_up;
static volatile bool s_need_apply;
static TaskHandle_t s_task;
static char s_servers_cache[4][64];
static int s_server_count;

static bool is_leap(uint16_t year)
{
    return ((year % 4 == 0) && (year % 100 != 0)) || (year % 400 == 0);
}

static uint8_t days_in_month(uint16_t year, uint8_t month)
{
    static const uint8_t k_days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month == 2 && is_leap(year)) return 29;
    if (month < 1 || month > 12) return 30;
    return k_days[month - 1];
}

int app_time_tz_offset_minutes(const char *tz)
{
    if (tz == NULL || tz[0] == '\0') return INT_MIN;
    if (strcasecmp(tz, "UTC") == 0 || strcasecmp(tz, "Z") == 0) return 0;
    if (strncmp(tz, "Etc/GMT", 7) == 0) {
        const char *rest = tz + 7;
        int sign;
        if (rest[0] == '+') sign = -1;
        else if (rest[0] == '-') sign = 1;
        else return INT_MIN;
        const char *digits = rest + 1;
        if (digits[0] == '\0') return INT_MIN;
        for (const char *p = digits; *p; ++p) {
            if (*p < '0' || *p > '9') return INT_MIN;
        }
        long hours = strtol(digits, NULL, 10);
        if (hours < 0 || hours > 14) return INT_MIN;
        return sign * (int)hours * 60;
    }
    static const struct {
        const char *name;
        int minutes;
    } k_zones[] = {
        {"Asia/Tokyo", 9 * 60},
        {"Asia/Seoul", 9 * 60},
        {"Asia/Shanghai", 8 * 60},
        {"Asia/Singapore", 8 * 60},
        {"Asia/Hong_Kong", 8 * 60},
        {"Asia/Taipei", 8 * 60},
        {"Australia/Perth", 8 * 60},
        {"Asia/Kolkata", 5 * 60 + 30},
        {"Europe/London", 0},
        {"Europe/Paris", 60},
        {"Europe/Berlin", 60},
        {"Europe/Madrid", 60},
        {"Europe/Rome", 60},
        {"Europe/Amsterdam", 60},
        {"Africa/Lagos", 60},
        {"Africa/Casablanca", 60},
        {"Africa/Cairo", 2 * 60},
        {"Europe/Moscow", 3 * 60},
        {"America/New_York", -5 * 60},
        {"America/Toronto", -5 * 60},
        {"America/Chicago", -6 * 60},
        {"America/Mexico_City", -6 * 60},
        {"America/Denver", -7 * 60},
        {"America/Phoenix", -7 * 60},
        {"America/Los_Angeles", -8 * 60},
        {"America/Vancouver", -8 * 60},
        {"America/Anchorage", -9 * 60},
        {"Pacific/Honolulu", -10 * 60},
        {"Australia/Sydney", 10 * 60},
        {"Australia/Melbourne", 10 * 60},
        {"Pacific/Auckland", 12 * 60},
    };
    for (size_t i = 0; i < sizeof(k_zones) / sizeof(k_zones[0]); ++i) {
        if (strcmp(tz, k_zones[i].name) == 0) return k_zones[i].minutes;
    }
    return INT_MIN;
}

void app_time_format(const bsp_datetime_t *dt, char out[20])
{
    unsigned y = dt->year > 9999 ? 9999 : dt->year;
    unsigned m = dt->month > 99 ? 99 : dt->month;
    unsigned d = dt->day > 99 ? 99 : dt->day;
    unsigned h = dt->hours > 99 ? 99 : dt->hours;
    unsigned mi = dt->minutes > 99 ? 99 : dt->minutes;
    unsigned s = dt->seconds > 99 ? 99 : dt->seconds;
    out[0] = (char)('0' + (y / 1000) % 10);
    out[1] = (char)('0' + (y / 100) % 10);
    out[2] = (char)('0' + (y / 10) % 10);
    out[3] = (char)('0' + y % 10);
    out[4] = '-';
    out[5] = (char)('0' + (m / 10) % 10);
    out[6] = (char)('0' + m % 10);
    out[7] = '-';
    out[8] = (char)('0' + (d / 10) % 10);
    out[9] = (char)('0' + d % 10);
    out[10] = ' ';
    out[11] = (char)('0' + (h / 10) % 10);
    out[12] = (char)('0' + h % 10);
    out[13] = ':';
    out[14] = (char)('0' + (mi / 10) % 10);
    out[15] = (char)('0' + mi % 10);
    out[16] = ':';
    out[17] = (char)('0' + (s / 10) % 10);
    out[18] = (char)('0' + s % 10);
    out[19] = '\0';
}

void app_time_apply_offset(const bsp_datetime_t *utc, int offset_minutes,
                           bsp_datetime_t *out)
{
    if (offset_minutes == 0) {
        *out = *utc;
        return;
    }
    int total = (int)utc->hours * 60 + (int)utc->minutes + offset_minutes;
    int day_offset = total / 1440;
    int mins_of_day = total % 1440;
    if (mins_of_day < 0) {
        mins_of_day += 1440;
        day_offset -= 1;
    }
    bsp_datetime_t r = *utc;
    r.hours = (uint8_t)(mins_of_day / 60);
    r.minutes = (uint8_t)(mins_of_day % 60);
    int day = (int)utc->day + day_offset;
    while (day < 1) {
        if (r.month == 1) {
            r.month = 12;
            r.year--;
        } else {
            r.month--;
        }
        day += days_in_month(r.year, r.month);
    }
    while (day > (int)days_in_month(r.year, r.month)) {
        day -= days_in_month(r.year, r.month);
        if (r.month == 12) {
            r.month = 1;
            r.year++;
        } else {
            r.month++;
        }
    }
    r.day = (uint8_t)day;
    *out = r;
}

static void fill_from_tm(const struct tm *tm, bsp_datetime_t *out)
{
    out->year = (uint16_t)(tm->tm_year + 1900);
    out->month = (uint8_t)(tm->tm_mon + 1);
    out->day = (uint8_t)tm->tm_mday;
    out->weekday = (uint8_t)tm->tm_wday;
    out->hours = (uint8_t)tm->tm_hour;
    out->minutes = (uint8_t)tm->tm_min;
    out->seconds = (uint8_t)tm->tm_sec;
}

bool app_time_now_utc(bsp_datetime_t *out)
{
    if (out == NULL) return false;
    time_t now = time(NULL);
    /* Before the first SNTP sync the epoch clock reads 1970; fall back
     * to the battery-backed RTC instead of printing 1970 dates. */
    if (now > 1700000000) {
        struct tm tmv;
        gmtime_r(&now, &tmv);
        fill_from_tm(&tmv, out);
        return true;
    }
    return bsp_rtc_read(out) == ESP_OK;
}

bool app_time_now_local(bsp_datetime_t *out)
{
    bsp_datetime_t utc;
    if (!app_time_now_utc(&utc)) return false;
    int offset = 0;
    app_settings_t *cfg = (app_settings_t *)malloc(sizeof(app_settings_t));
    if (cfg != NULL) {
        if (app_settings_get(cfg) == ESP_OK) {
            int m = app_time_tz_offset_minutes(cfg->tz);
            if (m != INT_MIN) offset = m;
        }
        free(cfg);
    }
    app_time_apply_offset(&utc, offset, out);
    return true;
}

bool app_time_synced(void)
{
    return s_synced;
}

esp_err_t app_time_init(void)
{
    s_synced = false;
    (void)bsp_rtc_init();
    bsp_datetime_t dt;
    if (bsp_rtc_read(&dt) != ESP_OK) {
        ESP_LOGW(TAG, "BM8563: read failed; boot log will omit wall-clock");
        return ESP_OK;
    }
    char buf[20];
    app_time_format(&dt, buf);
    ESP_LOGI(TAG, "boot @ %s (RTC, UTC)", buf);

    app_settings_t *cfg = (app_settings_t *)malloc(sizeof(app_settings_t));
    if (cfg != NULL && app_settings_get(cfg) == ESP_OK) {
        int offset = app_time_tz_offset_minutes(cfg->tz);
        if (offset == INT_MIN) {
            ESP_LOGW(TAG, "wallclock: unknown tz %s — boot local-time line skipped", cfg->tz);
        } else if (offset != 0) {
            bsp_datetime_t local;
            app_time_apply_offset(&dt, offset, &local);
            char lbuf[20];
            app_time_format(&local, lbuf);
            ESP_LOGI(TAG, "boot @ %s (RTC, %s)", lbuf, cfg->tz);
        }
    }
    if (cfg != NULL) free(cfg);
    return ESP_OK;
}

/* --- SNTP ------------------------------------------------------------ */

static void load_servers(app_settings_t *cfg)
{
    s_server_count = 0;
    for (int i = 0; i < 4 && i < cfg->sntp_count; ++i) {
        if (cfg->sntp_servers[i][0] == '\0') continue;
        strlcpy(s_servers_cache[s_server_count], cfg->sntp_servers[i],
                sizeof(s_servers_cache[0]));
        s_server_count++;
    }
    if (s_server_count == 0) {
        strlcpy(s_servers_cache[0], "pool.ntp.org", sizeof(s_servers_cache[0]));
        s_server_count = 1;
    }
}

static void sntp_sync_cb(struct timeval *tv)
{
    time_t now = tv != NULL ? tv->tv_sec : time(NULL);
    struct tm tmv;
    gmtime_r(&now, &tmv);
    bsp_datetime_t dt;
    fill_from_tm(&tmv, &dt);
    esp_err_t err = bsp_rtc_write(&dt);
    s_synced = true;
    ESP_LOGI(TAG, "sntp: synced -> %04u-%02u-%02u %02u:%02u:%02u UTC (%s)",
             (unsigned)dt.year, (unsigned)dt.month, (unsigned)dt.day, (unsigned)dt.hours,
             (unsigned)dt.minutes, (unsigned)dt.seconds,
             err == ESP_OK ? "BM8563 written" : "BM8563 write failed");
}

static void start_sntp(void)
{
    if (esp_sntp_enabled()) {
        esp_sntp_stop();
    }
    app_settings_t *cfg = (app_settings_t *)malloc(sizeof(app_settings_t));
    if (cfg == NULL || app_settings_get(cfg) != ESP_OK) {
        if (cfg != NULL) {
            strlcpy(cfg->sntp_servers[0], "pool.ntp.org", sizeof(cfg->sntp_servers[0]));
            cfg->sntp_count = 1;
            load_servers(cfg);
        } else {
            s_server_count = 1;
            strlcpy(s_servers_cache[0], "pool.ntp.org", sizeof(s_servers_cache[0]));
        }
    } else {
        load_servers(cfg);
    }
    free(cfg);
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    for (int i = 0; i < s_server_count; ++i) {
        esp_sntp_setservername((u8_t)i, s_servers_cache[i]);
    }
    esp_sntp_set_time_sync_notification_cb(sntp_sync_cb);
    esp_sntp_init();
    ESP_LOGI(TAG, "sntp: started with %d server(s); first='%s'", s_server_count,
             s_servers_cache[0]);
}

static void time_task(void *arg)
{
    (void)arg;
    bool sntp_started = false;
    bool prev_link = false;
    bool first_link = true;

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(200));
        app_health_beat(APP_CH_TIME);

        if (s_need_apply) {
            s_need_apply = false;
            static char new_servers[4][64];
            app_settings_t *cfg = (app_settings_t *)malloc(sizeof(app_settings_t));
            if (cfg != NULL && app_settings_get(cfg) == ESP_OK) {
                int new_count = 0;
                for (int i = 0; i < 4 && i < cfg->sntp_count; ++i) {
                    if (cfg->sntp_servers[i][0] == '\0') continue;
                    strlcpy(new_servers[new_count], cfg->sntp_servers[i],
                            sizeof(new_servers[0]));
                    new_count++;
                }
                bool changed = new_count != s_server_count;
                for (int i = 0; i < new_count && !changed; ++i) {
                    if (strcmp(new_servers[i], s_servers_cache[i]) != 0) changed = true;
                }
                if (new_count == 0 && s_server_count == 1 &&
                    strcmp(s_servers_cache[0], "pool.ntp.org") == 0) {
                    changed = false;
                }
                if (changed && s_link_up) {
                    start_sntp();
                    sntp_started = true;
                }
            }
            if (cfg != NULL) free(cfg);
        }

        bool link = s_link_up;
        if (link && !sntp_started) {
            start_sntp();
            sntp_started = true;
        } else if (link && !prev_link && !first_link) {
            /* Re-query on every Wi-Fi reconnection (Rust link-up cadence). */
            if (esp_sntp_enabled()) {
                ESP_LOGI(TAG, "sntp: link up — re-syncing");
                esp_sntp_restart();
            }
        }
        if (link) first_link = false;
        prev_link = link;
    }
}

/* --- hourly chime (mirrors crates/stackchan-firmware/src/chime.rs) --- */
#define CHIME_TOP_WINDOW_SECS       5u
#define CHIME_WAIT_FOR_CLOCK_SECS   30u
#define CHIME_MIN_TRUSTED_YEAR      2025u
#define CHIME_TAG                   "chime"

uint32_t app_time_secs_until_top_of_hour(uint8_t minutes, uint8_t seconds)
{
    if (minutes == 0 && seconds == 0) return 3600u;
    uint32_t elapsed = (uint32_t)minutes * 60u + (uint32_t)seconds;
    return 3600u - elapsed;
}

bool app_time_within_top_of_hour(uint8_t minutes, uint8_t seconds)
{
    if (minutes == 0 && seconds <= CHIME_TOP_WINDOW_SECS) return true;
    if (minutes == 59 && seconds >= 60u - CHIME_TOP_WINDOW_SECS) return true;
    return false;
}

static void chime_task(void *arg)
{
    (void)arg;
    ESP_LOGI(CHIME_TAG, "chime: hourly chime enabled (window +/-%u s)",
             (unsigned)CHIME_TOP_WINDOW_SECS);
    for (;;) {
        bsp_datetime_t dt;
        if (bsp_rtc_read(&dt) != ESP_OK || dt.year < CHIME_MIN_TRUSTED_YEAR) {
            /* Wall clock not yet trustworthy (RTC VL flag or pre-SNTP year). */
            vTaskDelay(pdMS_TO_TICKS(CHIME_WAIT_FOR_CLOCK_SECS * 1000u));
            continue;
        }
        uint32_t secs = app_time_secs_until_top_of_hour(dt.minutes, dt.seconds);
        vTaskDelay(pdMS_TO_TICKS(secs * 1000u));

        bsp_datetime_t post;
        if (bsp_rtc_read(&post) != ESP_OK) {
            ESP_LOGW(CHIME_TAG, "chime: post-sleep RTC read failed; will resync");
            continue;
        }
        if (!app_time_within_top_of_hour(post.minutes, post.seconds)) {
            ESP_LOGW(CHIME_TAG, "chime: woke off-window at %02u:%02u:%02u; resyncing",
                     (unsigned)post.hours, (unsigned)post.minutes,
                     (unsigned)post.seconds);
            continue;
        }
        ESP_LOGI(CHIME_TAG, "chime: hour %02u:00 — emitting WakeChirp",
                 (unsigned)post.hours);
        char locale[16] = "en";
        app_settings_t *cfg = (app_settings_t *)malloc(sizeof(app_settings_t));
        if (cfg != NULL) {
            if (app_settings_get(cfg) == ESP_OK && cfg->speech_locale[0] != '\0') {
                strlcpy(locale, cfg->speech_locale, sizeof(locale));
            }
            free(cfg);
        }
        app_audio_play_phrase("wake_chirp", locale);
        /* Avoid a double-fire if we land slightly before :00:00. */
        vTaskDelay(pdMS_TO_TICKS((CHIME_TOP_WINDOW_SECS + 1u) * 1000u));
    }
}

esp_err_t app_time_start_chime(void)
{
    app_settings_t *cfg = (app_settings_t *)malloc(sizeof(app_settings_t));
    bool enabled = false;
    if (cfg != NULL) {
        if (app_settings_get(cfg) == ESP_OK) enabled = cfg->hourly_chime_enabled;
        free(cfg);
    }
    if (!enabled) {
        ESP_LOGI(CHIME_TAG, "chime: disabled in config — task exiting");
        return ESP_OK;
    }
    /* Stack to PSRAM (fallback INTERNAL) so BLE's 56 KiB boot reserve holds:
     * chime only plays audio; no flash write. */
    if (xTaskCreatePinnedToCoreWithCaps(chime_task, "chime", 4096, NULL, 3, NULL,
                                        tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (xTaskCreatePinnedToCoreWithCaps(chime_task, "chime", 4096, NULL, 3, NULL,
                                            tskNO_AFFINITY,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

esp_err_t app_time_start(void)
{
    if (s_task != NULL) return ESP_OK;
    /* Stack to PSRAM (fallback INTERNAL) so BLE's 56 KiB boot reserve holds:
     * time only syncs NTP and plays chimes; no flash write. */
    if (xTaskCreatePinnedToCoreWithCaps(time_task, "app_time", 4608, NULL, 3, &s_task,
                                        tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (xTaskCreatePinnedToCoreWithCaps(time_task, "app_time", 4608, NULL, 3, &s_task,
                                            tskNO_AFFINITY,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    }
    app_time_start_chime();
    return ESP_OK;
}

void app_time_notify_link(bool up)
{
    s_link_up = up;
}

void app_time_on_settings_changed(void)
{
    s_need_apply = true;
}
