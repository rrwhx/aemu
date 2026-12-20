#!/usr/bin/env python3
"""Compare LoongArch system-mode instruction results from a common ELF."""

import argparse
from pathlib import Path
import sys
import re
import subprocess

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg


LINKER = """ENTRY(_start)
PHDRS { image PT_LOAD FLAGS(5); }
SECTIONS {
    . = 0x400000;
    .text : { *(.text*) } :image
    /DISCARD/ : { *(.note*) *(.eh_frame*) }
}
"""

EXPECTED = (
    ("reset PWCL.PTBASE", 12),
    ("reset STLBPS", 12),
    ("STLBPS rejects an unsupported page size", 12),
    ("PWCL ignores unsupported PTE widths", 0xB),
    ("CSRXCHG updates PWCL's selected field", 0x8B),
    ("rdtimel.w TID", 0x17345CA),
    ("rdtimeh.w TID", 0x17345CA),
    ("rdtime.d TID", 0x17345CA),
    ("rdtime.d aliased destination", 0x17345CA),
    ("timer interrupt pending", 0x800),
    ("one-shot TCFG.EN after expiry", 1),
    ("one-shot TVAL after expiry", 0xFFFFFFFFFFFC),
    ("timer interrupt cleared by TICLR", 0),
    ("TVAL after disabling the timer", 0),
    ("break exception before the vectored IRQ", 12),
    ("timer interrupt after IDLE", 0x800),
    ("IDLE resumes after one interrupt", 1),
    ("vectored IRQ clears the preceding ESTAT.Ecode", 0),
    ("csrxchg old SAVE0", 0x4A03),
    ("csrrd new SAVE0", 0x4AC3),
    ("csrwr old SAVE15", 0),
    ("csrxchg old SAVE15", 0x18F4),
    ("csrrd new SAVE15", 0x18F1),
    ("csrrd written DBG.DCL", 0x200),
    ("csrrd written PERFCNTR0", 0x1234567887654321),
    ("csrxchg old PERFCTRL15", 0x1350),
    ("csrrd new PERFCTRL15", 0x1354),
    ("reset PERFCNTR15", 0),
    ("tlbsrch MTLB index and size", 0xC000800),
    ("tlbrd even page", 0x500003),
    ("tlbrd odd page", 0x501003),
    ("tlbsrch miss after invtlb", 1),
    ("lddir physical directory entry", 0x510000),
    ("ldpte even page and PTE mask", 0xA000000000520183),
    ("ldpte odd page and PTE mask", 0x4000000000521003),
    ("ldpte 4 KiB page shift", 12),
    ("lddir huge page level", 0x603043),
    ("ldpte even half of huge page", 0x600043),
    ("ldpte odd half of huge page", 0x700043),
    ("ldpte huge page half shift", 20),
    ("invalid huge page leaves TLBRELO0 unchanged", 0x600043),
    ("TLBFILL and ERTN retry the faulting load", 0x17178F001234ABCD),
    ("TLBRBADV from software refill", 0x104000),
    ("execute-inhibit exception", 6),
    ("execute-inhibit exception preserves BADI", 0),
    ("syscall exception", 11),
    ("break exception", 12),
    ("illegal instruction exception", 13),
    ("bounds check exception", 10),
    ("bounds check BADV equals the instruction PC", 0),
    *((f"{insn} read-only {csr}", 13)
      for csr in ("MISC", "BADI", "PGD", "CPUID", "PRCFG1", "PRCFG2", "PRCFG3", "TVAL")
      for insn in ("csrwr", "csrxchg")),
    ("PLV3 CSR access exception", 14),
    ("PLV3 syscall exception", 11),
    ("PLV after ERTN", 0),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("aemu", type=Path)
    parser.add_argument("qemu", type=Path)
    parser.add_argument("--cc")
    args = parser.parse_args()
    source = Path(__file__).with_suffix(".S").resolve()
    with tcg.workspace() as tmp:
        elf = Path(tmp) / "guest"
        linker = Path(tmp) / "image.ld"
        linker.write_text(LINKER)
        tcg.assemble("loongarch64", elf, source.read_text(), cc=args.cc, cpp=True,
                     flags=["-march=loongarch64", "-mabi=lp64d", f"-Wl,--build-id=none,-T,{linker}"])
        for cpu in ("la464", "la664"):
            common = ["-m", "256M", "-cpu", cpu, "-monitor", "none",
                      "-kernel", elf, "-append", "system-state"]
            # Deliver the short one-shot timer at a guest instruction boundary.
            # Under host scheduling QEMU can occasionally read a wrapped TVAL
            # after the guest has already observed the pending interrupt.
            for emu, options in (
                    (args.qemu, ["-M", "virt", "-display", "none", "-serial", "stdio",
                                 "-icount", "shift=3"]),
                    (args.aemu, ["-icount", "shift=3,sleep=off"])):
                result = subprocess.run([emu.resolve(), *options, *common],
                                        stdin=subprocess.DEVNULL, capture_output=True,
                                        timeout=10)
                values = [int(row, 16) for row in re.findall(
                    rb"^([0-9a-f]{16})\r?$", result.stdout, re.MULTILINE)]
                if result.returncode or len(values) != len(EXPECTED):
                    raise SystemExit(f"{emu} {cpu}: status {result.returncode}, "
                                     f"stdout={result.stdout!r}, stderr={result.stderr!r}")
                for value, (name, expected) in zip(values, EXPECTED):
                    if value != expected:
                        raise SystemExit(f"{emu} {cpu}: {name} = {value:#x}, "
                                         f"expected {expected:#x}")
            print(f"{cpu}: {len(EXPECTED)} results match and both guests powered off")


if __name__ == "__main__":
    main()
