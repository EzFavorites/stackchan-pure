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
wrapper (no pyserial dependency) so the occupancy check and the serial
access always work without third-party packages.

Subcommands:
  check <port>                 Occupancy check only. Exit 0 = free,
                               exit 3 = already open by another process.
  open  <port> [timeout]       Benign open; read forever to stdout, exit
                               on EOF (port disappeared).
  write <port> <string>        Benign open, write string + CR.
  capture <port> <out> [sec]   Benign open, capture sec seconds to <out>
                               and mirror to stdout. Scans for ROM reset
                               markers; exits 6 when one is found.

Exit codes: 0 ok, 2 usage/invalid, 3 port busy, 4 open failed, 6 a chip
reset was captured (device rebooted during the capture).
"""
from __future__ import annotations

import argparse
import fcntl
import hashlib
import os
import re
import select
import subprocess
import sys
import tempfile
import termios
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


_RESET_RE = re.compile(
    rb"(?:rst:0x[0-9a-fA-F]+|abort\(\)|Guru Meditation Error|"
    rb"CPU halted|boot:0x[0-9a-fA-F]+|I \(\d+\) boot:)"
)

_BAUD = 115200


class _BenignSerial:
    """Minimal read/write serial access that never touches modem control lines.

    ESP32-S3 built-in USB-Serial-JTAG: DTR/RTS drive the chip reset. Any
    transition (assert OR deassert) resets the chip, so the only safe reader
    opens the node with O_NOCTTY|O_NONBLOCK and never issues TIOCBIS /
    TIOCBIC / TIOCMGET / TIOCMSET. macOS `cu.*` (callout) nodes do not assert
    DTR/RTS at open; `tty.*` (dialin) nodes may, so `cu.*` is required.
    Deliberately NOT pyserial: Serial.open() always calls
    _update_dtr_state()/_update_rts_state() and issues TIOCMBIC even for a
    benign (False) handshake, which is what reset the device here.
    """

    def __init__(self, fd: int):
        self.fd = fd

    def read(self, n: int) -> bytes:
        """Block up to 100 ms for bytes, then return what arrived."""
        r, _, _ = select.select([self.fd], [], [], 0.1)
        if not r:
            return b""
        try:
            return os.read(self.fd, n)
        except BlockingIOError:
            return b""

    def write(self, data: bytes) -> int:
        return os.write(self.fd, data)

    def close(self) -> None:
        if self.fd is not None:
            try:
                os.close(self.fd)
            except OSError:
                pass
            self.fd = None


def _open_benign(port: str) -> _BenignSerial | None:
    """Open `port` without asserting or clearing DTR/RTS (never resets)."""
    if not port.startswith("/dev/cu."):
        print(
            "serial_guard: refusing non-callout node %r: use /dev/cu.* "
            "(tty.* dialin nodes assert DTR/RTS and USB-reset the S3)" % port,
            file=sys.stderr,
        )
        return None
    try:
        fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    except OSError as e:
        print(f"serial_guard: cannot open {port}: {e}", file=sys.stderr)
        return None
    try:
        # Data-path only: raw 8N1, no echo/canonical/signals, no CR->NL maps.
        # tcgetattr/tcsetattr cannot touch modem bits, so this is reset-safe.
        attrs = termios.tcgetattr(fd)
        iflag, oflag, cflag, lflag, ispeed, ospeed, cc = attrs
        cflag &= ~(termios.CSIZE | termios.PARENB)
        cflag |= termios.CS8
        lflag &= ~(termios.ICANON | termios.ECHO | termios.ECHOE |
                   termios.ECHOK | termios.ECHONL | termios.ISIG |
                   termios.IEXTEN)
        iflag &= ~(termios.ICRNL | termios.INLCR | termios.IGNCR |
                   termios.ISTRIP | termios.IXON | termios.IXOFF)
        oflag &= ~(termios.OPOST | termios.ONLCR | termios.OCRNL)
        cc[termios.VMIN] = 0
        cc[termios.VTIME] = 1  # 100 ms read timeout, non-blocking read loop
        ispeed = ospeed = _BAUD
        termios.tcsetattr(fd, termios.TCSANOW, [iflag, oflag, cflag, lflag,
                                                ispeed, ospeed, cc])
        termios.tcflush(fd, termios.TCIFLUSH)
    except termios.error as e:
        os.close(fd)
        print(f"serial_guard: cannot configure {port}: {e}", file=sys.stderr)
        return None
    return _BenignSerial(fd)


def _scan_reset(data: bytes) -> bool:
    """True if `data` contains a ROM reset / reboot marker."""
    return bool(_RESET_RE.search(data))


def cmd_open(args: argparse.Namespace) -> int:
    rc = cmd_check(argparse.Namespace(port=args.port))
    if rc != 0:
        return rc
    s = _open_benign(args.port)
    if s is None:
        return 4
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
    s = _open_benign(args.port)
    if s is None:
        return 4
    try:
        payload = args.string.encode() + b"\r"
        s.write(payload)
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
    s = _open_benign(args.port)
    if s is None:
        return 4
    got = False
    reset_seen = False
    deadline = time.time() + (args.seconds or 5)
    try:
        with open(args.out, "wb") as f:
            while time.time() < deadline:
                data = s.read(4096)
                if data:
                    got = True
                    if _scan_reset(data):
                        reset_seen = True
                    f.write(data)
                    sys.stdout.buffer.write(data)
                    sys.stdout.buffer.flush()
    except KeyboardInterrupt:
        pass
    finally:
        s.close()
    if reset_seen:
        # Fail loud: a capture containing a chip reboot is not evidence the
        # app stayed alive (it silently turned early tests into false PASSes).
        print(
            "serial_guard: chip reset marker in capture (%s) -- device "
            "rebooted during the live window, capture invalid" % args.out,
            file=sys.stderr,
        )
        return 6
    return 0 if got else 2


def main() -> int:
    ap = argparse.ArgumentParser(
        description="serial_guard: safe, single-reader, no-DTR/RTS serial access",
    )
    sub = ap.add_subparsers(dest="cmd", required=True)

    c = sub.add_parser("check", help="occupancy check only")
    c.add_argument("port")

    o = sub.add_parser("open", help="benign open, stream to stdout")
    o.add_argument("port")
    o.add_argument("timeout", nargs="?", type=float, default=0.1)

    w = sub.add_parser("write", help="benign open, write line")
    w.add_argument("port")
    w.add_argument("string")

    cap = sub.add_parser("capture", help="benign capture for N seconds")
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
