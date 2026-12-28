#!/usr/bin/env bash
# Host-side tests for tools/device.sh + tools/serial_guard.py.
# Deterministic, no network/device dependency, runs in a few seconds:
#   1. bash -n tools/device.sh
#   2. serial_guard refusal (a fake lock holder via SERIAL_GUARD_LOCK_FILE)
#   3. serial_guard free path
#   4. preflight returns nonzero when the device is not online
#      (DEVICE_IP=127.0.0.1 --strict)
#   5. preflight default (report-only) still exits 0 on the same unreachable IP
#   6. flash is per-partition chunks: a stubbed espflash is called once per
#      partition (0x0/0x8000/0xD000/0x20000, +0xE00000 when srmodels.bin
#      exists), never with a merged.bin; a failing block exits nonzero with a
#      download-mode recovery hint. The runs are hermetic: a pre-existing real
#      build/srmodels/srmodels.bin is moved aside for the 4-block case and
#      restored for the 5-block case (restored on failure too, via the EXIT
#      trap), so the test passes with or without real build artifacts.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PY="$ROOT/tools/serial_guard.py"
SH="$ROOT/tools/device.sh"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/sc_device_ops.XXXXXX")"
trap 'if [ -n "${SRV_PID:-}" ]; then kill "$SRV_PID" 2>/dev/null || true; wait "$SRV_PID" 2>/dev/null || true; fi
      if [ "${merged_in_tmp:-0}" -eq 1 ] && [ -f "$TMP/merged.saved.bin" ] &&
         [ ! -e "$ROOT/build/merged.bin" ]; then
          mv "$TMP/merged.saved.bin" "$ROOT/build/merged.bin"
      fi
      if [ "${srmodels_in_tmp:-0}" -eq 1 ] && [ -f "$TMP/srmodels.saved.bin" ] &&
         [ ! -e "$ROOT/build/srmodels/srmodels.bin" ]; then
          mkdir -p "$ROOT/build/srmodels"
          mv "$TMP/srmodels.saved.bin" "$ROOT/build/srmodels/srmodels.bin"
      fi
      rm -rf "$TMP"' EXIT

fail() { echo "FAIL: $*" >&2; exit 1; }

echo "== device ops: bash -n =="
bash -n "$SH" || fail "bash -n tools/device.sh"
python3 -m py_compile "$PY" || fail "py_compile serial_guard.py"
echo "ok"

echo "== device ops: guard refusal (fake lock holder) =="
LK="$TMP/guard.lock"
: > "$LK"
python3 - "$LK" "$PY" <<'PY'
import fcntl, os, subprocess, sys
lk, py = sys.argv[1], sys.argv[2]
fd = os.open(lk, os.O_RDWR)
fcntl.flock(fd, fcntl.LOCK_EX)
p = subprocess.run(
    [sys.executable, py, "check", "/dev/cu.usbmodemTEST"],
    env={**os.environ, "SERIAL_GUARD_LOCK_FILE": lk},
    capture_output=True, text=True)
if p.returncode != 3:
    sys.exit("guard should refuse a busy port (got %d): %s" % (p.returncode, p.stderr))
os.close(fd)
PY
[ $? -eq 0 ] || fail "guard refused path"
echo "ok"

echo "== device ops: guard free path =="
python3 "$PY" check /dev/cu.usbmodemTEST >/dev/null 2>&1 || fail "guard free path failed"
echo "ok"

echo "== device ops: preflight --strict fails when device offline =="
# 127.0.0.1:80 answers (Kiri UI) but has no uptime_ms JSON, and 8081 is
# refused, so device_health sees no real device -> strict must fail.
if DEVICE_IP=127.0.0.1 "$SH" preflight --strict >"$TMP/pf.out" 2>&1; then
    cat "$TMP/pf.out"
    fail "preflight --strict should fail when device is offline"
fi
grep -q "no device /health answer" "$TMP/pf.out" || fail "preflight should report device not answering HTTP"
echo "ok"

echo "== device ops: preflight default exits 0 when device offline =="
# Default is report-only: same unreachable device, exit 0.
DEVICE_IP=127.0.0.1 "$SH" preflight >"$TMP/pf2.out" 2>&1 || fail "preflight default should exit 0"
grep -q "NEXT MANUAL ACTION" "$TMP/pf2.out" || fail "preflight should print manual action hint"
echo "ok"

echo "== device ops: guard subcommand wired in device.sh =="
# guard without a real device should error (no port) but not crash.
if "$SH" guard /dev/cu.usbmodemNOPE >"$TMP/g.out" 2>&1; then
    fail "guard with no port should fail"
fi
echo "ok"

echo "== device ops: serial_guard benign reader mock (no DTR/RTS, reset scan) =="
python3 "$ROOT/tests/test_serial_guard_mock.py" >"$TMP/mock.out" 2>&1 || {
    cat "$TMP/mock.out"
    fail "serial_guard mock test failed"
}
grep -q "^ok$" "$TMP/mock.out" || fail "serial_guard mock did not report ok"
echo "ok"

echo "== device ops: flash is per-partition chunks (stub espflash) =="
# Stub espflash: log each invocation to ESPFLASH_LOG, exit nonzero when
# ESPFLASH_FAIL is set. The fake port is a regular file so require_port's
# [ -e ] check passes; serial_guard check passes (no holder on the lock).
cat > "$TMP/espflash" <<'EOF'
#!/bin/sh
[ -n "${ESPFLASH_LOG:-}" ] && printf '%s\n' "$*" >> "$ESPFLASH_LOG"
[ -n "${ESPFLASH_FAIL:-}" ] && exit 1
exit 0
EOF
chmod +x "$TMP/espflash"
: > "$TMP/fakeport"

# Create ONLY the missing fake images so a real build/ is never clobbered.
fake_imgs=()
for f in build/bootloader/bootloader.bin \
         build/partition_table/partition-table.bin \
         build/ota_data_initial.bin \
         build/stackchan-pure.bin; do
    if [ ! -f "$ROOT/$f" ]; then
        mkdir -p "$ROOT/$(dirname "$f")"
        printf 'fake' > "$ROOT/$f"
        fake_imgs+=("$f")
    fi
done

# Local /health server answering version = current git short HEAD so the
# flash version check passes in <1 s instead of hitting a real device IP.
VERSION="$(git -C "$ROOT" rev-parse --short HEAD)"
python3 - "$TMP/health.port" "$VERSION" <<'PY' &
import http.server, json, sys
portfile, version = sys.argv[1], sys.argv[2]
class H(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == "/health":
            body = json.dumps({"uptime_ms": 1, "version": version,
                               "reset_reason": "test"}).encode()
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            self.wfile.write(body)
        else:
            self.send_response(404)
            self.end_headers()
    def log_message(self, *a):
        pass
srv = http.server.HTTPServer(("127.0.0.1", 0), H)
with open(portfile, "w") as f:
    f.write(str(srv.server_address[1]))
srv.serve_forever()
PY
SRV_PID=$!
for _ in 1 2 3 4 5 6 7 8 9 10; do
    [ -s "$TMP/health.port" ] && break
    sleep 0.5
done
[ -s "$TMP/health.port" ] || { kill "$SRV_PID" 2>/dev/null; fail "test /health server did not start"; }
HPORT="$(cat "$TMP/health.port")"

run_flash() { # $1 = espflash log file
    ESPFLASH="$TMP/espflash" ESPFLASH_LOG="$1" \
    DEVICE_IP="127.0.0.1:$HPORT" \
    "$SH" flash "$TMP/fakeport" > "$TMP/flash.out" 2>&1
}

# Hermetic 4-block case: move a pre-existing real build/srmodels/srmodels.bin
# aside for now (otherwise the stub would get a 5th write-bin call); the EXIT
# trap restores it if the test bails early.
srmodels_in_tmp=0
if [ -f "$ROOT/build/srmodels/srmodels.bin" ]; then
    mv "$ROOT/build/srmodels/srmodels.bin" "$TMP/srmodels.saved.bin"
    srmodels_in_tmp=1
fi
# A stale build/merged.bin from the old merged-flash era must not make the
# "flash creates no merged.bin" assertion fail; move it aside too (restored
# by the EXIT trap).
merged_in_tmp=0
if [ -f "$ROOT/build/merged.bin" ]; then
    mv "$ROOT/build/merged.bin" "$TMP/merged.saved.bin"
    merged_in_tmp=1
fi

# Success: 4 partitions, one write-bin call each, no merged.bin anywhere.
: > "$TMP/flash.log"
run_flash "$TMP/flash.log" || { cat "$TMP/flash.out"; fail "flash with stub espflash should succeed"; }
[ "$(grep -c 'write-bin' "$TMP/flash.log")" -eq 4 ] || { cat "$TMP/flash.log"; fail "expected exactly 4 per-block write-bin calls"; }
grep -q '0x0 build/bootloader/bootloader.bin' "$TMP/flash.log" || fail "missing bootloader block (0x0)"
grep -q '0x8000 build/partition_table/partition-table.bin' "$TMP/flash.log" || fail "missing partition-table block (0x8000)"
grep -q '0xD000 build/ota_data_initial.bin' "$TMP/flash.log" || fail "missing ota_data block (0xD000)"
grep -q '0x20000 build/stackchan-pure.bin' "$TMP/flash.log" || fail "missing app block (0x20000)"
if grep -q 'merged.bin' "$TMP/flash.log"; then
    cat "$TMP/flash.log"
    fail "flash must never write a merged.bin"
fi
[ ! -f "$ROOT/build/merged.bin" ] || fail "flash must not create build/merged.bin"
grep -q "OK: /health.version matches git HEAD" "$TMP/flash.out" || { cat "$TMP/flash.out"; fail "flash should report the version match"; }
echo "ok"

# srmodels.bin present -> 5th block at 0xE00000. Restore the moved-aside real
# one, or create a fake one when no real build/ exists.
srmodels_made=0
if [ "${srmodels_in_tmp:-0}" -eq 1 ]; then
    mv "$TMP/srmodels.saved.bin" "$ROOT/build/srmodels/srmodels.bin"
    srmodels_in_tmp=0
else
    mkdir -p "$ROOT/build/srmodels"
    printf 'fake' > "$ROOT/build/srmodels/srmodels.bin"
    srmodels_made=1
fi
: > "$TMP/flash2.log"
run_flash "$TMP/flash2.log" || { cat "$TMP/flash.out"; fail "flash with srmodels should succeed"; }
[ "$(grep -c 'write-bin' "$TMP/flash2.log")" -eq 5 ] || { cat "$TMP/flash2.log"; fail "expected 5 blocks when srmodels.bin exists"; }
grep -q '0xE00000 build/srmodels/srmodels.bin' "$TMP/flash2.log" || fail "missing srmodels block (0xE00000)"
if [ "$srmodels_made" -eq 1 ]; then
    rm -f "$ROOT/build/srmodels/srmodels.bin"
    rmdir "$ROOT/build/srmodels" 2>/dev/null || true
fi
echo "ok"

# Failing block: nonzero exit, download-mode recovery hint, only the first
# block attempted (FLASH_RETRY_COUNT=1 keeps this path fast).
: > "$TMP/flashfail.log"
if ESPFLASH="$TMP/espflash" ESPFLASH_LOG="$TMP/flashfail.log" \
    ESPFLASH_FAIL=1 FLASH_RETRY_COUNT=1 FLASH_RETRY_SLEEP=0 \
    DEVICE_IP="127.0.0.1:$HPORT" \
    "$SH" flash "$TMP/fakeport" > "$TMP/flashfail.out" 2>&1; then
    fail "flash should fail when espflash fails"
fi
grep -q 'log 10 boot' "$TMP/flashfail.out" || { cat "$TMP/flashfail.out"; fail "failed flash should hint at hard-reset via log 10 boot"; }
[ "$(grep -c 'write-bin' "$TMP/flashfail.log")" -eq 1 ] || fail "a failed first block must stop the flash"
grep -q '0x0 build/bootloader/bootloader.bin' "$TMP/flashfail.log" || fail "first attempted block must be the bootloader"

# Restore any fake images the test created (list may be empty: a real
# build/ was already present).
for f in ${fake_imgs[@]+"${fake_imgs[@]}"}; do
    rm -f "$ROOT/$f"
    rmdir "$ROOT/$(dirname "$f")" 2>/dev/null || true
done
kill "$SRV_PID" 2>/dev/null || true
wait "$SRV_PID" 2>/dev/null || true
echo "ok"
echo "all device_ops tests passed"
