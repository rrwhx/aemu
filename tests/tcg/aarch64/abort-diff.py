#!/usr/bin/env python3
"""Check register commit, base writeback, ESR, FAR and ELR on cross-page loads."""
import argparse
from pathlib import Path
import sys
import subprocess

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("emulator")
    parser.add_argument("--qemu", default="qemu-system-aarch64")
    parser.add_argument("--cc")
    parser.add_argument("--objcopy", default="aarch64-linux-gnu-objcopy")
    args = parser.parse_args()
    sentinel = 0x5a5a5a5a5a5a5a5a
    expected = [(0x92000007, pc, 0x401ff000, 0x1111, 0x2222, base, sentinel, sentinel)
                for pc, base in ((32, 0x401feff8), (36, 0x401feff8), (44, 0x401feff0))]
    with tcg.workspace() as tmp:
        commands = tcg.arm_system(args, tmp, Path(__file__).with_suffix(".S"))
        for cmd in commands:
            lines = subprocess.check_output(cmd, timeout=10).splitlines()
            records = [tuple(int(x, 16) for x in line.split()) for line in lines]
            if records != expected:
                raise SystemExit(f"{cmd[0]}: unexpected abort records: {lines}")
    print("LDP X, LDR Q and LDPSW precise cross-page abort records matched")


if __name__ == "__main__":
    main()
