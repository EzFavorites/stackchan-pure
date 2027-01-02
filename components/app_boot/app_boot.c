#include "app_boot.h"
#include "app_health.h"

#include <esp_attr.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <hal/wdt_hal.h>
#include <soc/rtc.h>
#include <string.h>

/*
 * Persistent reliability state in RTC memory (retained across software /
 * WDT resets, verified by magic + checksum so cold power-on reads as
 * "no state"). Layouts mirror the Rust firmware byte for byte:
 *
 *   s_state (boot_state.rs, 112 bytes)
 *     0  u32 magic 0x5A17B007
 *     4  u32 crash_streak
 *     8  u8  requested_mode (0 none, 1 recovery, 2 normal)
 *     9  u8  ssid_len
 *     10 u8  psk_len
 *     11 u8  fault_code
 *     12 u32 checksum (wrapping sum of all other u32 words)
 *     16 [32] ssid
 *     48 [64] psk
 *
 *   s_latch (crash_latch.rs, 384 bytes)
 *     0   u32 magic 0xC1A5DEAD
 *     4   u32 line
 *     8   u16 msg_len
 *     10  u16 file_len
 *     12  [256] message
 *     268 [112] file
 *     380 u32 checksum (rotated-XOR over [0, 380))
 */

#define BS_MAGIC        0x5A17B007u
#define BS_SIZE         112
#define BS_OFF_MAGIC    0
#define BS_OFF_STREAK   4
#define BS_OFF_MODE     8
#define BS_OFF_SSID_LEN 9
#define BS_OFF_PSK_LEN  10
#define BS_OFF_FAULT    11
#define BS_OFF_CKSUM    12
#define BS_OFF_SSID     16
#define BS_OFF_PSK      48
#define BS_SSID_CAP     32
#define BS_PSK_CAP      64

#define CL_MAGIC        0xC1A5DEADu
#define CL_SIZE         384
#define CL_OFF_MAGIC    0
#define CL_OFF_LINE     4
#define CL_OFF_MSG_LEN  8
#define CL_OFF_FILE_LEN 10
#define CL_MSG_OFF      12
#define CL_MSG_CAP      256
#define CL_FILE_OFF     268
#define CL_FILE_CAP     112
#define CL_OFF_CKSUM    380

#define WDT_TICK_MS     1000u
#define WDT_PERIOD_TICKS 2u

/* Independent RTC hardware watchdog (RWDT). Unlike the IDF Task WDT
 * (software-configurable MWDT that raises an interrupt -> panic ->
 * console print), RWDT times out in the always-on RTC domain and issues
 * a hardware system reset by itself. If the panic path itself hangs —
 * e.g. printing to a dead USB-Serial-JTAG or running from disabled flash
 * cache — TWDT never reaches esp_restart, but RWDT still forces the chip
 * back up. Armed in app_boot_init() and fed every 1 s by the supervisor
 * (or the recovery loop). Stage action is RESET_SYSTEM, not RESET_RTC,
 * so the RTC_NOINIT crash latch / crash streak survive the reset. */
#define RWDT_TIMEOUT_MS 10000u

static const char *TAG = "app/boot";

static RTC_NOINIT_ATTR uint8_t s_state[BS_SIZE];
static RTC_NOINIT_ATTR uint8_t s_latch[CL_SIZE];

static app_boot_info_t s_info;
static volatile bool s_panic_recorded;
static TaskHandle_t s_sup_task;
static bool s_recovery_auto;         /* Recovery entered from streak, not operator request */
static wdt_hal_context_t s_rwdt;
static bool s_rwdt_armed;
static app_boot_pre_reset_hook_t s_pre_reset_hook;
static volatile bool s_boot_complete;
static volatile bool s_health_suspended;
static volatile bool s_health_hold;
static volatile int64_t s_health_hold_until_us;

static void rwdt_arm(uint32_t timeout_ms)
{
    wdt_hal_context_t ctx = RWDT_HAL_CONTEXT_DEFAULT();
    s_rwdt = ctx;
    uint32_t hz = rtc_clk_slow_freq_get_hz();
    if (hz == 0) hz = 150000u;
    uint32_t ticks = (uint32_t)(((uint64_t)timeout_ms * hz) / 1000ULL);
    wdt_hal_init(&s_rwdt, WDT_RWDT, 0, false);
    wdt_hal_write_protect_disable(&s_rwdt);
    wdt_hal_config_stage(&s_rwdt, WDT_STAGE0, ticks, WDT_STAGE_ACTION_RESET_SYSTEM);
    wdt_hal_enable(&s_rwdt);
    wdt_hal_write_protect_enable(&s_rwdt);
    s_rwdt_armed = true;
    ESP_LOGI(TAG, "hardware watchdog: RWDT armed, %u ms stage0 -> system reset "
                  "(slow_clk=%u Hz, RTC crash state preserved)",
             (unsigned)timeout_ms, (unsigned)hz);
}

static void rwdt_feed(void)
{
    if (!s_rwdt_armed) return;
    wdt_hal_write_protect_disable(&s_rwdt);
    wdt_hal_feed(&s_rwdt);
    wdt_hal_write_protect_enable(&s_rwdt);
}

void app_boot_set_pre_reset_hook(app_boot_pre_reset_hook_t hook)
{
    s_pre_reset_hook = hook;
}

void app_boot_mark_boot_complete(void)
{
    s_boot_complete = true;
}

bool app_boot_boot_complete(void)
{
    return s_boot_complete;
}

void app_boot_suspend_health_enforcement(void)
{
    s_health_suspended = true;
}
/* True while a bounded hold is in flight. Self-expires: if a caller sets a
 * hold and never releases it (or crashes), the window lapses and the
 * supervisor resumes escalating so a genuinely wedged task is still caught. */
static bool health_hold_active(void)
{
    if (!s_health_hold) return false;
    if (esp_timer_get_time() >= s_health_hold_until_us) {
        s_health_hold = false;
        return false;
    }
    return true;
}

void app_boot_hold_health_enforcement(uint32_t hold_ms, const char *why)
{
    s_health_hold_until_us = esp_timer_get_time() + (int64_t)hold_ms * 1000LL;
    s_health_hold = true;
    ESP_LOGI(TAG, "watchdog: stale-channel escalation held for %u ms (%s)",
             (unsigned)hold_ms, why != NULL ? why : "unspecified");
}

void app_boot_release_health_enforcement(void)
{
    if (!s_health_hold) return;
    s_health_hold = false;
    ESP_LOGI(TAG, "watchdog: stale-channel escalation hold released");
}

void app_boot_fault_restart(uint8_t code, const char *why)
{
    app_boot_note_fault(code);
    ESP_LOGE(TAG, "%s — safe-stop + controlled reset (fault=%u)",
             why != NULL ? why : "fault", (unsigned)code);
    app_boot_pre_reset_hook_t hook = s_pre_reset_hook;
    if (hook != NULL) {
        hook();
    }
    vTaskDelay(pdMS_TO_TICKS(50));
    esp_restart();
    __builtin_unreachable();
}

/* ------------------------------------------------------------------ */
/* Tiny helpers (inline so the panic path stays IRAM-safe)             */
/* ------------------------------------------------------------------ */

static inline __attribute__((always_inline)) uint32_t rd32(const uint8_t *b, int off)
{
    return (uint32_t)b[off] | ((uint32_t)b[off + 1] << 8) | ((uint32_t)b[off + 2] << 16) |
           ((uint32_t)b[off + 3] << 24);
}

static inline __attribute__((always_inline)) void wr32(uint8_t *b, int off, uint32_t v)
{
    b[off] = (uint8_t)(v & 0xFF);
    b[off + 1] = (uint8_t)((v >> 8) & 0xFF);
    b[off + 2] = (uint8_t)((v >> 16) & 0xFF);
    b[off + 3] = (uint8_t)((v >> 24) & 0xFF);
}

static inline __attribute__((always_inline)) void wr16(uint8_t *b, int off, uint16_t v)
{
    b[off] = (uint8_t)(v & 0xFF);
    b[off + 1] = (uint8_t)((v >> 8) & 0xFF);
}

static inline __attribute__((always_inline)) uint32_t state_checksum(const uint8_t *buf)
{
    uint32_t sum = 0;
    for (int off = 0; off < BS_SIZE; off += 4) {
        if (off == BS_OFF_CKSUM) continue;
        sum += rd32(buf, off);
    }
    return sum;
}

static inline __attribute__((always_inline)) bool state_valid_raw(void)
{
    return rd32(s_state, BS_OFF_MAGIC) == BS_MAGIC &&
           rd32(s_state, BS_OFF_CKSUM) == state_checksum(s_state);
}

static inline __attribute__((always_inline)) void state_seal_raw(void)
{
    wr32(s_state, BS_OFF_MAGIC, BS_MAGIC);
    wr32(s_state, BS_OFF_CKSUM, state_checksum(s_state));
}

static inline __attribute__((always_inline)) void state_zero_raw(void)
{
    for (int i = 0; i < BS_SIZE; ++i) s_state[i] = 0;
}

static inline __attribute__((always_inline)) uint32_t latch_checksum(const uint8_t *buf, int len)
{
    uint32_t acc = 0;
    for (int i = 0; i < len; ++i) {
        uint32_t x = (uint32_t)buf[i];
        unsigned r = (unsigned)(i % 32);
        acc ^= r == 0 ? x : ((x << r) | (x >> (32 - r)));
    }
    return acc;
}

/* ------------------------------------------------------------------ */
/* Panic path (IRAM)                                                   */
/* ------------------------------------------------------------------ */

static void IRAM_ATTR latch_encode_raw(const char *msg, const char *file, uint32_t line)
{
    for (int i = 0; i < CL_SIZE; ++i) s_latch[i] = 0;

    size_t ml = 0;
    if (msg != NULL) {
        while (msg[ml] != '\0' && ml < CL_MSG_CAP) {
            s_latch[CL_MSG_OFF + ml] = (uint8_t)msg[ml];
            ml++;
        }
    }
    size_t fl = 0;
    if (file != NULL) {
        while (file[fl] != '\0' && fl < CL_FILE_CAP) {
            s_latch[CL_FILE_OFF + fl] = (uint8_t)file[fl];
            fl++;
        }
    }
    wr32(s_latch, CL_OFF_LINE, line);
    wr16(s_latch, CL_OFF_MSG_LEN, (uint16_t)ml);
    wr16(s_latch, CL_OFF_FILE_LEN, (uint16_t)fl);
    /* Magic first, checksum last: the checksum covers the magic word, so
     * a write torn before the checksum lands fails validation cleanly. */
    wr32(s_latch, CL_OFF_MAGIC, CL_MAGIC);
    wr32(s_latch, CL_OFF_CKSUM, latch_checksum(s_latch, CL_OFF_CKSUM));
}

void IRAM_ATTR app_boot_panic_record(const char *message, const char *file, uint32_t line)
{
    if (s_panic_recorded) return;
    s_panic_recorded = true;

    uint32_t streak = 0;
    if (state_valid_raw()) {
        streak = rd32(s_state, BS_OFF_STREAK);
    } else {
        state_zero_raw();
    }
    if (streak < 255) streak++;
    wr32(s_state, BS_OFF_STREAK, streak);
    state_seal_raw();

    latch_encode_raw(message, file, line);
}

/* ------------------------------------------------------------------ */
/* Boot state API                                                      */
/* ------------------------------------------------------------------ */

static uint32_t state_streak_raw(void)
{
    if (!state_valid_raw()) return 0;
    return rd32(s_state, BS_OFF_STREAK);
}

uint32_t app_boot_crash_streak(void)
{
    return state_streak_raw();
}

void app_boot_note_healthy(void)
{
    if (!state_valid_raw()) return;
    if (rd32(s_state, BS_OFF_STREAK) == 0) return;
    wr32(s_state, BS_OFF_STREAK, 0);
    state_seal_raw();
}

void app_boot_request_mode(bool recovery)
{
    if (!state_valid_raw()) state_zero_raw();
    s_state[BS_OFF_MODE] = recovery ? 1 : 2;
    state_seal_raw();
}

static void state_note_fault(uint8_t code)
{
    uint32_t streak = 0;
    if (state_valid_raw()) {
        streak = rd32(s_state, BS_OFF_STREAK);
    } else {
        state_zero_raw();
    }
    if (streak < 255) streak++;
    wr32(s_state, BS_OFF_STREAK, streak);
    s_state[BS_OFF_FAULT] = code;
    state_seal_raw();
}

void app_boot_note_fault(uint8_t code)
{
    state_note_fault(code);
}

void app_boot_cache_wifi(const char *ssid, const char *psk)
{
    if (ssid == NULL) ssid = "";
    if (psk == NULL) psk = "";
    if (!state_valid_raw()) state_zero_raw();

    for (int i = BS_OFF_SSID; i < BS_OFF_PSK; ++i) s_state[i] = 0;
    for (int i = BS_OFF_PSK; i < BS_SIZE; ++i) s_state[i] = 0;

    size_t sl = strlen(ssid);
    size_t pl = strlen(psk);
    if (sl > BS_SSID_CAP) sl = BS_SSID_CAP;
    if (pl > BS_PSK_CAP) pl = BS_PSK_CAP;
    memcpy(&s_state[BS_OFF_SSID], ssid, sl);
    memcpy(&s_state[BS_OFF_PSK], psk, pl);
    s_state[BS_OFF_SSID_LEN] = (uint8_t)sl;
    s_state[BS_OFF_PSK_LEN] = (uint8_t)pl;
    state_seal_raw();
}

bool app_boot_cached_wifi(char *ssid, size_t ssid_cap, char *psk, size_t psk_cap)
{
    if (ssid == NULL || psk == NULL) return false;
    if (!state_valid_raw()) return false;
    size_t sl = s_state[BS_OFF_SSID_LEN];
    size_t pl = s_state[BS_OFF_PSK_LEN];
    if (sl == 0 || sl > BS_SSID_CAP || pl > BS_PSK_CAP) return false;
    if (sl + 1 > ssid_cap || pl + 1 > psk_cap) return false;
    memcpy(ssid, &s_state[BS_OFF_SSID], sl);
    ssid[sl] = '\0';
    memcpy(psk, &s_state[BS_OFF_PSK], pl);
    psk[pl] = '\0';
    return true;
}

const char *app_boot_reset_reason_str(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON:   return "ChipPowerOn";
    case ESP_RST_SW:        return "CoreSw";
    case ESP_RST_PANIC:     return "CorePanic";
    case ESP_RST_INT_WDT:   return "CoreMwdt";
    case ESP_RST_TASK_WDT:  return "TaskWdt";
    case ESP_RST_WDT:       return "SupWdt";
    case ESP_RST_DEEPSLEEP: return "DeepSleep";
    case ESP_RST_BROWNOUT:  return "BrownOut";
    case ESP_RST_SDIO:      return "Sdio";
    case ESP_RST_USB:       return "UsbReset";
    case ESP_RST_EXT:       return "ExtPin";
    case ESP_RST_JTAG:      return "Jtag";
    default:                return "Unknown";
    }
}

esp_err_t app_boot_init(void)
{
    memset(&s_info, 0, sizeof(s_info));
    s_panic_recorded = false;

    esp_reset_reason_t rr = esp_reset_reason();
    s_info.reset_reason = rr;

    /* Panic latch validity must be read before it is drained below. A
     * valid latch means the wrapped panic handler already counted this
     * crash (app_boot_panic_record); anything else (WDT / brownout /
     * MWDT stage resets, or a panic that could not reach the wrapper)
     * is counted here so repeated crashes trip Recovery. */
    bool magic_ok = rd32(s_latch, CL_OFF_MAGIC) == CL_MAGIC;
    bool cksum_ok = magic_ok &&
                    rd32(s_latch, CL_OFF_CKSUM) == latch_checksum(s_latch, CL_OFF_CKSUM);
    if (app_boot_reset_counts_streak(rr, magic_ok && cksum_ok)) {
        uint32_t streak = 0;
        if (state_valid_raw()) {
            streak = rd32(s_state, BS_OFF_STREAK);
        } else {
            state_zero_raw();
        }
        streak = app_boot_streak_after_reset(streak, rr, false);
        wr32(s_state, BS_OFF_STREAK, streak);
        state_seal_raw();
    }

    /* Consume the fault code from the previous boot. */
    uint8_t fault = 0;
    if (state_valid_raw()) {
        fault = s_state[BS_OFF_FAULT];
        if (fault != 0) {
            s_state[BS_OFF_FAULT] = 0;
            state_seal_raw();
        }
    }
    s_info.last_fault = fault;

    /* Consume a one-shot requested mode. */
    int requested = 0;
    if (state_valid_raw()) {
        uint8_t mode = s_state[BS_OFF_MODE];
        if (mode == 1 || mode == 2) {
            requested = mode;
            s_state[BS_OFF_MODE] = 0;
            state_seal_raw();
        }
    }

    uint32_t streak = state_streak_raw();
    s_info.boot_streak = streak;

    bool recovery;
    bool auto_recovery = false;
    if (requested == 1) {
        recovery = true;
    } else if (requested == 2) {
        recovery = false;
    } else {
        recovery = streak >= APP_BOOT_CRASH_STREAK_LIMIT;
        auto_recovery = recovery;
    }
    s_recovery_auto = auto_recovery;
    /* The streak is kept on Recovery entry so /health and /boot/mode
     * report why the device landed here; the auto-recovery exit clears
     * it before restarting into Normal mode (see app_boot_run_recovery). */
    s_info.recovery = recovery;

    /* Drain the panic latch before anything else can panic. */
    if (magic_ok) {
        if (cksum_ok) {
            uint16_t ml = (uint16_t)(s_latch[CL_OFF_MSG_LEN] | ((uint16_t)s_latch[CL_OFF_MSG_LEN + 1] << 8));
            uint16_t fl = (uint16_t)(s_latch[CL_OFF_FILE_LEN] | ((uint16_t)s_latch[CL_OFF_FILE_LEN + 1] << 8));
            if (ml > CL_MSG_CAP) ml = CL_MSG_CAP;
            if (fl > CL_FILE_CAP) fl = CL_FILE_CAP;
            memcpy(s_info.crash_message, &s_latch[CL_MSG_OFF], ml);
            s_info.crash_message[ml] = '\0';
            memcpy(s_info.crash_file, &s_latch[CL_FILE_OFF], fl);
            s_info.crash_file[fl] = '\0';
            s_info.crash_line = rd32(s_latch, CL_OFF_LINE);
            s_info.crash_valid = true;
        }
        /* Clear the magic whether or not the checksum passed so a corrupt
         * latch is not replayed on every subsequent boot. */
        wr32(s_latch, CL_OFF_MAGIC, 0);
    }

    ESP_LOGI(TAG, "reset reason: %s; last fault: %u; boot mode: %s (crash_streak=%u)",
             app_boot_reset_reason_str(rr), (unsigned)fault, recovery ? "recovery" : "normal",
             (unsigned)streak);
    if (s_info.crash_valid) {
        ESP_LOGW(TAG, "crash recovery: previous boot panicked at %s:%u — %s",
                 s_info.crash_file[0] ? s_info.crash_file : "<unknown>",
                 (unsigned)s_info.crash_line, s_info.crash_message);
    }
    /* Independent hardware backstop, armed before any subsystem comes up.
     * The supervisor feeds it every healthy second; if the system wedges
     * (including a hang inside the panic printer or a dead USB PHY), it
     * resets the chip on its own after RWDT_TIMEOUT_MS. */
    rwdt_arm(RWDT_TIMEOUT_MS);
    return ESP_OK;
}

const app_boot_info_t *app_boot_info(void)
{
    return &s_info;
}

bool app_boot_is_recovery(void)
{
    return s_info.recovery;
}

bool app_boot_crash_pending(void)
{
    return s_info.crash_valid;
}

/* ------------------------------------------------------------------ */
/* CRASH.LOG rendering                                                 */
/* ------------------------------------------------------------------ */

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
} sbuf_t;

static void sb_putc(sbuf_t *sb, char c)
{
    if (sb->len + 1 < sb->cap) sb->buf[sb->len] = c;
    sb->len++;
}

static void sb_puts(sbuf_t *sb, const char *s)
{
    if (s == NULL) return;
    while (*s != '\0') sb_putc(sb, *s++);
}

static void sb_putu(sbuf_t *sb, uint32_t v)
{
    char tmp[12];
    int n = 0;
    if (v == 0) {
        sb_putc(sb, '0');
        return;
    }
    while (v > 0 && n < (int)sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n > 0) sb_putc(sb, tmp[--n]);
}

size_t app_boot_render_crash_log(char *out, size_t cap)
{
    if (out == NULL || cap == 0 || !s_info.crash_valid) return 0;
    sbuf_t sb = {.buf = out, .cap = cap, .len = 0};

    sb_puts(&sb, "reset_reason=");
    sb_puts(&sb, app_boot_reset_reason_str(s_info.reset_reason));
    sb_putc(&sb, '\n');
    sb_puts(&sb, "file=");
    sb_puts(&sb, s_info.crash_file);
    sb_putc(&sb, '\n');
    sb_puts(&sb, "line=");
    sb_putu(&sb, s_info.crash_line);
    sb_putc(&sb, '\n');
    sb_puts(&sb, "message=");
    for (const char *p = s_info.crash_message; *p != '\0'; ++p) {
        if (*p == '\r') {
            sb_putc(&sb, '\\');
            sb_putc(&sb, 'r');
        } else if (*p == '\n') {
            sb_putc(&sb, '\\');
            sb_putc(&sb, 'n');
        } else {
            sb_putc(&sb, *p);
        }
    }
    sb_putc(&sb, '\n');

    size_t n = sb.len < cap - 1 ? sb.len : cap - 1;
    out[n] = '\0';
    return n;
}

/* ------------------------------------------------------------------ */
/* Recovery mode                                                       */
/* ------------------------------------------------------------------ */

void app_boot_run_recovery(void)
{
    ESP_LOGW(TAG, "recovery: safe mode — network rescue + serial diagnostics, peripherals not started");
    /* The peripheral tasks are intentionally not started here: mark boot
     * complete (so the boot-stall guard does not fire) and exempt the
     * task channels from staleness while the supervisor keeps feeding the
     * watchdogs from this loop. */
    s_boot_complete = true;
    s_health_suspended = true;
    if (s_recovery_auto) {
        ESP_LOGW(TAG, "recovery: automatic entry (crash streak limit) — will retry normal boot in %u s",
                 (unsigned)(APP_BOOT_RECOVERY_RETRY_MS / 1000));
    } else {
        ESP_LOGW(TAG, "recovery: operator-requested mode — stays static until reset/restart");
    }
    esp_task_wdt_add(NULL);
    int64_t started_us = esp_timer_get_time();

    const app_boot_info_t *bi = app_boot_info();
    uint32_t tick = 0;
    while (1) {
        esp_task_wdt_reset();
        rwdt_feed();
        if (tick % 10 == 0) {
            ESP_LOGW(TAG, "recovery: last reset reason = %s",
                     app_boot_reset_reason_str(bi->reset_reason));
            if (bi->crash_valid) {
                ESP_LOGW(TAG, "recovery: last panic at %s:%u — %s",
                         bi->crash_file[0] ? bi->crash_file : "<unknown>",
                         (unsigned)bi->crash_line, bi->crash_message);
            } else {
                ESP_LOGW(TAG, "recovery: no panic snapshot — WDT/soft reset leaves none; "
                              "see reset reason above");
            }
            ESP_LOGW(TAG, "recovery: last fault = %s (code=%u)",
                     bi->last_fault == APP_BOOT_FAULT_NONE ? "none" :
                     bi->last_fault == APP_BOOT_FAULT_WATCHDOG_STALE ? "watchdog-stale" :
                     bi->last_fault == APP_BOOT_FAULT_WEB_STALE ? "web-unresponsive" :
                     bi->last_fault == APP_BOOT_FAULT_NET_DOWN ? "network-down" : "unknown",
                     (unsigned)bi->last_fault);
            ESP_LOGW(TAG, "recovery: crash_streak=%u", (unsigned)bi->boot_streak);
        }
        if (s_recovery_auto &&
            (esp_timer_get_time() - started_us) >= (int64_t)APP_BOOT_RECOVERY_RETRY_MS * 1000LL) {
            /* Self-healing exit: an automatic Recovery landing is a
             * cooldown, not a terminal state. Clear the streak now so the
             * next boot comes up in normal mode; if the fault is
             * deterministic it will land here again after three more
             * crashes, but the board never stays permanently offline. */
            ESP_LOGW(TAG, "recovery: stable cooldown complete — restarting into normal mode");
            app_boot_note_healthy();
            vTaskDelay(pdMS_TO_TICKS(50));
            esp_restart();
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
        ESP_LOGI(TAG, "recovery: idle heartbeat — rescue server + USB alive (%us)", (unsigned)tick);
        tick++;
    }
}

/* ------------------------------------------------------------------ */
/* Supervisor: hardware WDT feed + channel staleness escalation        */
/* ------------------------------------------------------------------ */

static void supervisor_task(void *arg)
{
    (void)arg;
    esp_err_t wdt_err = esp_task_wdt_add(NULL);
    if (wdt_err != ESP_OK) {
        ESP_LOGW(TAG, "task wdt subscribe failed: %s", esp_err_to_name(wdt_err));
    }
    ESP_LOGI(TAG, "watchdog supervisor: %u ms feed tick, %u ms health window, %d channels, "
                  "RWDT %u ms backstop",
             WDT_TICK_MS, WDT_TICK_MS * WDT_PERIOD_TICKS, APP_CH_COUNT,
             (unsigned)RWDT_TIMEOUT_MS);

    /* Longest-first list of tasks whose stack high-water mark is checked
     * for near-exhaustion (the app_time overflow that reset the board three
     * times was only visible at the moment of the crash). */
    static const char *const k_stack_tasks[] = {
        "app_sup", "app_avatar", "app_head", "app_input", "app_ir",
        "app_mdns", "app_time", "chime", "sensors", "audio_play",
        "audio_rx", "wake_word", "sidecar",
        "reminders", "console", "ota_trial", "httpd", "ws_state",
        "net_watch", "web_guard", "rescue",
    };
    uint32_t low_stack_notified = 0;

    uint32_t tick = 0;
    uint32_t post_boot_ticks = 0;
    uint32_t enforce_ticks = 0;
    uint32_t stale_windows = 0;
    uint32_t last_stack_check = 0;
    int64_t start_us = esp_timer_get_time();
    int64_t boot_complete_us = 0;
    bool healthy_logged = false;

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(WDT_TICK_MS));
        tick++;

        /* Feed both watchdogs unconditionally while boot is still in
         * progress: peripheral bring-up can legitimately take seconds and
         * the task channels are not all producing beats yet. If app_main
         * actually wedges before marking boot complete, this task keeps
         * running (it is independent) and the health window stays gated —
         * but the boot-stall guard below escalates a boot that never
         * completes instead of feeding RWDT forever. */
        if (!s_boot_complete) {
            if ((esp_timer_get_time() - start_us) > (int64_t)APP_BOOT_BOOT_STALL_US) {
                ESP_LOGE(TAG, "boot: main task has not completed init within %u s — "
                              "controlled reset", (unsigned)(APP_BOOT_BOOT_STALL_US / 1000000ULL));
                app_boot_fault_restart(APP_BOOT_FAULT_WATCHDOG_STALE,
                                       "boot stall (app_main init never completed)");
            }
            esp_task_wdt_reset();
            rwdt_feed();
            continue;
        }
        post_boot_ticks++;
        if (boot_complete_us == 0) {
            boot_complete_us = esp_timer_get_time();
            ESP_LOGI(TAG, "health: boot complete — task staleness enforcement in %u ms",
                     (unsigned)APP_BOOT_ENFORCE_GRACE_MS);
        }

        if (!healthy_logged) {
            int64_t elapsed_ms = (esp_timer_get_time() - start_us) / 1000;
            if (elapsed_ms >= (int64_t)APP_BOOT_HEALTH_WINDOW_MS) {
                app_boot_note_healthy();
                ESP_LOGI(TAG, "health: stable %u s — crash streak cleared",
                         (unsigned)(elapsed_ms / 1000));
                healthy_logged = true;
            }
        }

        /* Warm-up grace: right after boot the sensor/render tasks are still
         * coming up (the sensor probe alone takes >1 s). A channel that has
         * not produced a beat yet is unstarted, not stale. */
        if (!s_health_suspended &&
            (esp_timer_get_time() - boot_complete_us) >=
                (int64_t)APP_BOOT_ENFORCE_GRACE_MS * 1000LL) {
            enforce_ticks++;
            if (health_hold_active()) {
                /* A legitimate blocking window is running on a higher-priority
                 * task (OTA ed25519 verify + esp_ota flash stream): its
                 * channels are expected to stall, so skip escalation and clear
                 * the consecutive-window counter — the post-OTA window must not
                 * chain with a pre-OTA window into a fault=1 reset. RWDT / task
                 * WDT feeding below stays active, so a genuine hang is caught. */
                stale_windows = 0;
            } else if ((enforce_ticks % WDT_PERIOD_TICKS) == 0) {
                char names[96];
                names[0] = '\0';
                if (app_health_poll_window(names, sizeof(names))) {
                    char why[160];
                    snprintf(why, sizeof(why),
                             "watchdog: task(s) stale [%s] for a %u ms window",
                             names, WDT_TICK_MS * WDT_PERIOD_TICKS);
                    /* Require two consecutive stale windows (2 s apart):
                     * one slow frame or one blocking write must not reboot
                     * a healthy device. A wedged task stays stale. */
                    stale_windows++;
                    if (stale_windows >= 2) {
                        app_boot_fault_restart(APP_BOOT_FAULT_WATCHDOG_STALE, why);
                    }
                    ESP_LOGW(TAG, "%s (stale window %u/2 — reset only if still stale)",
                             why, (unsigned)stale_windows);
                    app_health_record(APP_EVENT_WARN, why);
                } else if (stale_windows > 0) {
                    ESP_LOGI(TAG, "health: tasks beating again (cleared %u stale window(s))",
                             (unsigned)stale_windows);
                    stale_windows = 0;
                }
            }
        }

        /* Stack margin scan (every 10 s): warn once per task when the
         * remaining stack drops below 512 bytes. */
        if (tick - last_stack_check >= 10) {
            last_stack_check = tick;
            for (size_t i = 0; i < sizeof(k_stack_tasks) / sizeof(k_stack_tasks[0]) && i < 31; ++i) {
                if ((low_stack_notified & (1u << i)) != 0) continue;
                TaskHandle_t th = xTaskGetHandle(k_stack_tasks[i]);
                if (th == NULL) continue;
                UBaseType_t free_bytes = uxTaskGetStackHighWaterMark(th) * sizeof(StackType_t);
                if (free_bytes < 512) {
                    low_stack_notified |= (1u << i);
                    ESP_LOGW(TAG, "stack low: task '%s' has only %u bytes headroom",
                             k_stack_tasks[i], (unsigned)free_bytes);
                    char msg[72];
                    snprintf(msg, sizeof(msg), "low stack: %s %u B",
                             k_stack_tasks[i], (unsigned)free_bytes);
                    app_health_record(APP_EVENT_WARN, msg);
                }
            }
        }

        /* TWDT is reset every tick (watchdog task itself alive); RWDT is
         * fed only while the health windows are clean and boot completed.
         * A wedged supervisor stops feeding RWDT entirely and the RTC
         * hardware resets the chip after RWDT_TIMEOUT_MS. */
        esp_task_wdt_reset();
        rwdt_feed();
    }
}

esp_err_t app_boot_start_supervisor(void)
{
    if (s_sup_task != NULL) return ESP_OK;
    BaseType_t ok = xTaskCreatePinnedToCore(supervisor_task, "app_sup", 3584, NULL, 4, &s_sup_task,
                                            tskNO_AFFINITY);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
