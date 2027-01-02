#pragma once

#include <esp_err.h>
#include <esp_system.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Mirrors crates/stackchan-firmware/src/{crash,boot_state,watchdog}.rs:
 * RTC-backed crash latch + boot state, crash-streak → Recovery mode,
 * hardware/software watchdog escalation and the /boot/mode surface. */

#define APP_BOOT_CRASH_STREAK_LIMIT  3u
#define APP_BOOT_HEALTH_WINDOW_MS    180000u
#define APP_BOOT_RECOVERY_RETRY_MS   60000u
#define APP_BOOT_ENFORCE_GRACE_MS    10000u  /* quiet window after boot before enforcing task staleness */
#define APP_BOOT_BOOT_STALL_US       45000000LL  /* boot must finish within 45 s */
#define APP_BOOT_FAULT_NONE          0u
#define APP_BOOT_FAULT_WATCHDOG_STALE 1u
#define APP_BOOT_FAULT_WEB_STALE     2u
#define APP_BOOT_FAULT_NET_DOWN      3u

/// Pre-reset hook: called on the supervisor's controlled-reset path before
/// the chip restarts (main registers a safe-stop that releases servo
/// torque). Must be bounded; it runs on the watchdog task.
typedef void (*app_boot_pre_reset_hook_t)(void);
void app_boot_set_pre_reset_hook(app_boot_pre_reset_hook_t hook);

typedef struct {
    esp_reset_reason_t reset_reason;
    bool recovery;              /* this boot came up in Recovery mode */
    uint32_t boot_streak;       /* streak observed before any clear */
    uint8_t last_fault;         /* fault code recorded by previous boot */
    bool crash_valid;           /* panic snapshot drained from RTC latch */
    char crash_message[257];
    char crash_file[113];
    uint32_t crash_line;
} app_boot_info_t;

/// Must be the first call in app_main(): reads the hardware reset cause,
/// counts WDT resets toward the crash streak, consumes the pending boot
/// mode + fault, decides Normal vs Recovery and drains the crash latch.
esp_err_t app_boot_init(void);

const app_boot_info_t *app_boot_info(void);
bool app_boot_is_recovery(void);

/// Live crash streak from RTC boot state (0 when no state yet).
uint32_t app_boot_crash_streak(void);

/// Human-readable reset cause token for CRASH.LOG / logs.
const char *app_boot_reset_reason_str(esp_reset_reason_t reason);

/// True when a reset with this cause must be counted toward the crash
/// streak at boot. The wrapped panic handler (`app_panic.c`) already
/// counts every panic it latches, so a valid panic latch means "already
/// counted, do not double". Resets that never run the panic hook (RWDT /
/// brownout / MWDT stage resets, or a panic that could not reach the
/// wrapper, e.g. flash cache off) leave the latch invalid and are counted
/// here. Normal operator resets (power-on / software / USB / JTAG) are
/// never counted.
static inline bool app_boot_reset_counts_streak(esp_reset_reason_t rr,
                                                bool panic_latch_valid)
{
    if (panic_latch_valid) return false;
    switch (rr) {
    case ESP_RST_PANIC:
    case ESP_RST_TASK_WDT:
    case ESP_RST_INT_WDT:
    case ESP_RST_WDT:
    case ESP_RST_BROWNOUT:
    case ESP_RST_CPU_LOCKUP:
        return true;
    default:
        return false;
    }
}

/// Crash streak for the next boot: `prev` bumped (saturating at 255)
/// when the reset counts. Pure so the host test can pin the accounting.
static inline uint32_t app_boot_streak_after_reset(uint32_t prev,
                                                   esp_reset_reason_t rr,
                                                   bool panic_latch_valid)
{
    if (prev < 255 && app_boot_reset_counts_streak(rr, panic_latch_valid)) prev++;
    return prev;
}

/// Clear the crash streak after a healthy window (180 s).
void app_boot_note_healthy(void);

/// Persist the boot mode for the NEXT reset (consumed once).
void app_boot_request_mode(bool recovery);

/// Count a controlled fault toward the crash streak before resetting.
void app_boot_note_fault(uint8_t code);

/// Central controlled-reset path: count the fault, log `why`, run the
/// registered pre-reset safe-stop hook, then restart. Never returns.
/// Used by the health supervisor and the HTTP control-plane guard so every
/// recovery path releases servo torque before the reset edge.
void app_boot_fault_restart(uint8_t code, const char *why) __attribute__((noreturn));

/// Boot-phase gate: the supervisor feeds the watchdogs from the moment it
/// starts, but only enforces per-task staleness after the full boot has
/// completed (otherwise slow peripheral init would look like a dead task).
void app_boot_mark_boot_complete(void);
bool app_boot_boot_complete(void);

/// Suspend task-staleness enforcement for the rest of this boot (Recovery
/// mode: peripherals/tasks are intentionally not started). RWDT feeding
/// and the boot-stall guard stay active.
void app_boot_suspend_health_enforcement(void);
/// Bound the supervisor's stale-channel escalation for `hold_ms` (the OTA
/// flash window): while active the supervisor keeps feeding RWDT / the
/// IDF task WDT but skips the per-task staleness escalation, so a
/// legitimate multi-second blocking window (ed25519 verify + esp_ota
/// stream) cannot trip a fault=1 controlled reset on an unrelated channel
/// (input/mdns). It self-expires after `hold_ms` even if the release is
/// missed, so a genuinely wedged task is still escalated once the window
/// has passed. The hardware watchdogs stay the backstop throughout.
void app_boot_hold_health_enforcement(uint32_t hold_ms, const char *why);

/// Clear a pending hold early. No-op when no hold is in flight.
void app_boot_release_health_enforcement(void);

/// Mirror Wi-Fi credentials into RTC RAM for the next boot.
void app_boot_cache_wifi(const char *ssid, const char *psk);
bool app_boot_cached_wifi(char *ssid, size_t ssid_cap, char *psk, size_t psk_cap);

/// True when a panic snapshot was drained at boot and not yet saved.
bool app_boot_crash_pending(void);

/// Render the CRASH.LOG body (key=value lines). Returns bytes written.
size_t app_boot_render_crash_log(char *out, size_t cap);

/// Static Recovery mode: serial diagnostics only, feeds the WDT, never
/// returns (mirrors Rust's recovery image).
void app_boot_run_recovery(void) __attribute__((noreturn));

/// Start the 1 s supervisor: feeds the hardware task WDT, evaluates the
/// 2 s channel health window and escalates a stale window to a counted
/// controlled reset.
esp_err_t app_boot_start_supervisor(void);

/// Panic-path entry called from the wrapped panic handler (IRAM-safe,
/// no allocation): encode the snapshot into the RTC latch and bump the
/// crash streak.
void app_boot_panic_record(const char *message, const char *file, uint32_t line);

#ifdef __cplusplus
}
#endif
