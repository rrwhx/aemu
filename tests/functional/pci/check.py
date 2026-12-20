#!/usr/bin/env python3
"""Run the host binaries built by make check-pci with a disposable NVMe disk."""

from pathlib import Path
import subprocess
import sys
import tempfile


def main(tests):
    with tempfile.TemporaryDirectory() as directory:
        disk = Path(directory) / "disk.raw"
        with disk.open("wb") as image:
            image.truncate(8 << 20)
        for test in tests:
            args = [disk] if test.name == "queues" else []
            subprocess.run([test, *args], check=True, timeout=15)
            print(f"{test.name} passed")


if __name__ == "__main__":
    if len(sys.argv) == 1:
        sys.exit("Run make -C BUILD_DIR check-pci")
    main([Path(arg) for arg in sys.argv[1:]])
