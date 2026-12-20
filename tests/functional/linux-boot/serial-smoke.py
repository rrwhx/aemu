#!/usr/bin/env python3
"""Send a paste through the system console and check an orderly exit."""
import errno
import fcntl
import os
from pathlib import Path
import pty
import select
import subprocess
import sys
import tempfile
import termios
import time

PASTE = b"0123456789abcdef" * 12


def read_console(child, master, log, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        readable, _, _ = select.select([master], [], [], 0.1)
        if not readable:
            if child.poll() is not None:
                break
            yield b""
            continue
        try:
            data = os.read(master, 65536)
        except OSError as error:
            if error.errno != errno.EIO:
                raise
            break
        if not data:
            break
        log.write(data)
        yield data


def stop_guest(child):
    if child.poll() is None:
        child.terminate()
        try:
            child.wait(timeout=2)
        except subprocess.TimeoutExpired:
            child.kill()


def save_checkpoint(command, prefix, master, slave, log, timeout, ready):
    output = bytearray()
    entered = False
    saved = False
    if "-monitor" not in command:
        command = [*command, "-monitor", "stdio"]
    with subprocess.Popen(command, stdin=slave, stdout=slave, stderr=slave,
                          start_new_session=True) as child:
        try:
            for data in read_console(child, master, log, timeout):
                output.extend(data)
                if not entered and ready in output:
                    os.write(master, b"\x01c")
                    entered = True
                if entered and not saved and b"(aemu) " in output:
                    os.write(master, f"ckpt {prefix}\nquit\n".encode())
                    saved = True
            if child.poll() != 0 or b"checkpoint saved at instruction" not in output:
                sys.exit(f"save failed (status={child.poll()})\n" +
                         output[-3000:].decode(errors="replace"))
        finally:
            stop_guest(child)
    snapshot, = prefix.parent.glob(prefix.name + "_icount_*")
    return snapshot


def exercise_serial(command, master, slave, log, timeout, restored, busybox=False):
    original_tty = termios.tcgetattr(slave)
    original_flags = fcntl.fcntl(slave, fcntl.F_GETFL)
    output = bytearray()
    sent = False
    monitor = "-monitor" in command
    monitor_requested = False
    info_requested = False
    with subprocess.Popen(command, stdin=slave, stdout=slave, stderr=slave,
                          start_new_session=True) as child:
        try:
            for data in read_console(child, master, log, timeout):
                output.extend(data)
                if sent or (not restored and b"AEMU_SERIAL_READY" not in output):
                    continue
                if termios.tcgetattr(slave)[3] & (termios.ECHO | termios.ICANON | termios.ISIG):
                    if not restored:
                        sys.exit("serial smoke guest left host terminal input buffered")
                    continue
                if monitor and not monitor_requested:
                    os.write(master, b"\x01c")
                    monitor_requested = True
                    continue
                if monitor and not info_requested:
                    if b"(aemu) " in output:
                        os.write(master, b"cancel this line\x03info status\n")
                        info_requested = True
                    continue
                if monitor:
                    if b"paused pc=" not in output:
                        continue
                    os.write(master, b"\x01c")
                os.write(master, PASTE + b"\r")
                sent = True
            markers = ((b"RESTORED_42:" + PASTE, b"init: exit code: 0") if busybox else
                       (b"AEMU_SERIAL_OK", b"AEMU_CLOCK_OK", b"AEMU_INIT_OK"))
            complete = all(marker in output for marker in (*markers, b"reboot: Power down"))
            if child.poll() != 0 or not sent or not complete:
                sys.exit(f"serial smoke failed (status={child.poll()}, sent={sent}), "
                         f"see {log.name}\n" + output[-3000:].decode(errors="replace"))
            if (termios.tcgetattr(slave) != original_tty or
                    fcntl.fcntl(slave, fcntl.F_GETFL) != original_flags):
                sys.exit("serial smoke guest failed to restore the host terminal")
        finally:
            stop_guest(child)


def main():
    log_path, timeout, *command = sys.argv[1:]
    timeout = float(timeout)
    busybox = command[0] == "--busybox-checkpoint"
    checkpoint = busybox or command[0] == "--checkpoint"
    ready = b"AEMU_SERIAL_READY"
    if busybox:
        # Expand the marker inside the guest so the printed command line
        # cannot trigger a save. The shell must retain state across restore.
        ready = b"READY_42"
        command.extend(["--append-extra",
                        "-- state=42; echo READY_$state; read input; sleep 1; echo RESTORED_$state:$input"])
    if checkpoint:
        command.pop(0)
    master, slave = pty.openpty()
    try:
        with Path(log_path).open("wb") as log:
            if checkpoint:
                with tempfile.TemporaryDirectory(prefix="aemu-smoke-") as tmp:
                    snapshot = save_checkpoint(command, Path(tmp) / "vm", master, slave, log, timeout, ready)
                    resumed = [command[0], "-restore", snapshot]
                    exercise_serial(resumed, master, slave, log, timeout, restored=True, busybox=busybox)
            else:
                exercise_serial(command, master, slave, log, timeout, restored=False)
    finally:
        os.close(master)
        os.close(slave)
    print(f"serial paste, timer wakeup and poweroff passed, see {log_path}")


if __name__ == "__main__":
    main()
