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
#   2. FLASH merges the 4 partition images by address into build/merged.bin
#      and writes it in ONE espflash connection (`-b usb_reset`). Kiri's
#      Docker VM cannot pass through macOS serial devices, so esptool in
#      Docker is not usable here.
#   3. MONITOR/LOG must NOT use `-b usb-reset`: it connects but delivers no
#      app console output. Use espflash monitor default reset + hard-reset.
#   4. Flash and log are separate steps, never concurrent.
#
# USAGE
#   ./tools/device.sh ports                 # list candidate serial ports
#   ./tools/device.sh flash [PORT]          # 1 connection, all 4 partitions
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
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$PROJECT_DIR"

resolve_docker() {
    if [ -n "${DOCKER:-}" ] && [ -x "$DOCKER" ]; then echo "$DOCKER"; return; fi
    if command -v docker >/dev/null 2>&1; then command -v docker; return; fi
    local kiri="/Applications/Kiri.app/Contents/Resources/bin/docker"
    if [ -x "$kiri" ]; then echo "$kiri"; return; fi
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
    if command -v lsof >/dev/null 2>&1; then
        local holder
        holder="$(lsof -nP "$p" 2>/dev/null | tail -n +2 | awk '{print $1}' | sort -u | tr '\n' ' ')"
        if [ -n "$holder" ]; then
            echo "error: port '$p' is already open by: $holder" >&2
            echo "       close the other reader first (ONE READER ONLY)." >&2
            exit 1
        fi
    fi
    printf '%s' "$p"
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

cmd_flash() {
    local port
    port="$(require_port "${1:-}")"

    # Verify all images exist before touching the device.
    local -a imgs=(
        "build/bootloader/bootloader.bin"
        "build/partition_table/partition-table.bin"
        "build/ota_data_initial.bin"
        "build/stackchan_c.bin"
    )
    local img
    for img in "${imgs[@]}"; do
        if [ ! -f "$img" ]; then
            echo "error: missing image '$img'. Run ./build.sh build first." >&2
            exit 1
        fi
    done

    # Merge into one image at the exact partition addresses, then a SINGLE
    # connection writes everything. Gap bytes are 0xFF (erased flash).
    local merged="build/merged.bin"
    python3 - <<'PY'
import os
parts = [
    (0x00000, "build/bootloader/bootloader.bin"),
    (0x08000, "build/partition_table/partition-table.bin"),
    (0x0D000, "build/ota_data_initial.bin"),
    (0x20000, "build/stackchan_c.bin"),
]
end = max(addr + os.path.getsize(path) for addr, path in parts)
buf = bytearray(b"\xff" * end)
for addr, path in parts:
    with open(path, "rb") as f:
        data = f.read()
    buf[addr:addr + len(data)] = data
with open("build/merged.bin", "wb") as f:
    f.write(buf)
print(f"merged.bin: {len(buf)} bytes (0x{len(buf):x})")
PY

    # USB-Serial-JTAG on this Mac occasionally rejects a connect attempt even
    # though the next one succeeds; retry the same single-connection write
    # instead of falling back to ad-hoc espflash/ioctl commands.
    local attempt ok=0
    for attempt in 1 2 3; do
        echo "Flashing $port (attempt $attempt/3, ONE connection: bootloader + partition + ota_data + app)..."
        if "$ESPFLASH_BIN" write-bin -p "$port" -c esp32s3 -b usb-reset --after hard-reset \
            0x0 "$merged"; then
            ok=1
            break
        fi
        echo "flash attempt $attempt failed; retrying in 2s..." >&2
        sleep 2
    done
    if [ "$ok" -ne 1 ]; then
        echo "error: flash failed after 3 attempts. Do NOT poke DTR/RTS manually;" >&2
        echo "       check the USB cable/port and re-run ./tools/device.sh flash." >&2
        exit 1
    fi
    echo "Flash written. Waiting for the app to answer /health ..."
    local ip="${DEVICE_IP:-192.168.1.11}"
    if ! python3 - "$ip" <<'PY'
import json, sys, time, urllib.request
ip = sys.argv[1]
opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
deadline = time.time() + 25
last = "no response"
while time.time() < deadline:
    try:
        with opener.open(f"http://{ip}/health", timeout=2) as r:
            if r.status == 200:
                d = json.loads(r.read().decode())
                print(f"app online: uptime_ms={d.get('uptime_ms')} version={d.get('version')}")
                sys.exit(0)
    except Exception as e:  # noqa: BLE001
        last = str(e)
    time.sleep(1)
print(f"warning: no /health from http://{ip}/health within 25s ({last})", file=sys.stderr)
sys.exit(1)
PY
    then
        echo "error: flash written but app did not come online." >&2
        echo "       run './tools/device.sh log 15 boot' to see why; if stuck in" >&2
        echo "       download mode, re-run './tools/device.sh flash' (never toggle DTR/RTS by hand)." >&2
        exit 1
    fi
    echo "Next: ./tools/device.sh log 18 boot   (do NOT cat the port yourself)"
}

cmd_log() {
    local sec="${1:-20}"
    local mode="${2:-boot}"
    local port
    port="$(require_port "${3:-}")"

    case "$mode" in
        boot) after="hard-reset" ;;
        live) after="no-reset" ;;
        *) echo "error: MODE must be 'boot' or 'live' (got '$mode')." >&2; exit 1 ;;
    esac

    mkdir -p "${LOG_DIR:-$PROJECT_DIR/logs}"
    local stamp
    stamp="$(date '+%Y%m%d-%H%M%S')"
    local logfile="${LOG_DIR:-$PROJECT_DIR/logs}/${stamp}-${mode}.log"

    echo "Capturing '$mode' log for ${sec}s on $port -> $logfile"
    echo "(single reader: espflash via PTY; do not open the port elsewhere)"

    python3 "$PROJECT_DIR/tools/capture_log.py" \
        --port "$port" --espflash "$ESPFLASH_BIN" \
        --seconds "$sec" --mode "$mode" --out "$logfile" || true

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
    ports)   shift; cmd_ports "$@" ;;
    flash)   shift; cmd_flash "$@" ;;
    log)     shift; cmd_log "$@" ;;
    monitor) shift; cmd_monitor "$@" ;;
    *)
        sed -n '2,30p' "$0" | sed 's/^# \{0,1\}//'
        ;;
esac
