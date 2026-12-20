#!/usr/bin/env python3
"""Compare scalar, LSX and LASX register results against a pinned QEMU tree."""

import argparse
from pathlib import Path
import random
import sys
import re

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg


def register_instructions(decode, rng, alias):
    """Fill the variable fields in the upstream decodetree patterns."""
    formats = {}
    section = ""
    registers = dict(rd=4, fd=4, vd=4, cd=4, rj=5, fj=5, vj=5, cj=5,
                     rk=6, fk=6, vk=6, va=7, fa=7, ca=5)
    for field in (("rj", "fj", "vj"), ("rk", "fk", "vk"),
                  ("fa", "va"), ())[alias % 4]:
        registers[field] = 4
    for line in decode.splitlines():
        if line.startswith("# "):
            section = line[2:]
        if line.startswith("@"):
            name, *tokens = line.split("&")[0].split()
            formats[name] = tokens
            continue
        match = re.fullmatch(r"(\w+)\s+([01. -]+)\s+(@\w+)", line.strip())
        if not match:
            continue
        name, bits, fmt = match.groups()
        if name in ("vldi", "xvldi"):
            # 0..4095 are splats. In the immediate expansion table, modes
            # 0..12 are defined. Exercise the full table once per invocation.
            if alias == 0:
                match_bits = int("".join(bits.split()).replace(".", "0"), 2)
                for imm in range(0x1d00):
                    yield name, match_bits | (imm << 5) | 4, name == "vldi"
            continue
        if name.startswith(("v", "xv")):
            if name.lstrip("x").startswith(("vld", "vst")):
                continue
        elif section not in {
            "Fixed point arithmetic operation instruction",
            "Fixed point shift operation instruction",
            "Fixed point bit operation instruction",
            "Floating point arithmetic operation instruction",
            "Floating point compare instruction",
            "Floating point conversion instruction",
            "Floating point move instruction",
        } and not name.startswith(("crc_", "crcc_")):
            continue
        bits = "".join(bits.split())
        variable = rng.getrandbits(32)
        pos = 32
        for token in formats[fmt]:
            if ":" in token:
                field, width = token.split(":")
                width = int(width.lstrip("s"))
                pos -= width
                mask = (1 << width) - 1
                values = dict(registers, fcond=4, fcsrd=3, fcsrs=3,
                              ms=mask, ls=0)
                if field in values:
                    variable = (variable & ~(mask << pos)) | (values[field] << pos)
            else:
                pos -= len(token)
        assert pos == 0 and len(bits) == 32, name
        fixed = int(bits.replace(".", "0").replace("-", "0"), 2)
        mask = int("".join("1" if b == "." else "0" for b in bits), 2)
        lsx_dest = name.startswith("v") and "vd:5" in formats[fmt]
        yield name, fixed | (variable & mask), lsx_dest


def assembly(cases, rng):
    # Each case reads a fresh register file. A raw Linux write exports GPR4,
    # FCC4, FCSR0 and XR4 without involving a guest C library or a signal ABI.
    asm = ["""
.text
.global _start
_start:
    la.local $s0, ops
    la.local $s1, end_ops
    la.local $s2, inputs
    la.local $s3, result
loop:
    xvld $xr4, $s2, 0
    xvld $xr5, $s2, 32
    xvld $xr6, $s2, 64
    xvld $xr7, $s2, 96
    ld.d $r4, $s2, 8
    ld.d $r5, $s2, 48
    ld.d $r6, $s2, 88
    movgr2cf $fcc4, $r4
    movgr2cf $fcc5, $r5
    movgr2fcsr $fcsr0, $zero
    jirl $ra, $s0, 0
    st.d $r4, $s3, 0
    movcf2gr $r4, $fcc4
    st.w $r4, $s3, 8
    movfcsr2gr $r4, $fcsr0
    st.w $r4, $s3, 12
    xvst $xr4, $s3, 16
    li.w $a0, 1
    move $a1, $s3
    li.w $a2, 48
    li.w $a7, 64
    syscall 0
    addi.d $s0, $s0, 8
    bne $s0, $s1, loop
    li.w $a0, 0
    li.w $a7, 93
    syscall 0
ops:
"""]
    asm.extend(f".word {op:#010x}\njr $ra" for _, op, _ in cases)
    asm.append("end_ops:\n.data\n.balign 32\ninputs:")
    asm.extend(f".dword {rng.getrandbits(64):#018x}" for _ in range(16))
    asm.append(".bss\n.balign 32\nresult: .space 48\n")
    return "\n".join(asm)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("qemu_src", type=Path)
    parser.add_argument("qemu", type=Path)
    parser.add_argument("aemu", type=Path)
    parser.add_argument("--cc")
    parser.add_argument("--seeds", type=int, default=8)
    args = parser.parse_args()
    decode = (args.qemu_src / "target/loongarch/insns.decode").read_text()
    count = 0
    with tcg.workspace() as tmp:
        elf = tmp / "test"
        for seed in range(args.seeds):
            rng = random.Random(seed)
            cases = list(register_instructions(decode, rng, seed))
            tcg.assemble("loongarch64", elf, assembly(cases, rng), cc=args.cc,
                            flags=["-march=la664", "-Wl,-e,_start"])

            def normalize(index, record):
                # LoongArch Vol II-a §1.1.1 leaves the upper half undefined on LSX writes.
                return record[:32] if cases[index][2] else record

            def describe(index):
                name, op, _ = cases[index]
                return f"{name} seed={seed} opcode={op:#010x}"

            count += tcg.compare(elf, args.qemu, args.aemu, len(cases), 48, describe,
                                    normalize=normalize, qcpu="la664", acpu="la664")
    print(f"{count} register comparisons matched QEMU")


if __name__ == "__main__":
    raise SystemExit(main())
