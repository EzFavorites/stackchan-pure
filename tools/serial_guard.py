#!/usr/bin/env python3
"""serial_guard: the ONLY allowed way to open the device serial port.

Why this exists (2026-12-25 incident):
  A one-off docker/pyserial script opened /dev/ttyACM0 with pyserial's
  DEFAULT dtr=True/rts=True. The DTR/RTS assertion at open() immediately
  yanked the ESP32-S3 USB-Serial-JTAG port into a USB reset
  (reset_reason=UsbReset), after which `ioreg -p IOUSB` showed zero
  children and `kiri usb list` was empty. The device was gone from the
  USB bus. Lesson: ANY serial access must go through tools/device.sh, and
  a USB-Serial-JTAG port must NEVER be opened with DTR/RTS asserted.

This tool is the enforcement point. It is deliberately a stdlib-only
wrapper (no pyserial dependency) so the occupancy check always works;
`open` additionally uses pyserial if installed and enforces a benign
handshake (dtr/rts cleared as properties, dsrdtr/rtscts False).

Subcommands:
  check <port>                 Occupancy check only. Exit 0 = free,
                               exit 3 = already open by another process.
  open  <port> [timeout]       No-DTR/RTS pyserial open; read forever to
                               stdout, exit on EOF (port disappeared).
  write <port> <string>        No-DTR/RTS open, write string + CR.
  capture <port> <out> [sec]   No-DTR/RTS open, capture sec seconds to
                               <out> and mirror to stdout. Fallback when
                               espflash is unavailable.

Exit codes: 0 ok, 2 usage/invalid, 3 port busy, 4 open failed, 5 pyserial
missing (only for open/write/capture).
"""
from __future__ import annotations

import argparse
import fcntl
import hashlib
import os
import re
import subprocess
import sys
import tempfile
import time

# Real device nodes on macOS are /dev/cu.usbmodem* / /dev/cu.usbserial*;
# on Linux /dev/ttyACM* / /dev/ttyUSB*. The same path is accepted anywhere
# so a Kiri VM can use the guard too, but the guard itself must run on the
# host that owns the device node.
_DEV_TOKEN = re.compile(r"(?:^|\s)(/dev/(?:cu\.|tty)[A-Za-z0-9_.-]+)(?=\s|$)")


def _which(name: str) -> str | None:
    for d in os.environ.get("PATH", "").split(os.pathsep):
        cand = os.path.join(d, name)
        if os.path.isfile(cand) and os.access(cand, os.X_OK):
            return cand
    return None


def _lsof_holders(port: str) -> list[str]:
    """Return [pid]s currently holding `port`, excluding ourselves + ancestors."""
    if not _which("lsof"):
        return []
    try:
        out = subprocess.run(
            ["lsof", "-nP", port], capture_output=True, text=True, timeout=10
        ).stdout
    except (OSError, subprocess.TimeoutExpired):
        return []
    mine = {os.getpid(), os.getppid()}
    # Walk the parent chain via ps so a guard called from device.sh does not
    # flag its own parent's incidental lsof matches. Best effort.
    try:
        out2 = subprocess.run(
            ["ps", "-o", "pid,ppid", "-ax"], capture_output=True, text=True, timeout=10
        ).stdout
    except (OSError, subprocess.TimeoutExpired):
        out2 = ""
    parents = {}
    for line in out2.splitlines()[1:]:
        parts = line.split()
        if len(parts) >= 2:
            try:
                parents[int(parts[0])] = int(parts[1])
            except ValueError:
                pass
    cur = os.getppid()
    seen = 0
    while cur in parents and seen < 64:
        if cur in mine:
            break
        mine.add(cur)
        cur = parents[cur]
        seen += 1
    holders = []
    for line in out.splitlines()[1:]:
        m = _DEV_TOKEN.search(line)
        if not m or m.group(1) != port:
            continue
        parts = line.split()
        if not parts:
            continue
        try:
            pid = int(parts[1])
        except ValueError:
            continue
        if pid not in mine and pid not in holders:
            holders.append(pid)
    return holders


def _lock_path(port: str) -> str:
    """A regular lock file keyed by the port, NEVER the device itself.

    Opening the device node even briefly can toggle modem control lines on
    some platforms; guard-to-guard exclusion therefore uses a lock file in
    $TMPDIR. SERIAL_GUARD_LOCK_FILE overrides it (used by tests / dry-run).
    """
    env = os.environ.get("SERIAL_GUARD_LOCK_FILE")
    if env:
        return env
    key = hashlib.sha256(os.path.realpath(port).encode()).hexdigest()[:16]
    return os.path.join(tempfile.gettempdir(), f"serial_guard.{key}.lock")


def _flock_check(port: str) -> bool:
    """Best-effort guard-to-guard flock on the lock file. True = free."""
    path = _lock_path(port)
    try:
        fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o600)
    except OSError:
        return True
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        return True
    except OSError:
        return False
    finally:
        os.close(fd)


def cmd_check(args: argparse.Namespace) -> int:
    holders = _lsof_holders(args.port)
    if holders:
        print(
            f"serial_guard: port {args.port} is already open by PID(s) "
            f"{','.join(map(str, holders))} (ONE READER ONLY)",
            file=sys.stderr,
        )
        return 3
    if not _flock_check(args.port):
        print(f"serial_guard: port {args.port} is locked by another reader", file=sys.stderr)
        return 3
    return 0


def _require_pyserial():
    try:
        import serial  # noqa: F401
        return serial
    except ImportError:
        print(
            "serial_guard: pyserial not installed; install it with "
            "'pip install pyserial' or use espflash via tools/device.sh",
            file=sys.stderr,
        )
        return None


def _open_no_dtr(port: str, timeout: float | None = None):
    """Open a serial port with a BENIGN handshake (never assert DTR/RTS)."""
    serial = _require_pyserial()
    if serial is None:
        return None
    try:
        # `dtr`/`rts` are properties, not __init__ kwargs (passing them as
        # kwargs raises ValueError). Build the port object closed, clear the
        # handshake states, then open: with dsrdtr/rtscts False, open() calls
        # _update_{dtr,rts}_state() and honours the benign values instead of
        # asserting DTR/RTS (which USB-resets the ESP32-S3 USB-Serial-JTAG).
        s = serial.Serial(
            port=None,
            baudrate=115200,
            timeout=timeout,
            write_timeout=2,
            bytesize=serial.EIGHTBITS,
            parity=serial.PARITY_NONE,
            stopbits=serial.STOPBITS_ONE,
            dsrdtr=False,
            rtscts=False,
            xonxoff=False,
        )
        s.dtr = False
        s.rts = False
        s.port = port
        s.open()
        return s
    except serial.SerialException as e:
        print(f"serial_guard: cannot open {port}: {e}", file=sys.stderr)
        return None


def cmd_open(args: argparse.Namespace) -> int:
    rc = cmd_check(argparse.Namespace(port=args.port))
    if rc != 0:
        return rc
    s = _open_no_dtr(args.port, args.timeout)
    if s is None:
        return 5
    try:
        while True:
            data = s.read(4096)
            if not data:
                break
            sys.stdout.buffer.write(data)
            sys.stdout.buffer.flush()
    except KeyboardInterrupt:
        pass
    finally:
        s.close()
    return 0


def cmd_write(args: argparse.Namespace) -> int:
    rc = cmd_check(argparse.Namespace(port=args.port))
    if rc != 0:
        return rc
    s = _open_no_dtr(args.port, 2.0)
    if s is None:
        return 5
    try:
        payload = args.string.encode() + b"\r"
        s.write(payload)
        s.flush()
        time.sleep(0.2)
    except OSError as e:
        print(f"serial_guard: write failed: {e}", file=sys.stderr)
        return 4
    finally:
        s.close()
    return 0


def cmd_capture(args: argparse.Namespace) -> int:
    rc = cmd_check(argparse.Namespace(port=args.port))
    if rc != 0:
        return rc
    s = _open_no_dtr(args.port, 0.1)
    if s is None:
        return 5
    got = False
    deadline = time.time() + (args.seconds or 5)
    try:
        with open(args.out, "wb") as f:
            while time.time() < deadline:
                data = s.read(4096)
                if data:
                    got = True
                    f.write(data)
                    sys.stdout.buffer.write(data)
                    sys.stdout.buffer.flush()
    except KeyboardInterrupt:
        pass
    finally:
        s.close()
    return 0 if got else 2


def main() -> int:
    ap = argparse.ArgumentParser(
        description="serial_guard: safe, single-reader, no-DTR/RTS serial access",
    )
    sub = ap.add_subparsers(dest="cmd", required=True)

    c = sub.add_parser("check", help="occupancy check only")
    c.add_argument("port")

    o = sub.add_parser("open", help="no-DTR/RTS open, stream to stdout")
    o.add_argument("port")
    o.add_argument("timeout", nargs="?", type=float, default=0.1)

    w = sub.add_parser("write", help="no-DTR/RTS open, write line")
    w.add_argument("port")
    w.add_argument("string")

    cap = sub.add_parser("capture", help="no-DTR/RTS capture for N seconds")
    cap.add_argument("port")
    cap.add_argument("out")
    cap.add_argument("seconds", nargs="?", type=float, default=5.0)

    args = ap.parse_args()
    if args.cmd == "check":
        return cmd_check(args)
    if args.cmd == "open":
        return cmd_open(args)
    if args.cmd == "write":
        return cmd_write(args)
    if args.cmd == "capture":
        return cmd_capture(args)
    return 2


if __name__ == "__main__":
    sys.exit(main())
