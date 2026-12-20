#!/usr/bin/env python3
"""Measure AEMU startup at a serial login prompt or a BusyBox initramfs shell."""
import argparse
import os
import re
import select
import shlex
import statistics
import subprocess
import time

# Fish can colour the user, host and prompt separately and set a window title.
# Keep incomplete CSI/OSC sequences until the next read supplies the terminator.
TERMINAL = re.compile(rb"\x1b(?:\[[0-?]*[ -/]*[@-~]|\][^\x07\x1b]*(?:\x07|\x1b\\))")
FAILURE = re.compile(rb"Login incorrect|Login timed out|Kernel panic|You are in emergency mode")
# Optional milestones never block a quiet kernel or a different init system.
STAGES = (
    ("kernel", rb"Linux version [0-9]"),
    ("init", rb"Run /[^\r\n ]+ as init process"),
    ("systemd", rb"systemd\[1\]: systemd [0-9]"),
    ("getty", rb"Started serial-getty@[^ ]+\.service"),
)
LOGIN = rb"(?m)^[-.\w]+ login: "


def measure(command, timeout, interact):
    """Run a serial dialogue without logging guest output or keystrokes."""
    start = time.monotonic()
    pending = b""
    times = {}

    def mark(label):
        times[label] = time.monotonic() - start
        print(f"{times[label]:.3f} {label}", flush=True)

    def expect(label, pattern):
        nonlocal pending
        while True:
            match = re.search(pattern, pending)
            if match:
                mark(label)
                pending = pending[match.end():]
                return
            if FAILURE.search(pending):
                raise SystemExit(f"Guest failed before {label}")
            remaining = timeout - (time.monotonic() - start)
            if remaining <= 0 or not select.select([guest.stdout], [], [], remaining)[0]:
                last = next(reversed(times), "launch")
                raise SystemExit(f"Timed out before {label} (last milestone: {last})")
            data = os.read(guest.stdout.fileno(), 65536)
            if not data:
                raise SystemExit(f"Guest exited before {label}")
            pending = TERMINAL.sub(b"", pending[-2048:] + data)
            for stage, expression in STAGES:
                if stage not in times and re.search(expression, pending):
                    mark(stage)

    def send(data):
        guest.stdin.write(data)
        guest.stdin.flush()

    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT) as guest:
        try:
            interact(expect, send)
            trailer = pending + guest.communicate(timeout=30)[0]
            mark(f"exit {guest.returncode}")
            if guest.returncode:
                raise SystemExit(f"AEMU exited with status {guest.returncode}")
            for line in trailer.splitlines():
                if line.startswith((b"aemu-stat: ", b"aemu-decode: ")):
                    print(line.decode("ascii"))
        finally:
            if guest.poll() is None:
                guest.kill()
    return times


def login_prompt(expect, send):
    expect("login", LOGIN)
    send(b"\x01x")  # Ctrl+A x, before authentication


def busybox_shell(expect, send):
    expect("initramfs", rb"Welcome to BusyBox initramfs")
    expect("shell", rb"# ")
    send(b"echo AEMU_INIT_''OK; poweroff -f\r")
    expect("marker", rb"(?m)^AEMU_INIT_OK\r*\n")
    expect("powerdown", rb"reboot: Power down")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--until", choices=("login", "shell"), required=True,
                        help="login needs the stdio monitor, shell powers off a test initramfs")
    parser.add_argument("--runs", type=int, default=1)
    parser.add_argument("--timeout", type=int, default=1200)
    parser.add_argument("emulator", help="AEMU executable or wrapper")
    parser.add_argument("arguments", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if args.runs < 1 or args.timeout < 1:
        parser.error("runs and timeout must be positive")
    command = [args.emulator, *args.arguments]
    interact = login_prompt if args.until == "login" else busybox_shell
    print(shlex.join(command), flush=True)
    times = [measure(command, args.timeout, interact)[args.until] for _ in range(args.runs)]
    print(f"{args.until} seconds: median={statistics.median(times):.3f} "
          f"min={min(times):.3f} max={max(times):.3f} runs={len(times)}")


if __name__ == "__main__":
    main()
