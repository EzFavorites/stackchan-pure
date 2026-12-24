#!/usr/bin/env python3
"""Capture ESP32 serial log via espflash monitor, with optional CTRL+R reset.

Only espflash touches the serial port (single-reader rule). Python owns a PTY
so we can send espflash's own CTRL+R reset command reliably — `script` and
`expect` both fail to deliver CTRL+R / capture output on macOS here.
"""
import argparse
import os
import pty
import select
import signal
import subprocess
import sys
import time


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", required=True)
    ap.add_argument("--espflash", default="espflash")
    ap.add_argument("--seconds", type=float, default=18)
    ap.add_argument("--mode", choices=["boot", "live"], default="boot")
    ap.add_argument("--send", default="", help="string to send to the console after --send-at seconds")
    ap.add_argument("--send-at", type=float, default=3.0)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    after = "hard-reset" if args.mode == "boot" else "no-reset"
    cmd = [
        args.espflash, "monitor", "-p", args.port, "-c", "esp32s3",
        "-L", "serial", "--after", after,
    ]

    master, slave = pty.openpty()
    proc = subprocess.Popen(
        cmd, stdin=slave, stdout=slave, stderr=slave,
        start_new_session=True, close_fds=True,
    )
    os.close(slave)

    deadline = time.time() + args.seconds + 3
    reset_at = time.time() + 2.0 if args.mode == "boot" else None
    reset_sent = False
    send_at = time.time() + args.send_at if args.send else None
    send_done = False
    got_data = False

    with open(args.out, "wb") as log:
        while time.time() < deadline:
            r, _, _ = select.select([master], [], [], 0.1)
            if r:
                try:
                    data = os.read(master, 4096)
                except OSError:
                    break
                if not data:
                    break
                got_data = True
                log.write(data)
                log.flush()
                sys.stdout.buffer.write(data)
                sys.stdout.buffer.flush()
            if reset_at and not reset_sent and time.time() >= reset_at:
                os.write(master, b"\x12")  # CTRL+R -> espflash "Reset chip"
                reset_sent = True
            if send_at and not send_done and time.time() >= send_at:
                os.write(master, args.send.encode() + b"\r")
                send_done = True
            if proc.poll() is not None:
                break

    try:
        os.killpg(proc.pid, signal.SIGTERM)
    except ProcessLookupError:
        pass
    try:
        proc.wait(timeout=3)
    except subprocess.TimeoutExpired:
        os.killpg(proc.pid, signal.SIGKILL)
    os.close(master)
    return 0 if got_data else 2


if __name__ == "__main__":
    sys.exit(main())
