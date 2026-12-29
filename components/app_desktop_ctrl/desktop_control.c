/*
 * Desktop command-surface handler: status / owner / name / unpair
 * / time-sync / turn events / folder push.
 *
 * Ported from `crates/stackchan-firmware/src/desktop_control.rs`.
 * Receives parsed inbound messages from the BLE NUS RX path
 * (app_ble_set_desktop_inbound_cb), and signals outbound replies on
 * the NUS TX characteristic (app_ble_desktop_send).
 *
 * The inbound callback runs in the NimBLE host task. Slow work
 * (RTC write, SD folder push, name persist) is dispatched through a
 * FreeRTOS queue to a dedicated task so the BLE stack never blocks
 * on the flash/SD bus.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "app_ble.h"
#include "app_core.h"
#include "app_sensors.h"
#include "app_avatar.h"
#include "app_audio.h"
#include "bsp_cores3.h"
#include "bsp_sd.h"
#include "desktop_permission.h"
#include "desktop_render.h"
#include "stackchan_desktop_protocol.h"

static const char *TAG = "desktop_ctrl";

/* Per-file byte cap for the folder-push buffer (mirrors
 * MAX_DESKTOP_FILE_BYTES in the Rust task). */
#define MAX_DESKTOP_FILE_BYTES 262144u
/* Toast preview cap (TOAST_PREVIEW_BYTES). */
#define TOAST_PREVIEW_BYTES 64u

/* Outbound replies: the JSON is built on a heap buffer; the queue item
 * holds only the pointer+len so the 8K task stacks are never loaded
 * with a full line. Freed by the outbound pump after TX. */
typedef struct {
    uint8_t *data; /* heap, NUL-terminated */
    size_t len;
} outbound_t;
_Static_assert(sizeof(outbound_t) <= 32, "outbound_t must stay pointer-sized");

static QueueHandle_t s_out_q;
static TaskHandle_t s_task;
static QueueHandle_t s_rx_q;

/* In-flight folder-push state. */
typedef struct {
    bool active;
    char name[STACKCHAN_DESKTOP_MAX_STR];
    uint32_t total_files;
    uint32_t files_done;
    /* Current file. */
    bool file_active;
    char file_path[STACKCHAN_DESKTOP_MAX_STR];
    uint32_t file_size;
    uint32_t file_written;
    uint8_t *file_buf;
} push_state_t;

/* One queued inbound message. The `stackchan_desktop_inbound_t`
 * (8 KB base64 chunk buffer) is heap-allocated: copying it onto the 8K
 * task stack would overflow on the first message. */
typedef struct {
    stackchan_desktop_inbound_t *in; /* heap, freed after handling */
} rx_item_t;
_Static_assert(sizeof(rx_item_t) <= 16, "rx_item_t must stay pointer-sized");

static void desktop_outbound_send(const char *json)
{
    if (json == NULL) return;
    size_t len = strlen(json);
    if (len == 0 || len >= STACKCHAN_DESKTOP_MAX_LINE) return;
    uint8_t *copy = malloc(len + 1);
    if (copy == NULL) {
        ESP_LOGW(TAG, "outbound oom; dropped ack");
        return;
    }
    memcpy(copy, json, len);
    copy[len] = '\0';
    outbound_t o = { .data = copy, .len = len };
    if (s_out_q != NULL && xQueueSend(s_out_q, &o, 0) != pdTRUE) {
        ESP_LOGW(TAG, "outbound queue full; dropped ack");
        free(copy);
    }
}

static void ack_cmd(const char *cmd, bool ok, uint32_t n, const char *error)
{
    uint8_t buf[512];
    int len = stackchan_desktop_build_ack(buf, sizeof(buf), cmd, ok, n, error);
    if (len > 0) desktop_outbound_send((const char *)buf);
}

/* Build a StatusData ack via the host-tested builder. The status JSON
 * can be a full line, so the buffer is heap-allocated rather than an
 * 8 KB stack array (which would overflow the 8K task stack). */
static void reply_status(void)
{
    uint8_t *buf = malloc(STACKCHAN_DESKTOP_MAX_LINE);
    if (buf == NULL) {
        ack_cmd("status", false, 0, "oom");
        return;
    }
    const char *name = app_ble_device_name();
    bool sec = app_ble_authenticated();
    uint32_t uptime = xTaskGetTickCount() * portTICK_PERIOD_MS / 1000u;
    size_t heap_free = esp_get_free_heap_size();
    int len = stackchan_desktop_build_status_ack(
        buf, STACKCHAN_DESKTOP_MAX_LINE,
        name != NULL ? name : "", sec,
        -1, 0, 0, false,           /* battery: unknown */
        uptime, (uint32_t)heap_free,
        0, 0, 0, 0, 0);           /* stats: unknown */
    if (len > 0) desktop_outbound_send((const char *)buf);
    free(buf);
}

/* Persist the desktop-supplied BLE name to /sd/DEVICE.NAM and
 * soft-reset so the new name takes effect on the next advertise
 * cycle. */
static void handle_set_name(const char *name)
{
    if (name == NULL || name[0] == '\0') {
        ack_cmd("name", false, 0, "empty");
        return;
    }
    if (strlen(name) >= 32) {
        ack_cmd("name", false, 0, "too_long");
        return;
    }
    esp_err_t err = bsp_sd_write_text_atomic("/sd/DEVICE.NAM", name);
    if (err != ESP_OK) {
        ack_cmd("name", false, 0, "sd_write");
        return;
    }
    app_ble_set_device_name(name);
    /* Flush the ack before the reset. */
    ack_cmd("name", true, 0, NULL);
    vTaskDelay(pdMS_TO_TICKS(50));
    esp_restart();
}

/* Wipe the NimBLE bond store. */
static void handle_unpair(void)
{
    if (app_ble_clear_bonds() != ESP_OK) {
        ack_cmd("unpair", false, 0, "store_clear");
        return;
    }
    ack_cmd("unpair", true, 0, NULL);
}

/* Push the first text content block from a turn onto the toast band. */
static void handle_turn(const stackchan_desktop_inbound_t *in)
{
    if (in->msg[0] == '\0') return;
    char preview[TOAST_PREVIEW_BYTES + 1];
    strncpy(preview, in->msg, TOAST_PREVIEW_BYTES);
    preview[TOAST_PREVIEW_BYTES] = '\0';
    app_core_push_toast("info", preview);
}

/* --- folder push --------------------------------------------------- */

static void push_reset(push_state_t *p)
{
    if (p->file_buf != NULL) {
        free(p->file_buf);
        p->file_buf = NULL;
    }
    p->active = false;
    p->file_active = false;
    p->name[0] = '\0';
    p->total_files = 0;
    p->files_done = 0;
    p->file_size = 0;
    p->file_written = 0;
    p->file_path[0] = '\0';
}

static void handle_char_begin(push_state_t *p, const stackchan_desktop_cmd_t *cmd)
{
    push_reset(p);
    if (!stackchan_desktop_is_safe_relative_path(cmd->name)) {
        ack_cmd("char_begin", false, 0, "unsafe_path");
        return;
    }
    p->active = true;
    snprintf(p->name, sizeof(p->name), "%s", cmd->name);
    p->total_files = cmd->total;
    ack_cmd("char_begin", true, 0, NULL);
}

static void handle_file(push_state_t *p, const stackchan_desktop_cmd_t *cmd)
{
    if (!p->active) {
        ack_cmd("file", false, 0, "no_char");
        return;
    }
    if (!stackchan_desktop_is_safe_relative_path(cmd->path)) {
        ack_cmd("file", false, 0, "unsafe_path");
        return;
    }
    if (cmd->size > MAX_DESKTOP_FILE_BYTES) {
        ack_cmd("file", false, 0, "too_large");
        return;
    }
    if (p->file_buf != NULL) free(p->file_buf);
    p->file_buf = malloc(cmd->size > 0 ? cmd->size : 1);
    if (p->file_buf == NULL) {
        ack_cmd("file", false, 0, "oom");
        return;
    }
    p->file_active = true;
    p->file_written = 0;
    p->file_size = cmd->size;
    snprintf(p->file_path, sizeof(p->file_path), "%s", cmd->path);
    ack_cmd("file", true, cmd->size, NULL);
}

static void handle_chunk(push_state_t *p, const stackchan_desktop_cmd_t *cmd)
{
    if (!p->file_active || p->file_buf == NULL) {
        ack_cmd("chunk", false, 0, "no_file");
        return;
    }
    if (p->file_written + cmd->chunk_len > p->file_size) {
        ack_cmd("chunk", false, 0, "overflow");
        return;
    }
    memcpy(p->file_buf + p->file_written, cmd->chunk, cmd->chunk_len);
    p->file_written += cmd->chunk_len;
    ack_cmd("chunk", true, p->file_written, NULL);
}

static void handle_file_end(push_state_t *p)
{
    if (!p->file_active || p->file_buf == NULL) {
        ack_cmd("file_end", false, 0, "no_file");
        return;
    }
    esp_err_t err = bsp_sd_write_desktop_file(p->name, p->file_path,
                                              p->file_buf, p->file_written);
    if (err != ESP_OK) {
        ack_cmd("file_end", false, p->file_written, "sd_write");
    } else {
        ack_cmd("file_end", true, p->file_written, NULL);
        p->files_done++;
    }
    free(p->file_buf);
    p->file_buf = NULL;
    p->file_active = false;
    p->file_size = 0;
    p->file_written = 0;
}

static void handle_char_end(push_state_t *p)
{
    if (!p->active) {
        ack_cmd("char_end", false, 0, "no_char");
        return;
    }
    if (p->file_active) {
        ack_cmd("char_end", false, 0, "incomplete");
        push_reset(p);
        return;
    }
    ack_cmd("char_end", true, p->files_done, NULL);
    push_reset(p);
}

/* --- desktop permission + render ------------------------------------ */

/* Permission body-touch poll cadence (matches the Rust task). */
#define PERM_POLL_MS 50


static dp_state_t s_perm;
static desktop_render_t s_render;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void permission_on_prompt(const stackchan_desktop_inbound_t *in)
{
    dp_prompt_event_t ev = dp_on_prompt(&s_perm,
                                        in->prompt_present ? in->prompt_id : "",
                                        now_ms());
    if (ev == DP_PROMPT_ARRIVED) {
        app_core_wake();
        app_audio_play_phrase("pickup_chirp", "en");
        app_avatar_push_toast("warn", "approve? tap-twice back");
        ESP_LOGI(TAG, "permission: prompt arrived id=%s", s_perm.prompt_id);
    } else if (ev == DP_PROMPT_REPLACED) {
        app_avatar_push_toast("warn", "approve? tap-twice back");
        ESP_LOGI(TAG, "permission: prompt replaced id=%s", s_perm.prompt_id);
    } else if (ev == DP_PROMPT_WITHDRAWN) {
        ESP_LOGI(TAG, "permission: prompt withdrawn upstream");
    }
}

static void permission_on_tick(void)
{
    app_sensors_snapshot_t snap;
    if (app_sensors_get(&snap) != ESP_OK || !snap.body_touch_valid) {
        return;
    }
    dp_decision_t d = dp_on_touch(&s_perm, snap.body_touch[0],
                                  snap.body_touch[1], snap.body_touch[2],
                                  now_ms());
    if (d == DP_DECISION_NONE) return;

    const char *dec = (d == DP_DECISION_DENY) ? "deny" : "once";
    const char *chirp = (d == DP_DECISION_DENY) ? "startle_chirp" : "wake_chirp";
    uint8_t buf[256];
    int n = stackchan_desktop_build_permission(buf, sizeof(buf),
                                               s_perm.last_id, dec);
    if (n > 0) desktop_outbound_send((const char *)buf);
    app_audio_play_phrase(chirp, "en");
    ESP_LOGI(TAG, "permission: decision %s -> %s", s_perm.last_id, dec);
}

static void render_on_snapshot(const stackchan_desktop_inbound_t *in)
{
    char emo[16];
    uint32_t hold = 0;
    bool rel = false;
    dr_action_t a = desktop_render_apply(&s_render, in, emo, sizeof(emo),
                                         &hold, &rel);
    if (a == DR_ACTION_SET_EMOTION) {
        app_avatar_set_emotion(emo, hold);
        desktop_render_note_emotion(&s_render, emo);
        ESP_LOGD(TAG, "render: emotion -> %s (hold %u ms)", emo, hold);
    } else if (rel) {
        app_avatar_reset_holds();
        desktop_render_note_emotion(&s_render, NULL);
        ESP_LOGI(TAG, "render: idle, releasing autonomy");
    }
    if (in->msg[0] != '\0') {
        app_avatar_push_toast("warn", in->msg);
    }
}

/* --- task loop ------------------------------------------------------ */

static void desktop_control_task(void *arg)
{
    (void)arg;
    rx_item_t item;
    push_state_t push = {0};
    for (;;) {
        if (xQueueReceive(s_rx_q, &item, pdMS_TO_TICKS(PERM_POLL_MS)) != pdTRUE) {
            /* Timeout: run the permission body-touch tick. */
            permission_on_tick();
            continue;
        }
        const stackchan_desktop_inbound_t *in = item.in;
        switch (in->kind) {
        case STACKCHAN_DESKTOP_INBOUND_CMD:
            switch (in->cmd.kind) {
            case STACKCHAN_DESKTOP_CMD_STATUS:
                reply_status();
                break;
            case STACKCHAN_DESKTOP_CMD_OWNER:
                ESP_LOGI(TAG, "owner: %s", in->cmd.name);
                ack_cmd("owner", true, 0, NULL);
                break;
            case STACKCHAN_DESKTOP_CMD_SET_NAME:
                handle_set_name(in->cmd.name);
                break;
            case STACKCHAN_DESKTOP_CMD_UNPAIR:
                handle_unpair();
                break;
            case STACKCHAN_DESKTOP_CMD_CHAR_BEGIN:
                handle_char_begin(&push, &in->cmd);
                break;
            case STACKCHAN_DESKTOP_CMD_FILE:
                handle_file(&push, &in->cmd);
                break;
            case STACKCHAN_DESKTOP_CMD_CHUNK:
                handle_chunk(&push, &in->cmd);
                break;
            case STACKCHAN_DESKTOP_CMD_FILE_END:
                handle_file_end(&push);
                break;
            case STACKCHAN_DESKTOP_CMD_CHAR_END:
                handle_char_end(&push);
                break;
            default:
                ack_cmd("unknown", false, 0, "cmd");
                break;
            }
            break;
        case STACKCHAN_DESKTOP_INBOUND_TURN:
            handle_turn(in);
            break;
        case STACKCHAN_DESKTOP_INBOUND_TIME_SYNC:
            /* BM8563 stores UTC; tz is logged only. */
            if (bsp_rtc_set_epoch((uint64_t)in->time.epoch_secs) == ESP_OK) {
                ESP_LOGI(TAG, "time sync epoch=%lld tz=%d",
                         (long long)in->time.epoch_secs,
                         (int)in->time.tz_offset_secs);
            }
            break;
        case STACKCHAN_DESKTOP_INBOUND_SNAPSHOT:
            render_on_snapshot(in);
            permission_on_prompt(in);
            break;
        default:
            break;
        }
        free(item.in);
        item.in = NULL;
    }
}

/* Outbound pump: drains the reply queue to the BLE TX, then frees the
 * heap buffer the producer allocated. */
static void desktop_outbound_task(void *arg)
{
    (void)arg;
    outbound_t o;
    for (;;) {
        if (xQueueReceive(s_out_q, &o, portMAX_DELAY) != pdTRUE) continue;
        if (o.data != NULL) {
            app_ble_desktop_send(o.data, o.len);
            free(o.data);
        }
    }
}

/* The inbound callback runs in the NimBLE host task; copy the (large)
 * parsed message to the heap so the queue item stays pointer-sized and
 * the desktop task's 8K stack is never loaded with the whole 9 KB. */
static void inbound_cb(const stackchan_desktop_inbound_t *in)
{
    if (in == NULL) return;
    stackchan_desktop_inbound_t *copy = malloc(sizeof(*in));
    if (copy == NULL) {
        ESP_LOGW(TAG, "inbound oom; dropped");
        return;
    }
    memcpy(copy, in, sizeof(*in));
    rx_item_t item = { .in = copy };
    if (s_rx_q != NULL && xQueueSend(s_rx_q, &item, 0) != pdTRUE) {
        ESP_LOGW(TAG, "rx queue full; dropped inbound");
        free(copy);
    }
}

esp_err_t app_desktop_control_start(void)
{
    s_out_q = xQueueCreate(16, sizeof(outbound_t));
    s_rx_q = xQueueCreate(8, sizeof(rx_item_t));
    if (s_out_q == NULL || s_rx_q == NULL) return ESP_ERR_NO_MEM;

    /* Stack to PSRAM (fallback INTERNAL) so BLE's 56 KiB boot reserve and
     * the boot-complete 32 KiB floor hold: desktop_control only writes SD
     * (/sd/DEVICE.NAM, folder push) and the RTC via bsp_rtc_set_epoch
     * (I2C). SD-card writes go over SDMMC/SPI and do NOT disable flash
     * cache (docs/MEMORY.md §5.0), so no flash-cache-off conflict. */
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        desktop_control_task, "desktop_ctrl", 8192, NULL, 5, &s_task,
        tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        ok = xTaskCreatePinnedToCoreWithCaps(
            desktop_control_task, "desktop_ctrl", 8192, NULL, 5, &s_task,
            tskNO_AFFINITY, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (ok != pdPASS) return ESP_ERR_NO_MEM;
    ok = xTaskCreatePinnedToCoreWithCaps(
        desktop_outbound_task, "desktop_out", 4096, NULL, 4, NULL,
        tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        ok = xTaskCreatePinnedToCoreWithCaps(
            desktop_outbound_task, "desktop_out", 4096, NULL, 4, NULL,
            tskNO_AFFINITY, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (ok != pdPASS) return ESP_ERR_NO_MEM;

    app_ble_set_desktop_inbound_cb(inbound_cb);
    ESP_LOGI(TAG, "desktop control task started");
    return ESP_OK;
}
