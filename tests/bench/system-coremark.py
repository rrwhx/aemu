#!/usr/bin/env python3
"""Measure the guest benchmark interval on the host, excluding boot and shutdown."""
from pathlib import Path
import re
import subprocess
import sys
import time

from check_coremark import coremark_ok


def main():
    if len(sys.argv) < 4:
        sys.exit(f"usage: {sys.argv[0]} ITERATIONS LOG COMMAND [ARGS...]")
    iterations, log, *command = sys.argv[1:]
    start = end = None
    count = int(iterations)
    output = bytearray()
    booted = powered_off = False
    with Path(log).open("wb", buffering=0) as saved, subprocess.Popen(
        command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT
    ) as child:
        for raw in child.stdout:
            now = time.monotonic()
            saved.write(raw)
            line = raw.strip()
            if re.match(rb"^(?:\[\s*\d+\.\d+\]\s+)?Linux version ", line):
                booted = True
            elif line == b"AEMU_COREMARK_START" and booted and start is None:
                start = now
            elif line == b"AEMU_COREMARK_END" and start is not None and end is None:
                end = now
            elif start is not None and end is None:
                output.extend(raw)
            powered_off |= end is not None and b"reboot: Power down" in line
        status = child.wait()
    if status or start is None or end is None or end <= start or not powered_off:
        sys.exit(f"incomplete guest run (status {status}), see {log}")
    seconds = end - start
    if not coremark_ok(output, count):
        sys.exit(f"CoreMark did not validate {iterations} iterations in the guest "
                 f"(host {seconds:.3f} s), see {log}")
    print(f"{count} iterations, host {seconds:.3f} s, {count / seconds:.2f} iterations/s")


if __name__ == "__main__":
    main()
