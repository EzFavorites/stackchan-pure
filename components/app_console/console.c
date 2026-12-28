#include "app_console.h"
#include "app_audio.h"
#include "app_input.h"
#include "hw_trace.h"

#include <esp_err.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hal/usb_serial_jtag_ll.h"

/*
 * Minimal serial command console for controlled, single-shot playback —
 * no WiFi needed, no looping. This is the "control playback and see" hook
 * the user asked for during audio verification.
 *
 * Commands (one line, newline terminated):
 *   play <phrase> <locale>   e.g. "play greeting en"  (single shot)
 *   vol  <0-100>             e.g. "vol 5"
 *   mute <0|1>
 *   stop                     stop current playback (fade out)
 *   help
 *
 * Available phrases: greeting, acknowledge_name, battery_low
 * Locales: en, zh
 */

static void print_help(void)
{
    printf("\n=== StackChan C console ===\n"
           "  play <phrase> <locale>   single-shot play (e.g. play greeting en)\n"
           "  vol  <0-100>             set volume\n"
           "  mute <0|1>               mute on/off\n"
           "  stop                     stop playback (fade out)\n"
           "  tap                      DIAGNOSTIC: simulate a touch/power-key tap\n"
           "  status                   print audio metrics\n"
           "  panic                    DIAGNOSTIC: trigger a controlled panic (crash-latch selftest)\n"
           "  wedge <task>             DIAGNOSTIC: suspend a task (watchdog selftest; e.g. wedge sensors)\n"
           "  hwlog on|off|status      hardware trace on/off/state (default on)\n"
           "  help                     this message\n"
           "phrases: greeting | acknowledge_name | battery_low\n"
           "locales: en | zh\n"
           "> ");
    fflush(stdout);
}

static void handle_line(char *line)
{
    /* strip trailing CR/LF */
    line[strcspn(line, "\r\n")] = '\0';
    char *cmd = strtok(line, " ");
    if (cmd == NULL) {
        printf("> ");
        fflush(stdout);
        return;
    }

    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "?") == 0) {
        print_help();
    } else if (strcmp(cmd, "play") == 0) {
        char *phrase = strtok(NULL, " ");
        char *locale = strtok(NULL, " ");
        if (phrase == NULL) {
            printf("usage: play <phrase> <locale>\n> ");
            fflush(stdout);
            return;
        }
        if (locale == NULL) {
            locale = "en";
        }
        esp_err_t err = app_audio_play_phrase(phrase, locale);
        if (err == ESP_OK) {
            printf("playing %s/%s\n", phrase, locale);
        } else if (err == ESP_ERR_NOT_FOUND) {
            printf("no asset for %s/%s (try: greeting acknowledge_name battery_low)\n",
                   phrase, locale);
        } else {
            printf("play failed: %s\n", esp_err_to_name(err));
        }
        printf("> ");
        fflush(stdout);
    } else if (strcmp(cmd, "vol") == 0) {
        char *arg = strtok(NULL, " ");
        if (arg == NULL) {
            printf("usage: vol <0-100>\n> ");
            fflush(stdout);
            return;
        }
        int level = atoi(arg);
        app_audio_set_volume_pct(level);
        printf("volume=%d\n> ", level);
        fflush(stdout);
    } else if (strcmp(cmd, "mute") == 0) {
        char *arg = strtok(NULL, " ");
        bool muted = (arg != NULL && atoi(arg) != 0);
        app_audio_set_muted(muted);
        printf("muted=%d\n> ", muted);
        fflush(stdout);
    } else if (strcmp(cmd, "stop") == 0) {
        app_audio_stop();
        printf("stopped\n> ");
        fflush(stdout);
    } else if (strcmp(cmd, "tap") == 0) {
        app_input_tap();
        printf("tap injected\n> ");
        fflush(stdout);
    } else if (strcmp(cmd, "status") == 0) {
        app_audio_metrics_t m;
        if (app_audio_get_metrics(&m) == ESP_OK) {
            printf("audio: samples_written=%u write_failures=%u cancel_count=%u "
                   "queue_depth_peak=%u last_play_ms=%u probe_plays=%u\n",
                   (unsigned)m.samples_written, (unsigned)m.codec_write_failures,
                   (unsigned)m.cancel_count, (unsigned)m.queue_depth_peak,
                   (unsigned)m.last_play_ms, (unsigned)m.probe_tone_plays);
        }
        printf("> ");
        fflush(stdout);
    } else if (strcmp(cmd, "panic") == 0) {
        printf("triggering controlled panic (diagnostic)...\n");
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(50));
        esp_system_abort("console panic selftest");
    } else if (strcmp(cmd, "wedge") == 0) {
        char *arg = strtok(NULL, " ");
        if (arg == NULL) {
            printf("usage: wedge <task>\n> ");
            fflush(stdout);
            return;
        }
        TaskHandle_t h = xTaskGetHandle(arg);
        if (h == NULL) {
            printf("no task named '%s'\n> ", arg);
        } else {
            vTaskSuspend(h);
            printf("suspended task '%s' (diagnostic)\n> ", arg);
        }
        fflush(stdout);
    } else if (strcmp(cmd, "hwlog") == 0) {
        char *arg = strtok(NULL, " ");
        if (arg == NULL) {
            printf("usage: hwlog on|off|status\n");
        } else if (strcmp(arg, "on") == 0) {
            hw_trace_set_enabled(true);
            printf("hwlog on\n");
        } else if (strcmp(arg, "off") == 0) {
            hw_trace_set_enabled(false);
            printf("hwlog off\n");
        } else if (strcmp(arg, "status") == 0) {
            printf("hwlog: %s (compile=%s)\n",
                   hw_trace_enabled() ? "on" : "off",
                   HW_TRACE_COMPILE_ENABLED ? "on" : "off");
        } else {
            printf("usage: hwlog on|off|status\n");
        }
        fflush(stdout);
    } else {
        printf("unknown command '%s' (type help)\n> ", cmd);
        fflush(stdout);
    }
}

/* Read one byte from the USB-Serial-JTAG RX FIFO without blocking.
 * stdio stdin is not usable here: IDF's default _read_r_console maps it
 * to esp_rom_output_rx_one_char on the ROM console port, returns
 * EWOULDBLOCK immediately when nothing is queued, and fgets() then sees
 * EOF and kills the console task. */
static int console_getchar(void)
{
    uint8_t c = 0;
    if (usb_serial_jtag_ll_rxfifo_data_available() <= 0) {
        return -1;
    }
    if (usb_serial_jtag_ll_read_rxfifo(&c, 1) == 0) {
        return -1;
    }
    return (int)c;
}

static void console_task(void *arg)
{
    (void)arg;
    char line[128];
    size_t len = 0;
    printf("\nStackChan C ready. Type 'help' for commands.\n> ");
    fflush(stdout);
    while (1) {
        int ch = console_getchar();
        if (ch < 0) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            if (len == 0) continue;
            line[len] = '\0';
            len = 0;
            handle_line(line);
            continue;
        }
        if (ch == 0x7f || ch == 0x08) {
            if (len > 0) len--;
            continue;
        }
        if (len + 1 < sizeof(line)) {
            line[len++] = (char)ch;
        }
    }
}

esp_err_t app_console_init(void)
{
    /* Stack to PSRAM (fallback INTERNAL) so BLE's 56 KiB boot reserve holds:
     * console commands write to SD (not flash) — see docs/MEMORY.md §5. */
    if (xTaskCreatePinnedToCoreWithCaps(console_task, "console", 4096, NULL, 3, NULL,
                                        tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (xTaskCreatePinnedToCoreWithCaps(console_task, "console", 4096, NULL, 3, NULL,
                                            tskNO_AFFINITY,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}
