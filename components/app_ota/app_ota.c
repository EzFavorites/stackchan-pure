#include "app_ota.h"
#include "app_boot.h"

#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string.h>

#include "sdkconfig.h"

#ifndef CONFIG_APP_OTA_PUBLIC_KEY
#define CONFIG_APP_OTA_PUBLIC_KEY ""
#endif

/* TweetNaCl (public domain) + streaming Ed25519 verify. */
extern int sc_ed25519_verify(const unsigned char *sig, const unsigned char *msg,
                             unsigned long long mlen, const unsigned char *pk);

static const char *TAG = "app/ota";

#define OTA_RTC_MAGIC 0x4F544154u /* "OTAT" */

/* Safety ceiling on the supervisor stale-escalation hold opened around the
 * verify + flash stream: comfortably above the worst-case 4 MiB verify+write
 * (~15 s) yet short enough that a genuinely stuck flash path is escalated
 * again once the window lapses. */
#define OTA_HEALTH_HOLD_MS 30000u

typedef struct {
    uint32_t magic;
    uint8_t state;      /* 0 unknown, 1 confirmed, 2 trial */
    uint8_t trial_slot; /* slot the trial image lives in */
    uint8_t prev_slot;  /* slot to roll back to */
    uint8_t pad;
} ota_rtc_t;

static RTC_NOINIT_ATTR ota_rtc_t s_ota_rtc;

static app_ota_image_t s_image = APP_OTA_IMG_UNKNOWN;
static int s_running_slot = -1;
static uint8_t s_pubkey[32];
static bool s_pubkey_valid;
static bool s_pubkey_parsed;

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool load_pubkey(void)
{
    if (s_pubkey_parsed) return s_pubkey_valid;
    s_pubkey_parsed = true;
    const char *hex = CONFIG_APP_OTA_PUBLIC_KEY;
    if (hex == NULL || strlen(hex) != 64) return false;
    for (int i = 0; i < 32; ++i) {
        int hi = hex_nibble(hex[i * 2]);
        int lo = hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        s_pubkey[i] = (uint8_t)((hi << 4) | lo);
    }
    s_pubkey_valid = true;
    return true;
}

bool app_ota_enabled(void)
{
    return load_pubkey();
}

app_ota_image_t app_ota_boot_image(void)
{
    return s_image;
}

int app_ota_running_slot(void)
{
    return s_running_slot;
}

static int slot_of(const esp_partition_t *p)
{
    if (p == NULL) return -1;
    int s = (int)p->subtype - (int)ESP_PARTITION_SUBTYPE_APP_OTA_MIN;
    return (s >= 0 && s <= 1) ? s : -1;
}

void app_ota_check_boot_image(bool crashed_last_boot)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    s_running_slot = slot_of(run);
    if (s_running_slot < 0) {
        s_image = APP_OTA_IMG_UNKNOWN;
        ESP_LOGW(TAG, "ota: no OTA partition layout; boot-image check skipped");
        return;
    }

    bool rtc_trial = (s_ota_rtc.magic == OTA_RTC_MAGIC &&
                      s_ota_rtc.state == 2 &&
                      s_ota_rtc.trial_slot == (uint8_t)s_running_slot);
    /* Bootloader-side trial state: with CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
     * esp_ota_set_boot_partition writes ESP_OTA_IMG_NEW and the bootloader
     * promotes it to PENDING_VERIFY on the first boot (and marks it ABORTED
     * on the next boot if the app never confirmed). */
    esp_ota_img_states_t idf_state = ESP_OTA_IMG_UNDEFINED;
    bool idf_trial = run != NULL &&
                     esp_ota_get_state_partition(run, &idf_state) == ESP_OK &&
                     (idf_state == ESP_OTA_IMG_NEW ||
                      idf_state == ESP_OTA_IMG_PENDING_VERIFY);
    bool trial = rtc_trial || idf_trial;
    if (trial) {
        if (crashed_last_boot) {
            ESP_LOGE(TAG, "ota: update panicked during its trial; rolling back");
            if (rtc_trial) {
                const esp_partition_t *prev = esp_partition_find_first(
                    ESP_PARTITION_TYPE_APP,
                    (esp_partition_subtype_t)(ESP_PARTITION_SUBTYPE_APP_OTA_MIN + s_ota_rtc.prev_slot),
                    NULL);
                uint8_t prev_slot = s_ota_rtc.prev_slot;
                s_ota_rtc.magic = 0;
                s_ota_rtc.state = 0;
                if (prev != NULL && prev_slot != (uint8_t)s_running_slot) {
                    esp_err_t err = esp_ota_set_boot_partition(prev);
                    if (err == ESP_OK) {
                        esp_restart();
                    }
                    ESP_LOGE(TAG, "ota: rollback failed (%s); staying on this image",
                             esp_err_to_name(err));
                } else {
                    ESP_LOGE(TAG, "ota: rollback failed (previous slot missing); staying on this image");
                }
            } else {
                /* No RTC trial record (cold boot): let IDF mark this slot
                 * invalid and reboot into the other slot. */
                esp_err_t err = esp_ota_mark_app_invalid_rollback_and_reboot();
                ESP_LOGE(TAG, "ota: rollback failed (%s); staying on this image",
                         esp_err_to_name(err));
            }
        }
        s_image = APP_OTA_IMG_TRIAL;
        ESP_LOGI(TAG, "ota: running slot %d (trial)", s_running_slot);
        return;
    }

    if (s_ota_rtc.magic != OTA_RTC_MAGIC) {
        s_ota_rtc.magic = OTA_RTC_MAGIC;
    }
    s_ota_rtc.state = 1;
    s_image = APP_OTA_IMG_CONFIRMED;
    /* Confirm in otadata as well: a bootloader rollback (or a trial boot
     * whose RTC mark was lost) lands on a slot whose otadata entry is still
     * PENDING_VERIFY; without this the bootloader marks that slot ABORTED on
     * the next reset. No-op when the entry is already VALID. */
    esp_err_t cerr = esp_ota_mark_app_valid_cancel_rollback();
    ESP_LOGI(TAG, "ota: running slot %d (confirmed)%s", s_running_slot,
             cerr == ESP_OK ? "" : " (otadata confirm failed)");
}

static void trial_confirm_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(APP_OTA_TRIAL_WINDOW_MS));
    if (s_ota_rtc.magic == OTA_RTC_MAGIC && s_ota_rtc.state == 2) {
        s_ota_rtc.state = 1;
    }
    s_image = APP_OTA_IMG_CONFIRMED;
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ota: otadata confirm failed: %s", esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "ota: trial passed; running slot marked valid");
    vTaskDelete(NULL);
}

void app_ota_confirm_after_trial(void)
{
    if (s_image != APP_OTA_IMG_TRIAL) return;
    BaseType_t ok = xTaskCreate(trial_confirm_task, "ota_trial", 4096, NULL, 2, NULL);
    if (ok != pdPASS) {
        ESP_LOGW(TAG, "ota: trial-confirm task failed to start; slot left in trial");
    }
}

static uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

app_ota_result_t app_ota_perform_update(const uint8_t *body, size_t len)
{
    if (!load_pubkey()) {
        return APP_OTA_DISABLED;
    }
    if (len < APP_OTA_HEADER_LEN + APP_OTA_SIGNATURE_LEN) {
        ESP_LOGW(TAG, "ota: image rejected (too short: %u)", (unsigned)len);
        return APP_OTA_BAD_IMAGE;
    }
    if (memcmp(body, "SCFW", 4) != 0) {
        ESP_LOGW(TAG, "ota: image rejected (bad magic)");
        return APP_OTA_BAD_IMAGE;
    }
    uint32_t version = rd_be32(body + 4);
    if (version != 1) {
        ESP_LOGW(TAG, "ota: image rejected (unsupported version %lu)", (unsigned long)version);
        return APP_OTA_BAD_IMAGE;
    }
    uint32_t declared = rd_be32(body + 8);
    uint32_t available = (uint32_t)(len - APP_OTA_HEADER_LEN - APP_OTA_SIGNATURE_LEN);
    if (declared > APP_OTA_MAX_PAYLOAD_BYTES || declared != available) {
        ESP_LOGW(TAG, "ota: image rejected (length declared=%lu available=%lu)",
                 (unsigned long)declared, (unsigned long)available);
        return APP_OTA_BAD_IMAGE;
    }
    const uint8_t *payload = body + APP_OTA_HEADER_LEN;
    const uint8_t *sig = payload + declared;

    /* Hold the supervisor's stale-channel escalation across the whole
     * verify + flash window (see app_boot.h). Both the ed25519 verify
     * (CPU-bound here on the httpd task, ~3 s at 2.4 MB, up to ~5 s at the
     * 4 MiB cap) and the esp_ota stream below keep the highest-priority
     * runnable task busy without blocking, so the priority-3 input/mdns
     * channels legitimately stop beating for a few seconds. Left
     * unguarded the supervisor counts two consecutive 2 s stale windows and
     * issues a fault=1 controlled reset mid-OTA — the exact regression.
     * RWDT and the IDF task WDT keep feeding/arming so a real hang is still
     * caught, and the hold self-expires after OTA_HEALTH_HOLD_MS. */
    app_boot_hold_health_enforcement(OTA_HEALTH_HOLD_MS, "ota update");

    if (sc_ed25519_verify(sig, payload, declared, s_pubkey) != 0) {
        ESP_LOGW(TAG, "ota: signature verification failed");
        app_boot_release_health_enforcement();
        return APP_OTA_BAD_SIGNATURE;
    }
    ESP_LOGI(TAG, "ota: signature verified, payload %lu bytes — streaming to inactive slot",
             (unsigned long)declared);

    app_ota_result_t res = APP_OTA_FLASH_ERROR;
    const esp_partition_t *target = NULL;
    esp_ota_handle_t handle = 0;
    esp_err_t err = ESP_OK;
    const size_t chunk = 4096;
    if (s_running_slot < 0) {
        const esp_partition_t *run = esp_ota_get_running_partition();
        s_running_slot = slot_of(run);
    }
    target = esp_ota_get_next_update_partition(NULL);
    if (target == NULL) {
        ESP_LOGE(TAG, "ota: no inactive OTA partition");
        goto ota_done;
    }
    if (declared > target->size) {
        ESP_LOGE(TAG, "ota: payload %lu exceeds slot size %lu",
                 (unsigned long)declared, (unsigned long)target->size);
        goto ota_done;
    }

    err = esp_ota_begin(target, declared, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ota: esp_ota_begin failed: %s", esp_err_to_name(err));
        goto ota_done;
    }
    /* Every 16 KiB streamed, block for one tick. Each esp_ota_write()
     * flashes with the cache off, which stalls BOTH cores for the
     * erase/program burst (~5-100 ms per 4 KiB), and the httpd task (prio
     * tskIDLE_PRIORITY+5, above app_sup/input/mdns) otherwise runs the
     * whole ~3 s stream back-to-back with no scheduler point. app_sup is a
     * subscribed TWDT task: when it cannot run for CONFIG_ESP_TASK_WDT_
     * TIMEOUT_S (4 s) the IDF task watchdog aborts on the starved IDLE1,
     * and the priority-3 input/mdns tasks go two consecutive 2 s windows
     * stale -> app-supervisor fault=1 controlled reset. The 1-tick block
     * re-opens the cache and yields the core long enough for app_sup (which
     * resets the task WDT every tick) and input/mdns to run again, so
     * neither the 4 s task-watchdog nor the 2 s stale window can elapse.
     * The added ~150 x 1 ms for a 2.4 MB image is negligible against flash
     * write time. Keep this on the INTERNAL-stack httpd task: esp_ota_*
     * disables the flash cache and must not run on a PSRAM-stack task
     * (docs/MEMORY.md §5.0). */
    const size_t feed_every = 16u * 1024u;
    size_t since_feed = 0;
    for (size_t off = 0; off < declared; off += chunk) {
        size_t n = declared - off;
        if (n > chunk) n = chunk;
        err = esp_ota_write(handle, payload + off, n);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ota: esp_ota_write failed at %u: %s",
                     (unsigned)off, esp_err_to_name(err));
            esp_ota_abort(handle);
            goto ota_done;
        }
        since_feed += n;
        if (since_feed >= feed_every) {
            vTaskDelay(pdMS_TO_TICKS(1)); /* scheduler point: app_sup + input/mdns run */
            since_feed = 0;
        }
    }
    err = esp_ota_end(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ota: esp_ota_end failed: %s", esp_err_to_name(err));
        goto ota_done;
    }
    err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ota: esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        goto ota_done;
    }

    int new_slot = slot_of(target);
    s_ota_rtc.magic = OTA_RTC_MAGIC;
    s_ota_rtc.state = 2;
    s_ota_rtc.trial_slot = (uint8_t)(new_slot >= 0 ? new_slot : 0);
    s_ota_rtc.prev_slot = (uint8_t)(s_running_slot >= 0 ? s_running_slot : 0);
    ESP_LOGI(TAG, "ota: flush done; new slot armed for a trial boot");
    res = APP_OTA_OK;

ota_done:
    app_boot_release_health_enforcement();
    return res;
}
