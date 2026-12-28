#!/usr/bin/env bash
# Unified USB device toolchain for StackChan CoreS3.
#
# WHY THIS EXISTS
#   Before this script, flashing/logging was hand-assembled every time:
#     - serial port name kept changing (cu.usbmodem101/1101/1201/...)
#     - 4 flash offsets typed by hand
#     - `cat`/python opened the USB-Serial-JTAG port and asserted DTR,
#       yanking the chip into download mode
#     - espflash and a second reader fought over the same port
#   This script fixes all four by making them deterministic.
#
# HARD RULES (learned from real failures, do not break these):
#   1. ONE READER ONLY. Never run `cat`/python/screen while espflash is
#      attached. A second open asserts DTR and resets the chip.
#   2. FLASH writes each partition in its OWN espflash connection (per-block
#      `write-bin`, never one 15 MB merged.bin). A single large connection on
#      the USB-Serial-JTAG reliably times out mid-deflate and can leave the
#      chip stuck in download mode (2026-12-28). Kiri's Docker VM cannot pass
#      through macOS serial devices, so esptool in Docker is not usable here.
#   3. MONITOR/LOG must NOT use `-b usb-reset`: it connects but delivers no
#      app console output. Use espflash monitor default reset + hard-reset.
#   4. Flash and log are separate steps, never concurrent.
#   5. NO RAW SERIAL OPEN. No pyserial/cat/docker direct serial access.
#      pyserial's default dtr=True/rts=True on the ESP32-S3
#      USB-Serial-JTAG port issues a USB reset at open() (the 2026-12-25
#      incident: reset_reason=UsbReset, ioreg 0 children, kiri usb list
#      empty). The ONLY allowed opening path is tools/serial_guard.py,
#      which opens with O_NOCTTY|O_NONBLOCK and NEVER touches DTR/RTS
#      (any transition -- assert or clear -- resets USB-Serial-JTAG; even
#      pyserial's "benign" TIOCMBIC reset the chip), and refuses an
#      already-open port (ONE READER ONLY). Every subcommand below goes
#      through it (require_port -> serial_guard.py check).
#   6. PREFLIGHT BEFORE TOUCHING THE DEVICE. Run ./tools/device.sh
#      preflight before flash/log/monitor; it reports USB presence
#      (ioreg), Kiri passthrough, HTTP health and SD mount, and tells you
#      the manual action (replug / power-cycle) when something is missing.
#
# USAGE
#   ./tools/device.sh preflight [--strict]   # read-only health report
#   ./tools/device.sh ports                 # list candidate serial ports
#   ./tools/device.sh guard [PORT]          # refuse a busy port (ONE READER)
#   ./tools/device.sh flash [PORT]          # per-partition writes + version check
#   ./tools/device.sh log [SEC] [MODE] [PORT]
#                                           # capture serial log to logs/*.log
#                                           #   SEC  : seconds, default 20
#                                           #   MODE : boot (hard-reset, full boot log)
#                                           #          live (no-reset, attach to running app)
#   ./tools/device.sh monitor [PORT]        # interactive console (you type commands)
#
# Environment overrides:
#   DOCKER         path to docker CLI (auto-detected, incl. Kiri.app)
#   ESPFLASH       path to espflash (auto-detected from ~/export-esp.sh)
#   LOG_DIR        log output dir (default: <project>/logs)
#   DEVICE_IP      device HTTP IP (default 192.168.1.11)
#   KIRI           path to kiri CLI (auto-detected)
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$PROJECT_DIR"
GUARD="$PROJECT_DIR/tools/serial_guard.py"

resolve_docker() {
    if [ -n "${DOCKER:-}" ] && [ -x "$DOCKER" ]; then echo "$DOCKER"; return; fi
    if command -v docker >/dev/null 2>&1; then command -v docker; return; fi
    local kiri="/Applications/Kiri.app/Contents/Resources/bin/docker"
    if [ -x "$kiri" ]; then echo "$kiri"; return; fi
    return 1
}

# --- Kiri CLI discovery ------------------------------------------------
resolve_kiri() {
    if [ -n "${KIRI:-}" ] && [ -x "$KIRI" ]; then echo "$KIRI"; return; fi
    if command -v kiri >/dev/null 2>&1; then command -v kiri; return; fi
    if [ -x "$HOME/.kiri/bin/kiri" ]; then echo "$HOME/.kiri/bin/kiri"; return; fi
    local app="/Applications/Kiri.app/Contents/Resources/bin"
    if [ -x "$app/kiri" ]; then echo "$app/kiri"; return; fi
    # Some Kiri installs expose kiri under the app Resources root.
    local root="/Applications/Kiri.app/Contents/Resources"
    if [ -d "$root" ]; then
        local cand
        for cand in "$root"/kiri "$root"/bin/kiri; do
            [ -x "$cand" ] && { echo "$cand"; return; }
        done
    fi
    return 1
}

# Load Rust/espflash toolchain if present (espflash lives in ~/.cargo/bin).
if [ -f "$HOME/export-esp.sh" ]; then
    # shellcheck disable=SC1091
    source "$HOME/export-esp.sh" >/dev/null 2>&1 || true
fi
export PATH="$HOME/.cargo/bin:$PATH"

ESPFLASH_BIN="${ESPFLASH:-}"
if [ -z "$ESPFLASH_BIN" ]; then
    ESPFLASH_BIN="$(command -v espflash 2>/dev/null || true)"
fi
if [ -z "$ESPFLASH_BIN" ]; then
    echo "error: espflash not found. Install espflash or set ESPFLASH env var." >&2
    exit 1
fi


# --- Port discovery -----------------------------------------------------
# CoreS3 enumerates as a USB-Serial-JTAG CDC device: /dev/cu.usbmodem*.
# Pick the newest-present one; allow explicit override as $1 where relevant.
detect_port() {
    local found=()
    local p
    for p in /dev/cu.usbmodem* /dev/cu.usbserial* /dev/ttyUSB*; do
        [ -e "$p" ] && found+=("$p")
    done
    if [ ${#found[@]} -eq 0 ]; then
        return 1
    fi
    printf '%s\n' "${found[0]}"
}

# Guard check: single-reader + no-DTR/RTS enforcement. This is the ONLY
# allowed way to open the port; every command below routes through it.
guard_check() {
    local p="$1"
    python3 "$GUARD" check "$p"
}

require_port() {
    local p="${1:-}"
    if [ -z "$p" ]; then
        p="$(detect_port)" || {
            echo "error: no serial port found. Is the device powered and plugged in?" >&2
            echo "       run '$0 ports' to see candidates." >&2
            exit 1
        }
    fi
    if [ ! -e "$p" ]; then
        echo "error: port '$p' does not exist." >&2
        exit 1
    fi
    # Refuse to run if another process already holds the port (DTR fight).
    if ! guard_check "$p"; then
        echo "error: port '$p' is already open or locked." >&2
        echo "       close the other reader first (ONE READER ONLY)." >&2
        exit 1
    fi
    printf '%s' "$p"
}

# --- HTTP helpers (stdlib urllib only: no curl/jq dependency) ----------
# device_health <ip> -> prints "PORT\tVERSION\tUPTIME\tRESET_REASON\n" and
# exit 0 when a REAL device answered. A body is only accepted if it parses
# as JSON and carries `uptime_ms` (app_core_health_json / rescue r_health).
# This is what keeps a wrong-200 from counting as "online": on this Mac Kiri
# serves its container UI at http://127.0.0.1/health, and the firmware's own
# JSON is the only thing with uptime_ms.
device_health() {
    python3 - "$1" <<'PY'
import json, sys, urllib.request, urllib.error
ip = sys.argv[1]
opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))

def fetch(path, port=""):
    url = "http://%s%s%s" % (ip, port, path)
    try:
        with opener.open(url, timeout=3) as r:
            return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()
    except Exception:
        return None, b""

for port, label in (("", "80"), (":8081", "8081")):
    code, body = fetch("/health", port)
    if code != 200:
        continue
    try:
        d = json.loads(body.decode("utf-8", "replace"))
    except Exception:
        continue
    if not isinstance(d, dict) or "uptime_ms" not in d:
        continue          # not our firmware: another service answered
    print("%s\t%s\t%s\t%s" % (label, d.get("version", "-"),
                              d.get("uptime_ms"), d.get("reset_reason", "-")))
    sys.exit(0)
sys.exit(1)
PY
}

# sd_state <ip> -> prints 'yes'/'no'/'unknown(...)'. SD state comes from
# GET /crash on the dashboard server: 200 = content (mounted),
# 404 = 'no crash recorded' (mounted), 503 = 'no SD card mounted'.
sd_state() {
    python3 - "$1" <<'PY'
import sys, urllib.request, urllib.error
ip = sys.argv[1]
opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
for port in ("", ":8081"):
    try:
        with opener.open("http://%s%s/crash" % (ip, port), timeout=3) as r:
            code, body = r.status, r.read()
    except urllib.error.HTTPError as e:
        code, body = e.code, e.read()
    except Exception:
        continue
    text = body.decode("utf-8", "replace")
    if "no SD card mounted" in text or code == 503:
        print("no")
    elif code in (200, 404):
        print("yes")
    else:
        print("unknown(http %d)" % code)
    sys.exit(0)
print("unknown(no response)")
PY
}

# --- Commands -----------------------------------------------------------
cmd_ports() {
    echo "Candidate serial ports:"
    local any=0
    local p
    for p in /dev/cu.usbmodem* /dev/cu.usbserial* /dev/ttyUSB*; do
        [ -e "$p" ] || continue
        any=1
        echo "  $p"
    done
    [ "$any" -eq 1 ] || echo "  (none — is the device powered and plugged in?)"
}

# preflight: read-only health report. --strict exits nonzero when any
# critical item (USB presence, HTTP online, SD mounted) is missing.
cmd_preflight() {
    local strict=0 ip="${DEVICE_IP:-192.168.1.11}"
    while [ $# -gt 0 ]; do
        case "$1" in
            --strict) strict=1; shift ;;
            --ip) ip="$2"; shift 2 ;;
            *) echo "error: unknown preflight arg '$1' (expected --strict)" >&2; exit 1 ;;
        esac
    done

    echo "=== device.sh preflight ($(date '+%F %T')) ==="
    echo "device IP: $ip"

    local miss=0
    local anyport=0

    # 1. Candidate serial ports + lsof holders.
    echo ""
    echo "--- serial ports ---"
    local p holder
    for p in /dev/cu.usbmodem* /dev/cu.usbserial* /dev/ttyUSB*; do
        [ -e "$p" ] || continue
        anyport=1
        holder=""
        if command -v lsof >/dev/null 2>&1; then
            holder="$(lsof -nP "$p" 2>/dev/null | tail -n +2 | awk '{print $1, $2}' | sort -u | tr '\n' ' ' || true)"
        fi
        if [ -n "$holder" ]; then
            echo "  $p  OPEN BY: $holder"
        else
            echo "  $p  (free)"
        fi
    done
    if [ "$anyport" -eq 0 ]; then
        echo "  (none — device not on USB)"
        miss=1
    fi

    # 2. ioreg USB presence (ESP32-S3 USB-Serial-JTAG).
    echo ""
    echo "--- ioreg IOUSB ---"
    local ioreg_out ioreg_children=0 ioreg_found=0
    ioreg_out="$(ioreg -p IOUSB 2>/dev/null || true)"
    # Count real USB device nodes (exclude the root and the XHCI
    # controllers themselves, which ioreg indents at the same level as
    # the root's children).
    ioreg_children="$(printf '%s\n' "$ioreg_out" | awk '/\+-o/ && !/Root|AppleT8122USBXHCI/ {n++} END{print n+0}')"
    if printf '%s\n' "$ioreg_out" | grep -qi 'USB JTAG\|serial debug\|0x303a\|Espressif'; then
        ioreg_found=1
        echo "  USB-Serial-JTAG / Espressif (vendor 0x303a) device present"
    else
        echo "  no USB-Serial-JTAG / Espressif device in IOUSB tree"
    fi
    echo "  device nodes under XHCI controllers: $ioreg_children"
    if [ "$ioreg_children" -eq 0 ]; then
        echo "  WARNING: zero USB children (device lost from the bus)"
        miss=1
    elif [ "$ioreg_found" -eq 0 ]; then
        echo "  WARNING: USB children exist but no Espressif/USB-JTAG match"
        miss=1
    fi

    # 3. Kiri USB passthrough.
    echo ""
    echo "--- kiri usb list ---"
    local kiri_bin=""
    kiri_bin="$(resolve_kiri || true)"
    if [ -z "$kiri_bin" ]; then
        echo "  (kiri CLI not found; skipped — PATH, ~/.kiri/bin/kiri, /Applications/Kiri.app)"
    else
        echo "  kiri: $kiri_bin"
        if kiri_out="$("$kiri_bin" usb list 2>&1)"; then
            printf '%s\n' "$kiri_out" | sed 's/^/  /'
            if printf '%s\n' "$kiri_out" | grep -qi 'no usb\|empty\|no devices'; then
                echo "  WARNING: Kiri sees no USB devices"
                miss=1
            fi
        else
            echo "  kiri usb list failed (exit $?):"
            printf '%s\n' "$kiri_out" | sed 's/^/  /'
        fi
    fi

    # 4. Device HTTP online (main :80, rescue :8081). device_health only
    #    accepts a body that parses as JSON with an `uptime_ms` field, so
    #    Kiri's HTML on :80 or any wrong-200 cannot count as "online".
    echo ""
    echo "--- HTTP health ---"
    local health_line port_label health_version health_uptime health_reset
    if health_line="$(device_health "$ip")"; then
        IFS=$'\t' read -r port_label health_version health_uptime health_reset <<<"$health_line"
        echo "  device answered on :${port_label}/health"
        echo "  version=${health_version} uptime_ms=${health_uptime} reset_reason=${health_reset}"
    else
        echo "  no device /health answer on :80 or :8081"
        echo "  WARNING: device not answering HTTP"
        miss=1
    fi

    # 5. SD card mount state (via GET /crash).
    echo ""
    echo "--- SD card ---"
    local sd=""
    sd="$(sd_state "$ip" 2>/dev/null || true)"
    case "$sd" in
        yes)
            echo "  SD mounted (GET /crash 200/404)"
            ;;
        no)
            echo "  SD NOT mounted (GET /crash -> 'no SD card mounted')"
            echo "  WARNING: settings default, token empty, PUT /settings fails, /restart 401"
            miss=1
            ;;
        *)
            echo "  SD state: $sd"
            ;;
    esac


    echo ""
    if [ "$miss" -ne 0 ]; then
        echo "!!! NEXT MANUAL ACTION (any of the following may be the cause):"
        echo "    1. Check the USB cable/port. If ioreg shows 0 children or"
        echo "       kiri usb list is empty, POWER-CYCLE the device"
        echo "       (unplug USB, wait 5 s, replug — try another cable/port)."
        echo "    2. Re-run this preflight. Do NOT open the port with"
        echo "       pyserial/cat/docker directly (DTR/RTS would USB-reset it)."
        echo "    3. If HTTP is unreachable but USB is present, the app may"
        echo "       be in download mode: re-run ./tools/device.sh flash."
    fi
    if [ "$strict" -eq 1 ]; then
        [ "$miss" -eq 0 ] || exit 1
    fi
    exit 0
}

# guard: explicit single-reader / no-DTR-RTS enforcement point.
cmd_guard() {
    local p="${1:-}"
    if [ -z "$p" ]; then
        p="$(detect_port)" || {
            echo "error: no serial port found." >&2
            exit 1
        }
    fi
    if [ ! -e "$p" ]; then
        echo "error: port '$p' does not exist." >&2
        exit 1
    fi
    if guard_check "$p"; then
        echo "guard: port '$p' is free to use (one reader; no DTR/RTS assert)."
        exit 0
    else
        echo "guard: port '$p' is BUSY or locked (ONE READER ONLY)." >&2
        exit 3
    fi
}

cmd_flash() {
    local port
    port="$(require_port "${1:-}")"

    # Partition blocks written one at a time (addr, file, label). Each block is
    # a SEPARATE espflash connection: one 15 MB merged.bin write on the
    # USB-Serial-JTAG reliably times out mid-deflate and can leave the chip in
    # download mode (2026-12-28). Per-block writes are small, complete in
    # seconds, and each ends with hard-reset so the last one boots the app.
    local -a addrs=() files=() labels=()
    addrs+=(0x0);      files+=(build/bootloader/bootloader.bin);           labels+=(bootloader)
    addrs+=(0x8000);   files+=(build/partition_table/partition-table.bin); labels+=(partition-table)
    addrs+=(0xD000);   files+=(build/ota_data_initial.bin);                labels+=(ota_data)
    addrs+=(0x20000);  files+=(build/stackchan-pure.bin);                  labels+=(app)
    if [ -f "build/srmodels/srmodels.bin" ]; then
        # Wake-word models partition (0xE00000): flash so a wake-word enable
        # after this flash actually has a model to load.
        addrs+=(0xE00000);  files+=(build/srmodels/srmodels.bin);          labels+=(srmodels)
    fi

    # Verify all images exist before touching the device.
    local img
    for img in "${files[@]}"; do
        if [ ! -f "$img" ]; then
            echo "error: missing image '$img'. Run ./build.sh build first." >&2
            exit 1
        fi
    done

    # Per-block retry: USB-Serial-JTAG on this Mac occasionally rejects a
    # connect attempt even though the next one succeeds. Count/interval are
    # FLASH_RETRY_COUNT / FLASH_RETRY_SLEEP env overrides (tests set these to
    # 1/0 to keep the failure path fast).
    local retries="${FLASH_RETRY_COUNT:-3}" delay="${FLASH_RETRY_SLEEP:-2}"
    local i addr file label attempt ok
    for i in "${!addrs[@]}"; do
        addr="${addrs[$i]}"; file="${files[$i]}"; label="${labels[$i]}"
        ok=0
        for ((attempt = 1; attempt <= retries; attempt++)); do
            echo "Flashing $label @ 0x$addr on $port (attempt $attempt/$retries)..."
            if "$ESPFLASH_BIN" write-bin -p "$port" -c esp32s3 -b usb-reset --after hard-reset \
                "$addr" "$file"; then
                ok=1
                break
            fi
            echo "flash $label @ 0x$addr attempt $attempt failed; retrying in ${delay}s..." >&2
            sleep "$delay"
        done
        if [ "$ok" -ne 1 ]; then
            echo "error: flashing $label @ 0x$addr failed after $retries attempts." >&2
            echo "       If the device is stuck in download mode (HTTP down, no app)," >&2
            echo "       hard-reset it with: ./tools/device.sh log 10 boot" >&2
            echo "       Then re-run ./tools/device.sh flash. Do NOT poke DTR/RTS manually." >&2
            exit 1
        fi
    done

    # --- Version check: /health.version must match the current git HEAD. --
    # ESP-IDF embeds PROJECT_VER = `git describe --tags --always --dirty`
    # (no PROJECT_VER override in this repo), so the app version is the
    # short SHA with a `-dirty` suffix when the tree has uncommitted changes.
    # The requirement is /health.version == git rev-parse --short HEAD; accept
    # both the bare SHA and the describe string so a clean or dirty tree
    # both verify correctly.
    local expected expected_desc
    expected="$(git rev-parse --short HEAD)"
    expected_desc="$(git describe --tags --always --dirty 2>/dev/null || echo "$expected")"
    echo "Flash written. Waiting for the app to answer /health ..."
    local ip="${DEVICE_IP:-192.168.1.11}"
    local rc=0
    python3 - "$ip" "$expected" "$expected_desc" <<'PY' || rc=$?
import json, sys, time, urllib.request
ip, expected, expected_desc = sys.argv[1], sys.argv[2], sys.argv[3]
opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
deadline = time.time() + 25
last = "no response"
version = None
while time.time() < deadline:
    try:
        with opener.open(f"http://{ip}/health", timeout=2) as r:
            if r.status == 200:
                d = json.loads(r.read().decode())
                version = d.get("version")
                print(f"app online: uptime_ms={d.get('uptime_ms')} version={version}")
                if version in (expected, expected_desc):
                    sys.exit(0)
                print(f"error: /health.version={version} not in "
                      f"[{expected}, {expected_desc}] (git HEAD)",
                      file=sys.stderr)
                sys.exit(3)
    except Exception as e:  # noqa: BLE001
        last = str(e)
    time.sleep(1)
print(f"warning: no /health from http://{ip}/health within 25s ({last})", file=sys.stderr)
sys.exit(1)
PY
    if [ "$rc" -ne 0 ]; then
        echo "error: flash written but the app did not confirm." >&2
        echo "       run './tools/device.sh log 15 boot' to see why; if stuck in" >&2
        echo "       download mode, re-run './tools/device.sh flash' (never toggle DTR/RTS by hand)." >&2
        [ "$rc" -eq 3 ] && echo "       The flashed version does not match the current git HEAD ($expected)." >&2
        exit 1
    fi

    echo "OK: /health.version matches git HEAD ($expected)"
    echo "Next: ./tools/device.sh log 18 boot   (do NOT cat the port yourself)"
}

cmd_log() {
    local sec="${1:-20}"
    local mode="${2:-boot}"
    local port
    port="$(require_port "${3:-}")"

    case "$mode" in
        boot|live) ;;
        *) echo "error: MODE must be 'boot' or 'live' (got '$mode')." >&2; exit 1 ;;
    esac

    mkdir -p "${LOG_DIR:-$PROJECT_DIR/logs}"
    local stamp
    stamp="$(date '+%Y%m%d-%H%M%S')"
    local logfile="${LOG_DIR:-$PROJECT_DIR/logs}/${stamp}-${mode}.log"

    if [ "$mode" = "live" ]; then
        # Live capture MUST NOT reset the chip. espflash monitor and pyserial
        # both assert then clear DTR/RTS on open; on USB-Serial-JTAG that is a
        # chip reset (log first line `rst:0x15 (USB_UART_CHIP_RESET)`, uptime
        # 221663 -> 13070) and silently turned every early live-log test into
        # a false PASS. serial_guard.py therefore opens with O_NOCTTY|O_NONBLOCK
        # and never issues TIOCBIS/TIOCBIC/TIOCMGET/TIOCMSET, so DTR/RTS never
        # transitions; it is stdlib-only (no pyserial, no uv needed).
        echo "Capturing 'live' log for ${sec}s on $port -> $logfile"
        echo "(single reader: serial_guard benign open; never touches DTR/RTS)"
        # Belt and braces: even if the chip still reboots (app bug, brownout),
        # serial_guard scans the capture for ROM reset markers and exits 6.
        # Fail the command rather than let a rebooted window count as a PASS.
        set +e
        python3 "$GUARD" capture "$port" "$logfile" "$sec"
        local rc=$?
        set -e
        if [ "$rc" -eq 6 ]; then
            echo "FAIL: device reset during the live window (rst: marker in log)" >&2
            echo "      the capture is NOT evidence the app stayed alive." >&2
            return 1
        fi
        if [ "$rc" -ne 0 ]; then
            echo "note: live capture exited $rc (no device data captured?)" >&2
        fi
    else
        echo "Capturing 'boot' log for ${sec}s on $port -> $logfile"
        echo "(single reader: espflash via PTY; do not open the port elsewhere)"
        python3 "$PROJECT_DIR/tools/capture_log.py" \
            --port "$port" --espflash "$ESPFLASH_BIN" \
            --seconds "$sec" --mode boot --out "$logfile" || true
    fi

    echo "Log saved: $logfile"
    echo "--- tail ---"
    tail -n 25 "$logfile" 2>/dev/null || true
}

cmd_monitor() {
    local port
    port="$(require_port "${1:-}")"
    echo "Interactive console on $port. Type commands (help/vol/play/stop)."
    echo "Press CTRL+] then CTRL+C, or just CTRL+C, to exit."
    exec "$ESPFLASH_BIN" monitor -p "$port" -c esp32s3 -L serial --after hard-reset
}

case "${1:-help}" in
    preflight) shift; cmd_preflight "$@" ;;
    ports)   shift; cmd_ports "$@" ;;
    guard)   shift; cmd_guard "$@" ;;
    flash)   shift; cmd_flash "$@" ;;
    log)     shift; cmd_log "$@" ;;
    monitor) shift; cmd_monitor "$@" ;;
    *)
        sed -n '2,53p' "$0" | sed 's/^# \{0,1\}//'
        ;;
esac
