#include "app_audio.h"
#include "app_audio_debug.h"
#include "app_avatar.h"
#include "app_ble.h"
#include "app_blufi_ble.h"
#include "app_desktop_control.h"
#include "app_boot.h"
#include "app_camera.h"
#include "app_core.h"
#include "app_head.h"
#include "app_health.h"
#include "app_input.h"
#include "app_ota.h"
#include "app_mdns.h"
#include "app_mcp.h"
#include "app_runtime.h"
#include "app_sensors.h"
#include "app_settings.h"
#include "app_sidecar.h"
#include "app_time.h"
#include "app_web.h"
#include "bsp_cores3.h"
#include "bsp_sd.h"
#include "bsp_spi_bus.h"
#include "app_console.h"
#include "app_esp_now.h"
#include "app_rescue.h"
#include "app_wifi.h"
#include "app_wake_word.h"

#include <esp_err.h>
#include <esp_event.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <freertos/FreeRTOS.h>
#include <nvs_flash.h>
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "app/main";

/* Boot-time memory telemetry: one line at each subsystem boundary so a
 * low-internal-RAM regression is visible in the log without a debugger.
 * Called on the main task only, before the subsystems that allocate. */
static void log_internal_heap(const char *where)
{
    size_t internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t spiram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "mem[%s]: internal=%u KiB spiram=%u KiB",
             where, (unsigned)(internal / 1024), (unsigned)(spiram / 1024));
}

/* docs/MEMORY.md §4: optional heavy components must leave at least this
 * much internal RAM free for the control plane (httpd task, sockets,
 * WS state) and runtime headroom; below it the component is skipped. */
#define MEM_RESERVE_KIB 24u

/* BLE is the heavy exception: the esp32 BT controller (libbtdm_app, the
 * `emi` heap behind "BLE_INIT: Malloc failed" / assert emi.c 164) needs a
 * large INTERNAL|DMA|8BIT block at init, far more than the generic 24 KiB
 * reserve. Real unit at 96f117a: `mem[ble]: internal=39 KiB` then
 * "BLE_INIT: Malloc failed" -> "Guru Meditation: Interrupt wdt timeout on
 * CPU0" -> 3x recovery. BLE must be gated so the device still boots with
 * audio/wake_word/HTTP80 running; the threshold sits above the measured
 * 39 KiB failure with margin. BLE is deliberately NOT moved before
 * wake_word: WakeNet (esp-sr) needs its own large internal block, so
 * putting BLE first would starve the wake path on a normal boot. */
#define MEM_RESERVE_KIB_BLE 56u

/* Return true when the internal-RAM reserve still holds; otherwise log a
 * WARN, record a health event, and skip the optional component. Main task
 * only, called during boot before the component's own allocation. */
static bool mem_gate_reserve(const char *name, unsigned reserve_kib)
{
    size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if (free_internal >= (size_t)reserve_kib * 1024u) return true;
    char msg[96];
    snprintf(msg, sizeof(msg),
             "mem: skipped %s (%u KiB internal < %u KiB reserve)",
             name, (unsigned)(free_internal / 1024u), reserve_kib);
    ESP_LOGW(TAG, "%s", msg);
    app_health_record(APP_EVENT_WARN, msg);
    return false;
}

static bool mem_gate(const char *name)
{
    return mem_gate_reserve(name, MEM_RESERVE_KIB);
}

/* Supervisor pre-reset hook: release servo holding torque before a
 * controlled reset so a stalled head cannot keep drawing a current spike
 * across the reset edge (bounded by the BSP UART write timeouts). */
static void pre_reset_safe_stop(void)
{
    /* Release torque if the bus is up, and always cut the servo power
     * rail so a reset can never leave the servos energised. bsp_servo_set_
     * torque returns INVALID_STATE when never init'd — that's fine. */
    (void)bsp_servo_set_torque(false);
    (void)bsp_py32_set_servo_power(false);
}

static void on_wifi_state(bool connected, const char *ip)
{
    /* Safe to call before app_web/app_time/app_mdns init: each of these
     * only stores the link state and never touches hardware. */
    app_core_set_net_state(connected, ip);
    app_web_set_net_state(connected, ip);
    app_time_notify_link(connected);
    app_mdns_notify_link(connected, ip);
    ESP_LOGI(TAG, "net state: connected=%d ip=%s", (int)connected, ip != NULL ? ip : "0.0.0.0");
}

void app_main(void)
{
    /* Reliability first: drain the crash latch + boot mode before any
     * subsystem that could fault is brought up (mirrors Rust main.rs).
     * This also arms the independent RTC hardware watchdog (RWDT). */
    ESP_ERROR_CHECK(app_boot_init());
    bool recovery = app_boot_is_recovery();

    ESP_LOGI(TAG, "StackChan C firmware — P3b (reliability + system services)");

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    /* Initialise LWIP/tcpip stack before httpd. Without this, httpd_start
     * hits "tcpip_send_msg_wait_sem (Invalid mbox)" when SSID is empty and
     * the WiFi path (which used to init netif) is skipped. */
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* Health monitor has no hardware dependency: bring it up first so the
     * rescue server and supervisor can use it from the earliest moment. */
    ESP_ERROR_CHECK(app_health_init());

    /* Supervisor runs from here on so the RTC hardware watchdog is fed
     * through the rest of boot; staleness checks stay gated until
     * app_boot_mark_boot_complete(). */
    app_boot_set_pre_reset_hook(pre_reset_safe_stop);
    err = app_boot_start_supervisor();
    if (err != ESP_OK) ESP_LOGW(TAG, "supervisor start failed: %s", esp_err_to_name(err));

    /* Reachability-first boot order:
     *   1. rescue HTTP server (port 80 in recovery, 8081 in normal mode)
     *   2. settings (token, WiFi/mDNS config)
     *   3. WiFi + network watchdog
     * Only then do audio / display / servo / sensors come up. A hang or
     * failure in any of those can no longer take the device off the
     * network permanently: the rescue surface is already up and the RWDT
     * resets the chip if the main task wedges. */
    uint16_t rescue_port = recovery ? (uint16_t)CONFIG_APP_WEB_PORT
                                    : (uint16_t)CONFIG_APP_RESCUE_PORT;
    err = app_rescue_start(rescue_port);
    if (err != ESP_OK) ESP_LOGW(TAG, "rescue server init failed: %s", esp_err_to_name(err));

    /* Minimal board rails + shared SPI first: SD credential loading and
     * WiFi association depend on them. All non-fatal now (no asserts). */
    err = bsp_i2c_init();
    if (err != ESP_OK) ESP_LOGW(TAG, "i2c init failed: %s", esp_err_to_name(err));
    err = bsp_power_init();
    if (err != ESP_OK) ESP_LOGW(TAG, "power init failed: %s", esp_err_to_name(err));
    /* CoreS3 LCD + SD share SPI3 (SCK=36, MOSI=37, MISO/DC=35). */
    bsp_spi_bus_init();
    if (!recovery) {
        /* PY32 co-processor: servo-power gate (pin 0) + 12x WS2812 LED ring.
         * Skipped in Recovery so servo power stays off. */
        err = bsp_py32_init();
        if (err != ESP_OK) ESP_LOGW(TAG, "py32 init failed: %s", esp_err_to_name(err));
    }

    /* If the AXP2101 rails were not up at the first attempt (a transient
     * I2C NACK/timeout is recoverable), try once more now that PY32 had a
     * settling window — but BEFORE the SD/settings read, so a card that is
     * actually powered by a late-coming rail is not mounted cold and made to
     * time out. bsp_power_init is idempotent and retries internally. */
    if (!bsp_power_ready()) {
        err = bsp_power_init();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "power retry before settings failed: %s", esp_err_to_name(err));
        } else {
            ESP_LOGI(TAG, "power rails recovered on retry");
            /* PY32's servo-power/LED config may have missed a rail that was
             * still down; re-running init is idempotent and re-does the pin
             * config + lazy LED ensure now that the bus is proven up. */
            if (!recovery) {
                err = bsp_py32_init();
                if (err != ESP_OK) ESP_LOGW(TAG, "py32 re-init failed: %s", esp_err_to_name(err));
            }
        }
    }

    err = app_settings_init();
    if (err != ESP_OK) ESP_LOGW(TAG, "settings init failed: %s", esp_err_to_name(err));

    app_wifi_set_state_cb(on_wifi_state);
    bool wifi_ok = app_wifi_connect_blocking(10000);
    app_net_watch_start();

    /* Late power/SD recovery: if the AXP rails only came up after the first
     * settings read (transient I2C stall), re-mount the card and re-read the
     * RON now that power + WiFi association have given the rails time to
     * settle. This restores the persisted token / wake_word_enabled /
     * agent_sidecar_url / servo switch without requiring a reboot. It is a
     * no-op when settings already loaded or SD is still absent. */
    if (!app_settings_loaded()) {
        if (!bsp_power_ready()) {
            esp_err_t perr = bsp_power_init();
            if (perr != ESP_OK) {
                ESP_LOGW(TAG, "late power recovery failed: %s", esp_err_to_name(perr));
            }
        }
        if (bsp_power_ready()) {
            if (app_settings_reload() == ESP_OK) {
                ESP_LOGI(TAG, "settings recovered after late power/SD bring-up");
            }
        }
    }

    if (recovery) {
        /* Recovery is no longer an offline serial-only mode: the rescue
         * server + WiFi + net watchdog stay alive so the device remains
         * reachable while it diagnoses and (auto-recovery) retries normal
         * boot after APP_BOOT_RECOVERY_RETRY_MS. */
        ESP_LOGW(TAG, "recovery: network stack ready — rescue on port %u, WiFi %s (%s)",
                 (unsigned)rescue_port, wifi_ok ? "connected" : "offline",
                 app_wifi_ip_string());
        app_boot_run_recovery();
    }

    /* Non-essential subsystems are non-fatal: a missing/failed peripheral
     * must never abort the boot loop before the control plane exists.
     * Order per docs/MEMORY.md §4: the control plane (HTTP80/MCP/console/
     * time/mdns + its guard) starts FIRST, while internal RAM is still free,
     * so a peripheral or optional-component hang can no longer take the
     * device off the network. */
    log_internal_heap("start");
    err = app_time_init();
    if (err != ESP_OK) ESP_LOGW(TAG, "time init failed: %s", esp_err_to_name(err));
    err = app_web_init();
    if (err != ESP_OK) ESP_LOGW(TAG, "web init failed: %s", esp_err_to_name(err));
    err = app_mcp_init();
    if (err != ESP_OK) ESP_LOGW(TAG, "mcp init failed: %s", esp_err_to_name(err));
    err = app_console_init();
    if (err != ESP_OK) ESP_LOGW(TAG, "console init failed: %s", esp_err_to_name(err));
    err = app_time_start();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "time start failed: %s", esp_err_to_name(err));
        app_health_disable_channel(APP_CH_TIME);
    }
    /* P3b: mDNS responder + mimic follower (_stackchan._tcp). */
    err = app_mdns_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mdns init failed: %s", esp_err_to_name(err));
        app_health_disable_channel(APP_CH_MDNS);
    }
    /* Control-plane guard: probes GET /health on the main server every 4 s
     * and resets the chip if the httpd task stops answering. */
    app_web_start_guard();

    /* Required peripherals (all non-fatal, individually logged). */
    err = bsp_audio_init();
    if (err != ESP_OK) ESP_LOGW(TAG, "audio bsp init failed: %s", esp_err_to_name(err));
    err = app_audio_init();
    if (err != ESP_OK) ESP_LOGW(TAG, "audio init failed: %s", esp_err_to_name(err));

    /* P2b: load /sd/STACKCHAN.RON, apply persisted audio (non-fatal). */
    err = app_settings_apply_audio();
    if (err != ESP_OK) ESP_LOGW(TAG, "apply persisted audio failed: %s", esp_err_to_name(err));
    err = app_audio_debug_init();
    if (err != ESP_OK) ESP_LOGW(TAG, "audio debug init failed: %s", esp_err_to_name(err));

    /* Servo trims must be in place BEFORE app_head_init(): the head task's
     * first feedback read converts raw encoder counts to degrees using
     * them, and booting with the compile-time defaults would make the
     * planner anchor ~18° off on this unit (single big correction sweep). */
    {
        app_settings_t *hcfg = (app_settings_t *)malloc(sizeof(app_settings_t));
        /* Settings are "ok" only when a STACKCHAN.RON was actually read
         * from the SD. app_settings_get() returns ESP_OK with the
         * compile-time defaults even on an SD-less boot; the defaults carry
         * zero trims, so trusting get() alone would anchor the head at the
         * wrong pose on a unit whose persisted trims differ. Require the
         * persisted-confirm flag: the fail-safe below must actually run
         * when the RON is absent/unreadable. */
        bool cfg_ok = hcfg != NULL && app_settings_loaded() &&
                      app_settings_get(hcfg) == ESP_OK;
        if (!cfg_ok) {
            /* Fail-safe (settings unreadable: SD missing / init failed):
             * never raise the servo rail without a confirmed persisted
             * switch. Leave the servo bus off (BSP default rail LOW, no
             * UART driver) and log it so the audit trail explains a silent
             * head. The user can re-enable via the web UI once the control
             * plane is up. */
            app_head_set_enabled(false);
            esp_err_t perr = bsp_py32_set_servo_power(false);
            if (perr != ESP_OK && perr != ESP_ERR_INVALID_STATE) {
                ESP_LOGW(TAG, "servo power off failed: %s", esp_err_to_name(perr));
            }
            ESP_LOGW(TAG, "settings unreadable at boot: servo fail-safe OFF (rail down)");
            app_health_record(APP_EVENT_WARN,
                              "boot: settings unreadable — servo fail-safe off");
        } else {
            bsp_servo_set_trims(hcfg->pan_trim_deg, hcfg->tilt_trim_deg);
            /* Master servo switch must be known before app_head_init():
             * when off, init still brings the bus up read-only (torque
             * off) so the live encoder pose stays readable; when on it
             * also re-anchors and restores torque. */
            app_head_set_enabled(hcfg->servo_enabled);
            /* Raise the servo power rail from the persisted switch, AFTER
             * settings but BEFORE app_head_init(). The rail stays powered
             * even when disabled so app_head_init() can bring the bus up
             * read-only and the live encoder pose stays readable (the
             * owner's disabled semantics: no control / no torque, position
             * readable). When enabled it settles before the bus is
             * initialised. bsp_py32_init() already left it off. */
            esp_err_t perr = bsp_py32_set_servo_power(true);
            if (perr != ESP_OK) {
                /* Best-effort: a rail-raise failure must not stop boot,
                 * but log it for the device audit. */
                ESP_LOGW(TAG, "servo power on failed: %s", esp_err_to_name(perr));
            }
        }
        if (hcfg != NULL) free(hcfg);
    }

    /* P3b: persist the panic snapshot drained from the RTC latch to
     * /sd/CRASH.LOG (GET /crash surfaces it). */
    if (app_boot_crash_pending()) {
        const app_boot_info_t *bi = app_boot_info();
        char logbuf[640];
        app_boot_render_crash_log(logbuf, sizeof(logbuf));
        if (bsp_sd_mounted()) {
            if (bsp_sd_write_text_atomic(BSP_SD_CRASH_PATH, logbuf) == ESP_OK) {
                ESP_LOGW(TAG, "crash recovery: wrote %s", BSP_SD_CRASH_PATH);
            } else {
                ESP_LOGW(TAG, "crash recovery: SD write failed; message=%s", bi->crash_message);
            }
        } else {
            ESP_LOGW(TAG, "crash recovery: storage not mounted; message=%s", bi->crash_message);
        }
    }

    /* P3b: OTA trial/rollback check. A trial image that panicked or
     * brownout-reset rolls back to the previous slot. */
    {
        const app_boot_info_t *bi = app_boot_info();
        bool crashed = bi != NULL &&
                       (bi->crash_valid ||
                        bi->reset_reason == ESP_RST_PANIC ||
                        bi->reset_reason == ESP_RST_TASK_WDT ||
                        bi->reset_reason == ESP_RST_INT_WDT ||
                        bi->reset_reason == ESP_RST_BROWNOUT);
        app_ota_check_boot_image(crashed);
    }

    /* P3a: RUNTIME.RON (palette / mood / face geometry / head offsets). */
    err = app_runtime_init();
    if (err != ESP_OK) ESP_LOGW(TAG, "runtime init failed: %s", esp_err_to_name(err));

    /* P1 + P3a: servo + LCD are non-fatal so a panel/bus fault never takes
     * down the control plane. LCD is initialised BEFORE SD mount because
     * both share GPIO35/36/37 on SPI3/SPI2. */
    err = app_head_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "head init failed: %s", esp_err_to_name(err));
        app_health_disable_channel(APP_CH_HEAD);
    }
    err = bsp_display_init();
    if (err != ESP_OK) ESP_LOGW(TAG, "face init failed: %s", esp_err_to_name(err));
    app_health_record(APP_EVENT_LIFECYCLE, "boot: bsp + audio + head + face ready");

    /* P2a: sensor probing is fast; the slow BMI270 blob upload runs in the
     * sensor task so WiFi/Web are never delayed. */
    err = app_sensors_init();
    if (err != ESP_OK) ESP_LOGW(TAG, "sensors init failed: %s", esp_err_to_name(err));

    /* P3a: avatar state machine + render task, then core + sidecar. */
    err = app_avatar_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "avatar init failed: %s", esp_err_to_name(err));
        app_health_disable_channel(APP_CH_AVATAR);
    }
    err = app_core_init();
    if (err != ESP_OK) ESP_LOGW(TAG, "core init failed: %s", esp_err_to_name(err));
    err = app_sidecar_init();
    if (err != ESP_OK) ESP_LOGW(TAG, "sidecar init failed: %s", esp_err_to_name(err));
    err = app_input_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "input init failed: %s", esp_err_to_name(err));
        app_health_disable_channel(APP_CH_INPUT);
    }
    log_internal_heap("peripherals");

    /* Optional heavy components: each is only initialised while the
     * internal-RAM reserve (docs/MEMORY.md §4) still holds. A skip must
     * never touch HTTP 80 — the control plane already started above. */
    log_internal_heap("camera");
    if (mem_gate("camera")) {
        /* P3d: GC0308 camera capture/preview (non-fatal when absent). */
        err = app_camera_init();
        if (err != ESP_OK) ESP_LOGW(TAG, "camera init failed: %s", esp_err_to_name(err));
    }
    if (mem_gate("wake_word")) {
        err = app_wake_word_init();
        if (err != ESP_OK) ESP_LOGW(TAG, "wake word init failed: %s", esp_err_to_name(err));
    }
    if (mem_gate("esp_now")) {
        err = app_esp_now_init();
        if (err != ESP_OK) ESP_LOGW(TAG, "esp-now init failed: %s", esp_err_to_name(err));
    }
    log_internal_heap("ble");
    bool ble_up = false;
    if (mem_gate_reserve("ble", MEM_RESERVE_KIB_BLE)) {
        err = app_ble_init();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "ble init failed: %s", esp_err_to_name(err));
        } else {
            /* app_blufi_init() is void: it registers the RX callback on the
             * already-running NimBLE host and allocates nothing. */
            app_blufi_init();
            ble_up = true;
        }
    }
    /* Desktop command surface (status/owner/name/unpair/turn/push) consumes
     * NUS RX via the BLE inbound callback: only useful when BLE is up. */
    if (ble_up && mem_gate("desktop")) {
        err = app_desktop_control_start();
        if (err != ESP_OK) ESP_LOGW(TAG, "desktop ctrl start failed: %s", esp_err_to_name(err));
    }

    app_ota_confirm_after_trial();

    /* Boot is complete: enable the supervisor's task-staleness enforcement
     * and stop the boot-stall timer. */
    app_boot_mark_boot_complete();
    app_health_record(APP_EVENT_LIFECYCLE,
                      wifi_ok ? "boot: WiFi connected" : "boot: WiFi offline");
    log_internal_heap("boot complete");
    /* docs/MEMORY.md §3: at boot complete the control plane + supervisor
     * need >= 32 KiB internal free; below that is a regression the /health
     * endpoint surfaces too. The 16 KiB row is the runtime floor, not the
     * boot target. */
    {
        size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        if (free_internal < 32u * 1024u) {
            char msg[96];
            snprintf(msg, sizeof(msg),
                     "mem: boot complete with %u KiB internal free (< 32 KiB floor)",
                     (unsigned)(free_internal / 1024u));
            ESP_LOGW(TAG, "%s", msg);
            app_health_record(APP_EVENT_WARN, msg);
        }
    }
    ESP_LOGI(TAG, "init complete; IP=%s (rescue on port %u)",
             app_wifi_ip_string(), (unsigned)rescue_port);
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
