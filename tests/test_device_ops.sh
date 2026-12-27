#!/usr/bin/env bash
# Host-side tests for tools/device.sh + tools/serial_guard.py.
# Deterministic, no network/device dependency, runs in a few seconds:
#   1. bash -n tools/device.sh
#   2. serial_guard refusal (a fake lock holder via SERIAL_GUARD_LOCK_FILE)
#   3. serial_guard free path
#   4. preflight returns nonzero when the device is not online
#      (DEVICE_IP=127.0.0.1 --strict)
#   5. preflight default (report-only) still exits 0 on the same unreachable IP
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PY="$ROOT/tools/serial_guard.py"
SH="$ROOT/tools/device.sh"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/sc_device_ops.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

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
echo "all device_ops tests passed"
