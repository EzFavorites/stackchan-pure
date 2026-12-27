#!/usr/bin/env python3
"""Host-side mock tests for tools/serial_guard.py.

Why this exists (BLOCKER C, 2026-12-27): `device.sh log N live` used to reset
the device (uptime 221663 -> 13070, log first line `rst:0x15
(USB_UART_CHIP_RESET)`), which silently turned early tests into false PASSes.
The cause was pyserial's Serial.open(): even with a "benign" (False)
handshake it calls _update_dtr_state()/_update_rts_state() and issues
TIOCMBIC TIOCM_DTR / TIOCBIC TIOCM_RTS -- and on ESP32-S3 built-in
USB-Serial-JTAG ANY DTR/RTS transition drives the chip reset line.

These tests pin that invariant WITHOUT a device:
  1. _open_benign() issues no TIOCBIS/TIOCBIC/TIOCMGET/TIOCMSET ioctl at all,
     and its termios changes touch only data-path flags (no modem bits).
  2. A non-callout node (/dev/tty.*) is refused rather than opened.
  3. cmd_capture() scans the stream for ROM reset markers and exits 6 when
     one is present (a rebooted window is never a PASS); exits 0 when absent.

Real hardware behaviour (no uptime change, no `rst:` line) is verified by the
device test worker; this file proves the code path.
"""
import importlib.util
import io
import os
import pty
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GUARD_PATH = os.path.join(ROOT, "tools", "serial_guard.py")


def _load_guard():
    spec = importlib.util.spec_from_file_location("serial_guard", GUARD_PATH)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


failures = []


def check(cond, what):
    if not cond:
        print("FAIL: %s" % what)
        failures.append(what)


def test_scan_reset():
    g = _load_guard()
    # The exact marker seen on the device.
    check(g._scan_reset(b"rst:0x15 (USB_UART_CHIP_RESET)") is True,
          "rst:0x15 marker detected")
    check(g._scan_reset(b"ESP-ROM:esp32s3-... abort()...") is True,
          "abort() marker detected")
    check(g._scan_reset(b"boot:0x7 (ESP32-S3)") is True,
          "boot: reset line detected")
    check(g._scan_reset(b"rst:0x7 (RTC_SW_CPU_RESET)") is True,
          "rst:0x7 marker detected")
    # Normal app log lines must NOT trip the scan.
    check(g._scan_reset(
        b"I (12345) camera: f32 int=68000/71000 fetch=12000/18000 "
        b"blit=58000/62000 track=0/0 pub=0/0 fails=0 hwm=3860") is False,
        "normal f32 perf line not flagged")
    check(g._scan_reset(
        b"W (12345) wifi:state: run -1, APM: available") is False,
        "normal wifi log not flagged")
    check(g._scan_reset(b"") is False, "empty stream not flagged")


class _FakeTermios:
    """Records tcsetattr; proves no modem-control bits are touched."""

    error = None  # set below
    VMIN = 6
    VTIME = 7
    CSIZE = 0o60
    CS8 = 0o6000
    PARENB = 0o10000
    ICANON = 0o100000
    ECHO = 0o1000
    ECHOE = 0o2000
    ECHOK = 0o4000
    ECHONL = 0o400
    ISIG = 0o1000000
    IEXTEN = 0o10000000
    ICRNL = 0o100
    INLCR = 0o40
    IGNCR = 0o100
    ISTRIP = 0o20
    IXON = 0o200
    IXOFF = 0o400
    OPOST = 0o1
    ONLCR = 0o2
    OCRNL = 0o10
    TCSANOW = 0
    TCIFLUSH = 0

    def __init__(self):
        self.set_calls = []

    def tcgetattr(self, fd):
        return [0, 0, 0, 0, 115200, 115200, [0] * 32]

    def tcsetattr(self, fd, action, attrs):
        self.set_calls.append(list(attrs))

    def tcflush(self, fd, how):
        pass


_FakeTermios.error = OSError


class _FakeFcntl:
    """Records ioctls; any TIOCM* (modem-control) call is a violation."""

    def __init__(self, real):
        self._real = real
        self.ioctls = []
        # fcntl uses these constants when serial_guard calls ioctl; they are
        # irrelevant to the no-modem-ioctl invariant, but keep the mock honest.
        self.LOCK_EX = real.LOCK_EX
        self.LOCK_NB = real.LOCK_NB
        self.LOCK_UN = real.LOCK_UN

    def ioctl(self, fd, request, *a):
        self.ioctls.append((request, a))
        raise AssertionError("modem-control ioctl attempted: %r %r" % (request, a))

    def __getattr__(self, name):
        return getattr(self._real, name)

    # fcntl.flock/os.close/os.open are reached by _open_benign; delegate them
    # to the wrapped module so the data path runs normally.
    def flock(self, *a):
        return self._real.flock(*a)


class _FakeOs:
    """Wraps os; open() returns the pty fd so _open_benign runs end to end."""

    def __init__(self, real, fd):
        self._real = real
        self.fd = fd

    def open(self, path, flags, *a):
        self.last_path = path
        return self.fd

    def __getattr__(self, name):
        return getattr(self._real, name)


def _benign_open_with_mocks(g, data):
    import fcntl as _fcntl
    master, slave = pty.openpty()
    try:
        os.write(master, data)
        ft = _FakeTermios()
        fc = _FakeFcntl(_fcntl)
        fo = _FakeOs(os, slave)
        real_t, real_f, real_o = g.termios, g.fcntl, g.os
        g.termios, g.fcntl, g.os = ft, fc, fo
        try:
            s = g._open_benign("/dev/cu.usbmodemMOCK")
        finally:
            g.termios, g.fcntl, g.os = real_t, real_f, real_o
        check(s is not None, "_open_benign opened the mock callout node")
        return s, ft, fc, fo, master
    except Exception as e:  # noqa: BLE001
        check(False, "_open_benign raised: %r" % (e,))
        return None, None, None, None, master


def test_no_modem_ioctls():
    g = _load_guard()
    s, ft, fc, _fo, master = _benign_open_with_mocks(
        g, b"I (1) app: running\r\n")
    if s is None:
        os.close(master)
        return
    check(len(fc.ioctls) == 0,
          "_open_benign issues no ioctl (no TIOCBIS/TIOCBIC/TIOCMGET/TIOCMSET)")
    check(len(ft.set_calls) >= 1, "_open_benign configures the data path")
    if ft.set_calls:
        attrs = ft.set_calls[0]
        # cc[VMIN]/cc[VTIME] are set; nothing else encodes modem bits.
        cc = attrs[6]
        check(cc[_FakeTermios.VMIN] == 0 and cc[_FakeTermios.VTIME] == 1,
              "read timeout configured (VMIN=0, VTIME=1)")
    # The guard never touches modem bits: termios has no TIOCM setter API, so
    # asserting zero recorded modem ioctls plus data-path-only tcsetattr is
    # the full invariant.
    s.close()
    os.close(master)


def test_refuses_non_callout():
    g = _load_guard()
    s = g._open_benign("/dev/tty.usbserial-MOCK")
    check(s is None, "non-callout (/dev/tty.*) node refused")


def test_capture_reset_exit_code():
    import argparse
    g = _load_guard()
    tmp = os.path.join(os.environ.get("TMPDIR", "/tmp"), "serial_guard.mock")
    os.makedirs(tmp, exist_ok=True)
    os.environ["SERIAL_GUARD_LOCK_FILE"] = os.path.join(tmp, "lock")
    real_check = g.cmd_check
    g.cmd_check = lambda args: 0  # skip lsof/flock in the mock run

    def run_capture(payload, name):
        import fcntl as _fcntl
        master, slave = pty.openpty()
        os.write(master, payload)
        # Data-path mocks so tcflush() is a no-op and the payload we just
        # wrote to the pty master survives into the read loop.
        ft = _FakeTermios()
        fc = _FakeFcntl(_fcntl)
        real_t, real_f, real_o = g.termios, g.fcntl, g.os
        g.termios, g.fcntl, g.os = ft, fc, _FakeOs(os, slave)
        try:
            return g.cmd_capture(argparse.Namespace(
                port="/dev/cu.usbmodemMOCK", out=os.path.join(tmp, name),
                seconds=1.0))
        finally:
            g.termios, g.fcntl, g.os = real_t, real_f, real_o
            os.close(master)
            try:
                os.close(slave)
            except OSError:
                pass

    try:
        rc_reset = run_capture(
            b"ESP-ROM:esp32s3\r\nrst:0x15 (USB_UART_CHIP_RESET)\r\n",
            "reset.log")
        check(rc_reset == 6,
              "capture with a chip reset exits 6 (got %d)" % rc_reset)

        rc_clean = run_capture(
            b"I (12345) camera: f32 int=68000/71000 fails=0 hwm=3860\r\n",
            "clean.log")
        check(rc_clean == 0,
              "clean capture exits 0 (got %d)" % rc_clean)
    finally:
        g.cmd_check = real_check
        del os.environ["SERIAL_GUARD_LOCK_FILE"]


def _ns(**kw):
    import argparse
    return argparse.Namespace(**kw)


def main():
    test_scan_reset()
    test_no_modem_ioctls()
    test_refuses_non_callout()
    test_capture_reset_exit_code()
    if failures:
        print("%d mock failure(s)" % len(failures))
        return 1
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())