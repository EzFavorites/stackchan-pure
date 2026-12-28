#include "app_input.h"

#include "app_avatar.h"
#include "app_camera.h"
#include "app_core.h"
#include "app_health.h"
#include "bsp_cores3.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>
#include <string.h>

/*
 * Input pipeline mirroring the Rust firmware:
 *   - touch.rs   : FT6336U polled @ 60 Hz, rising-edge tap
 *   - button.rs  : AXP2101 power-key edge IRQs polled @ 20 Hz, 600 ms long
 *                  press toggles camera mode, short press is a tap
 *   - ir.rs      : RMT RX on GPIO21, NEC decode (ir-nec)
 *
 * A tap (touch or power key) wakes the device from operator sleep; in
 * camera mode it requests a capture, otherwise it feeds EmotionFromTouch
 * via app_avatar_tap(). The default IR remote mapping is empty, so a
 * decoded NEC frame only logs (same as Rust's EmotionFromRemote::new()).
 */

static const char *TAG = "app/input";

#define TOUCH_POLL_MS        16u
#define BUTTON_POLL_MS       50u
#define BUTTON_LONG_PRESS_MS 600u
#define NEC_TOLERANCE_US     200u
#define NEC_FRAME_PULSES     67
#define IR_MAX_PULSES        128

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

void app_input_tap(void)
{
    if (app_avatar_is_sleeping()) {
        app_core_wake();
    }
    if (app_avatar_camera_mode()) {
        ESP_LOGI(TAG, "render: tap in camera mode → capture request");
        app_camera_request_capture();
    } else {
        app_avatar_tap();
    }
}

/* ---- FT6336U touch -------------------------------------------------- */

static uint8_t s_prev_fingers;

static void touch_poll(void)
{
    uint8_t fingers = 0;
    uint16_t x = 0;
    uint16_t y = 0;
    if (bsp_touch_read(&fingers, &x, &y) != ESP_OK) {
        /* Rate-limit: this runs every 16 ms and a missing/failed touch
         * controller must not flood the console (which would itself block
         * other tasks on the USB-Serial-JTAG path). */
        static uint32_t last_warn_ms;
        uint32_t nw = now_ms();
        if ((uint32_t)(nw - last_warn_ms) >= 5000u) {
            last_warn_ms = nw;
            ESP_LOGW(TAG, "touch: read_touch failed (warning rate-limited to 5 s)");
        }
        s_prev_fingers = 0;
        return;
    }
    if (s_prev_fingers == 0 && fingers > 0) {
        ESP_LOGD(TAG, "touch: tap at (%u, %u)", (unsigned)x, (unsigned)y);
        app_input_tap();
    }
    s_prev_fingers = fingers;
}

/* ---- AXP2101 power button ------------------------------------------- */

static bool s_btn_enabled;
static bool s_btn_started;
static uint32_t s_btn_start_ms;
static bool s_btn_long_fired;

static void button_poll(void)
{
    bool press = false;
    bool release = false;
    esp_err_t err = bsp_power_take_button_edges(&press, &release);
    if (err != ESP_OK) {
        static uint32_t last_btn_warn_ms;
        uint32_t nw = now_ms();
        if ((uint32_t)(nw - last_btn_warn_ms) >= 5000u) {
            last_btn_warn_ms = nw;
            ESP_LOGW(TAG, "AXP2101 button: status read failed: %s (rate-limited)",
                     esp_err_to_name(err));
        }
        return;
    }
    uint32_t now = now_ms();
    if (press) {
        s_btn_started = true;
        s_btn_start_ms = now;
        s_btn_long_fired = false;
    }
    if (s_btn_started && !s_btn_long_fired &&
        (uint32_t)(now - s_btn_start_ms) >= BUTTON_LONG_PRESS_MS) {
        bool next = !app_avatar_camera_mode();
        ESP_LOGI(TAG, "AXP2101 button: long-press → camera_mode=%d", (int)next);
        app_core_set_camera_mode(next);
        s_btn_long_fired = true;
    }
    if (release) {
        uint32_t duration = s_btn_started ? (uint32_t)(now - s_btn_start_ms) : 0;
        if (!s_btn_long_fired) {
            ESP_LOGI(TAG, "AXP2101 button: short-press (%ums) → TAP_SIGNAL",
                     (unsigned)duration);
            app_input_tap();
        }
        s_btn_started = false;
        s_btn_long_fired = false;
    }
}

static void input_task(void *arg)
{
    (void)arg;
    TickType_t last = xTaskGetTickCount();
    uint32_t tick = 0;
    while (1) {
        app_health_beat(APP_CH_INPUT);
        touch_poll();
        if (s_btn_enabled && (tick % 3) == 0) {
            button_poll();
        }
        tick++;
        vTaskDelayUntil(&last, pdMS_TO_TICKS(TOUCH_POLL_MS));
    }
}

/* ---- NEC IR decode (crates/ir-nec) ---------------------------------- */

static bool nec_close(uint32_t actual, uint32_t expected)
{
    uint32_t lo = expected > NEC_TOLERANCE_US ? expected - NEC_TOLERANCE_US : 0;
    uint32_t hi = expected + NEC_TOLERANCE_US;
    return actual >= lo && actual <= hi;
}

static bool nec_decode(const uint32_t *dur, const uint8_t *mark, int n,
                       uint16_t *address, uint8_t *command)
{
    if (n < NEC_FRAME_PULSES) return false;
    /* Preamble: 9 ms mark + 4.5 ms space. */
    if (!mark[0] || !nec_close(dur[0], 9000)) return false;
    if (mark[1] || !nec_close(dur[1], 4500)) return false;
    uint32_t bits = 0;
    for (int bit = 0; bit < 32; ++bit) {
        int mi = 2 + bit * 2;
        int si = mi + 1;
        if (!mark[mi] || !nec_close(dur[mi], 560)) return false;
        if (mark[si]) return false;
        int v;
        if (nec_close(dur[si], 560)) v = 0;
        else if (nec_close(dur[si], 1690)) v = 1;
        else return false;
        bits |= (uint32_t)v << bit;
    }
    uint8_t addr_lo = (uint8_t)(bits & 0xFF);
    uint8_t addr_hi = (uint8_t)((bits >> 8) & 0xFF);
    uint8_t cmd = (uint8_t)((bits >> 16) & 0xFF);
    uint8_t cmd_inv = (uint8_t)((bits >> 24) & 0xFF);
    if ((uint8_t)(cmd ^ cmd_inv) != 0xFF) return false;
    *address = (uint16_t)addr_lo | ((uint16_t)addr_hi << 8);
    *command = cmd;
    return true;
}

static void ir_task(void *arg)
{
    (void)arg;
    static uint32_t dur[IR_MAX_PULSES];
    static uint8_t mark[IR_MAX_PULSES];
    while (1) {
        int n = bsp_ir_receive(dur, mark, IR_MAX_PULSES);
        if (n < 0) {
            static uint32_t last_ir_warn_ms;
            uint32_t nw = now_ms();
            if ((uint32_t)(nw - last_ir_warn_ms) >= 5000u) {
                last_ir_warn_ms = nw;
                ESP_LOGW(TAG, "IR: RMT receive failed: %d (rate-limited)", n);
            }
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (n < 2) {
            /* Idle / noise: avoid hot-looping rmt_receive while the line is quiet. */
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        uint16_t addr = 0;
        uint8_t cmd = 0;
        if (nec_decode(dur, mark, n, &addr, &cmd)) {
            ESP_LOGI(TAG, "IR: decoded addr=0x%04X cmd=0x%02X", addr, cmd);
        } else {
            ESP_LOGD(TAG, "IR: %d pulses, decode failed (noise / unknown protocol)", n);
        }
    }
}

/* ---- Init ----------------------------------------------------------- */

esp_err_t app_input_init(void)
{
    uint8_t vendor = 0;
    if (bsp_touch_init(&vendor) == ESP_OK) {
        if (vendor == 0x11) {
            ESP_LOGI(TAG, "FT6336U: vendor ID 0x11 (FocalTech, expected)");
        } else if (vendor == 0x01) {
            ESP_LOGI(TAG, "FT6336U: vendor ID 0x01 (CoreS3 variant, register-compatible)");
        } else {
            ESP_LOGW(TAG,
                     "FT6336U: unexpected vendor ID 0x%02X (expected 0x11 or 0x01); taps may misbehave",
                     vendor);
        }
        ESP_LOGI(TAG, "touch task: %u ms tick, publishing rising-edge taps", TOUCH_POLL_MS);
    } else {
        ESP_LOGW(TAG, "FT6336U: vendor-ID read failed (is the chip present?)");
        ESP_LOGI(TAG, "touch task: %u ms tick, publishing rising-edge taps", TOUCH_POLL_MS);
    }

    if (bsp_power_enable_button_irqs() == ESP_OK) {
        s_btn_enabled = true;
        ESP_LOGI(TAG, "AXP2101 button: edge IRQs enabled; polling @ %u ms tick, long-press @ %u ms",
                 BUTTON_POLL_MS, BUTTON_LONG_PRESS_MS);
    } else {
        s_btn_enabled = false;
        ESP_LOGE(TAG, "AXP2101 button: enable edge IRQs failed; power button disabled");
    }

    /* WAKE/CAMERA 2选1 (owner): pinned to CPU0 (see audio_debug.c). Stack to
     * PSRAM (fallback INTERNAL) so BLE's 56 KiB boot reserve holds; input/IR
     * only read GPIO/RMT, no flash write. */
    if (xTaskCreatePinnedToCoreWithCaps(input_task, "app_input", 4096, NULL, 3, NULL, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (xTaskCreatePinnedToCoreWithCaps(input_task, "app_input", 4096, NULL, 3, NULL, 0,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    }

    if (bsp_ir_init() != ESP_OK) {
        ESP_LOGE(TAG, "IR: RMT init failed; IR-driven behaviors disabled");
    } else {
        ESP_LOGI(TAG, "IR: RMT RX on channel7 pin GPIO21 (1 us tick, idle 10000 us, filter 50 us)");
        if (xTaskCreatePinnedToCoreWithCaps(ir_task, "app_ir", 3072, NULL, 3, NULL,
                                            tskNO_AFFINITY,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            if (xTaskCreatePinnedToCoreWithCaps(ir_task, "app_ir", 3072, NULL, 3, NULL,
                                                tskNO_AFFINITY,
                                                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
                ESP_LOGW(TAG, "IR: task create failed; IR-driven behaviors disabled");
            }
        }
    }
    return ESP_OK;
}
