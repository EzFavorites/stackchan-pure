#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Pure-C desktop (NUS) wire protocol, ported from
 * `crates/stackchan-desktop-protocol` (host-testable, no ESP-IDF).
 *
 * The desktop sends newline-delimited UTF-8 JSON on the NUS RX
 * characteristic; the device replies with newline-delimited JSON on
 * NUS TX. This module owns the byte accumulator (LineFramer) and the
 * JSON surface — inbound command parsing (cmd / evt / time /
 * snapshot) and outbound builders (permission / ack / status).
 *
 * BLE notifies fragment at the MTU boundary, so the framer absorbs
 * raw byte slices and yields complete lines (`\n`-terminated, trailing
 * `\r` stripped). See stackchan_desktop_framer_push().
 */

#define STACKCHAN_DESKTOP_MAX_LINE 8192u
#define STACKCHAN_DESKTOP_MAX_STR 128u
#define STACKCHAN_DESKTOP_MAX_FIELD 128u

typedef struct {
    uint8_t buf[STACKCHAN_DESKTOP_MAX_LINE];
    size_t len;
    size_t overflow; /* bytes discarded past the line cap; 0 = healthy */
} stackchan_desktop_framer_t;

/* Inbound message kinds. */
typedef enum {
    STACKCHAN_DESKTOP_INBOUND_SNAPSHOT = 0,
    STACKCHAN_DESKTOP_INBOUND_TURN,
    STACKCHAN_DESKTOP_INBOUND_TIME_SYNC,
    STACKCHAN_DESKTOP_INBOUND_CMD,
} stackchan_desktop_inbound_kind_t;

/* `cmd` discriminator. */
typedef enum {
    STACKCHAN_DESKTOP_CMD_OWNER = 0,
    STACKCHAN_DESKTOP_CMD_STATUS,
    STACKCHAN_DESKTOP_CMD_SET_NAME,
    STACKCHAN_DESKTOP_CMD_UNPAIR,
    STACKCHAN_DESKTOP_CMD_CHAR_BEGIN,
    STACKCHAN_DESKTOP_CMD_FILE,
    STACKCHAN_DESKTOP_CMD_CHUNK,
    STACKCHAN_DESKTOP_CMD_FILE_END,
    STACKCHAN_DESKTOP_CMD_CHAR_END,
    STACKCHAN_DESKTOP_CMD_UNKNOWN,
} stackchan_desktop_cmd_kind_t;

typedef struct {
    stackchan_desktop_cmd_kind_t kind;
    /* Strings are NUL-terminated; empty when the field is absent. */
    char name[STACKCHAN_DESKTOP_MAX_STR];
    char path[STACKCHAN_DESKTOP_MAX_STR];
    uint32_t total;
    uint32_t size;
    /* Chunk is base64 in the wire form; stored as decoded bytes. */
    uint8_t chunk[STACKCHAN_DESKTOP_MAX_LINE];
    size_t chunk_len;
} stackchan_desktop_cmd_t;

/* Time sync payload. */
typedef struct {
    int64_t epoch_secs;
    int32_t tz_offset_secs;
} stackchan_desktop_time_sync_t;

/* Parsed inbound message. */
typedef struct {
    stackchan_desktop_inbound_kind_t kind;
    stackchan_desktop_cmd_t cmd;
    stackchan_desktop_time_sync_t time;
    /* Snapshot fields are captured verbatim (strings copied). */
    char msg[STACKCHAN_DESKTOP_MAX_STR];
    uint32_t total;
    uint32_t running;
    uint32_t waiting;
    uint64_t tokens;
    uint64_t tokens_today;
    /* Pending permission prompt (`prompt` object; absent/null = none). */
    bool prompt_present;
    char prompt_id[STACKCHAN_DESKTOP_MAX_STR];
    char prompt_tool[STACKCHAN_DESKTOP_MAX_STR];
    char prompt_hint[STACKCHAN_DESKTOP_MAX_STR];
} stackchan_desktop_inbound_t;

/* Parse result codes. */
typedef enum {
    STACKCHAN_DESKTOP_OK = 0,
    STACKCHAN_DESKTOP_ERR_EMPTY = -1,
    STACKCHAN_DESKTOP_ERR_INVALID_UTF8 = -2,
    STACKCHAN_DESKTOP_ERR_MALFORMED = -3,
    STACKCHAN_DESKTOP_ERR_MISSING_FIELD = -4,
    STACKCHAN_DESKTOP_ERR_BAD_VALUE = -5,
    STACKCHAN_DESKTOP_ERR_UNKNOWN_KIND = -6,
    STACKCHAN_DESKTOP_ERR_INVALID_BASE64 = -7,
} stackchan_desktop_err_t;

/* --- Line framer --- */

void stackchan_desktop_framer_init(stackchan_desktop_framer_t *f);
/* Absorb a chunk; append completed lines (each a NUL-terminated line)
 * to `out` (array of `out_cap` buffers of `line_cap` bytes). Returns
 * the number of lines pushed. */
size_t stackchan_desktop_framer_push(stackchan_desktop_framer_t *f,
                                     const uint8_t *chunk, size_t len,
                                     uint8_t *out[], size_t out_cap,
                                     size_t line_cap);
void stackchan_desktop_framer_reset(stackchan_desktop_framer_t *f);
size_t stackchan_desktop_framer_pending(const stackchan_desktop_framer_t *f);

/* --- Inbound parse --- */

/* Parse one complete line (no trailing newline) into `out`. */
int stackchan_desktop_parse_inbound(const uint8_t *line, size_t len,
                                    stackchan_desktop_inbound_t *out);

/* Path safety for Cmd::File (port of is_safe_relative_path). */
bool stackchan_desktop_is_safe_relative_path(const char *path);

/* --- Outbound builders (return bytes written, or negative on error) --- */

/* `{"cmd":"permission","id":"<id>","decision":"once|deny"}\n` */
int stackchan_desktop_build_permission(uint8_t *buf, size_t cap,
                                       const char *id, const char *decision);

/* `{"cmd":"<cmd>","ok":true,"n":<n>}` (error string optional) */
int stackchan_desktop_build_ack(uint8_t *buf, size_t cap, const char *cmd,
                                bool ok, uint32_t n, const char *error);

/* `{"cmd":"status","data":{...}}\n` — name, sec, battery, sys, stats. */
int stackchan_desktop_build_status_ack(uint8_t *buf, size_t cap,
                                       const char *name, bool sec,
                                       int battery_pct, int battery_mv,
                                       int battery_ma, bool battery_usb,
                                       uint32_t uptime_secs,
                                       uint32_t heap_free_bytes,
                                       uint32_t approvals, uint32_t denies,
                                       uint32_t velocity, uint32_t naps,
                                       uint32_t level);

#ifdef __cplusplus
}
#endif
