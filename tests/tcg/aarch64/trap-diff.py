#!/usr/bin/env python3
"""Compare synchronous EL0 to EL1 ESR/ELR records on native virt machines."""
import argparse
from pathlib import Path
import sys
import re
import subprocess

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("emulator")
    p.add_argument("--qemu", default="qemu-system-aarch64")
    p.add_argument("--cc")
    p.add_argument("--objcopy", default="aarch64-linux-gnu-objcopy")
    args = p.parse_args()
    with tcg.workspace() as tmp:
        commands = tcg.arm_system(args, tmp, Path(__file__).with_name("traps.S"))
        expected, actual = [subprocess.check_output(cmd, timeout=10).splitlines() for cmd in commands]
        if len(expected) not in (19, 20) or any(not re.fullmatch(b"[0-9a-f]{8} [0-9a-f]{8}", x)
                                                for x in expected):
            raise SystemExit(f"incomplete QEMU trap sequence: {expected}")
        # Arm DDI0601 ESR_EL1 EC=0x18 takes Op2 from instruction bits 7:5
        # and Op1 from 18:16. For MSR DAIFSet,#3 these are 6 and 3. QEMU's
        # daif_check() in some revisions transposes them for MSR (immediate).
        daifset = b"620cd3e6 00000024"
        if expected[9] == b"620793e6 00000024":
            expected[9] = daifset
        if expected[9] != daifset:
            raise SystemExit(f"unexpected reference DAIFSet syndrome: {expected[9]}")
        # Upstream gen_check_sp_alignment() can omit this check for performance.
        # With SA0 set, the architecture requires EC=0x26, ELR=faulting LDR.
        sp_align = b"9a000000 00000058"
        if len(expected) == 19:
            expected.insert(-1, sp_align)
        if expected[-2] != sp_align:
            raise SystemExit(f"unexpected reference stack alignment syndrome: {expected[-2]}")
        if expected != actual:
            raise SystemExit(f"ESR/ELR mismatch\nQEMU: {expected}\nAEMU: {actual}")
        print("20 EL0 syndromes/return addresses validated; ERET cleared the exclusive monitor")


if __name__ == "__main__":
    main()
