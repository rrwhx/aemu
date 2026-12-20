#!/usr/bin/env python3
"""Compare RVA23U64 scalar register instructions, rounding modes and fflags."""
import argparse
from pathlib import Path
import sys
import re

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg


BITOPS = """add_uw sh1add sh2add sh3add sh1add_uw sh2add_uw sh3add_uw slli_uw
andn orn xnor clz clzw ctz ctzw cpop cpopw min minu max maxu sext_b sext_h
zext_h_rv64 orc_b rev8_rv64 rol rolw ror rorw rori roriw bclr bclri bset
bseti binv binvi bext bexti czero_eqz czero_nez mulhsu"""
FP = """fadd fsub fmul fdiv fsqrt fmadd fmsub fnmadd fnmsub fmin fmax
fminm fmaxm feq fle flt fleq fltq fclass fround froundnx fsgnj fsgnjn fsgnjx"""


def cases(encoding):
    defs = {k.lower(): int(v, 16) for k, v in re.findall(
        r"^#define (\w+) (0x[0-9a-fA-F]+)$", encoding, re.M)}
    # Spike's RV64 Zbb aliases are named differently in older encoding headers.
    if "match_rev8" in defs and "match_rev8_rv64" not in defs:
        defs["match_rev8_rv64"] = defs["match_rev8"]
        defs["mask_rev8_rv64"] = defs["mask_rev8"]
    for alias, base, imm in (("zext_h_rv64", "packw", 0), ("rev8_rv64", "grevi", 56),
                             ("orc_b", "gorci", 7)):
        if "match_" + alias not in defs:
            defs["match_" + alias] = defs["match_" + base] | (imm << 20)
            defs["mask_" + alias] = 0xfff0707f
    names = BITOPS.split()
    for t in ("s", "d"):
        names += [f"{op}_{t}" for op in FP.split()]
        for typ in ("w", "wu", "l", "lu"):
            names.extend((f"fcvt_{typ}_{t}", f"fcvt_{t}_{typ}"))
    names += """fcvt_s_d fcvt_d_s fcvt_h_s fcvt_h_d fcvt_s_h fcvt_d_h
              fcvtmod_w_d fmv_x_w fmv_w_x fmv_h_x fmv_x_h fmv_x_d fmv_d_x
              fli_s fli_d""".split()
    names += [f"mop_r_{i}" for i in range(32)] + [f"mop_rr_{i}" for i in range(8)]
    for name in names:
        match, mask = defs["match_" + name], defs["mask_" + name]
        # Unconstrained fields: rd=a0, rs1=a1, rs2=a2, rs3=a3. Vary
        # immediate and rounding fields independently of the emulator decoder.
        rms = [0, 1, 2, 3, 4, 7] if not mask & (7 << 12) else [0]
        rs1s = range(32) if name.startswith("fli_") else [11]
        for rs1 in rs1s:
            for rm in rms:
                arguments = (10 << 7) | (rm << 12) | (rs1 << 15) | (12 << 20) | (13 << 27)
                yield (name, match | (arguments & ~mask))


def guest(ops):
    bits = [0, 1, 0xffffffffffffffff, 0x8000000000000000, 0x7fffffffffffffff,
            0xffffffff00000000, 0xffffffff80000000, 0xffffffff3fe00000,
            0xffffffff7f800001, 0xffffffff7fc00000, 0xffffffffffff3e00,
            0x7ff0000000000001, 0x7ff8000000000000, 0x3ff8000000000000,
            0xbff8000000000000, 0x41dfffffffc00000, 0xfff0000000000000,
            0x40de6adbeefec001]
    asm = ["""
.option norelax
.option norvc
.globl _start
_start:
    la s0, operands
    la s6, operand_end
    la s1, result
sample:
    la s2, ops
    la s3, op_end
each_op:
    ld a0, 0(s0)
    ld a1, 8(s0)
    ld a2, 16(s0)
    ld a3, 0(s0)
    fld fa0, 16(s0)
    fld fa1, 0(s0)
    fld fa2, 8(s0)
    fld fa3, 16(s0)
    li t0, 0x66
    fscsr t0
    jalr ra, s2
    sd a0, 0(s1)
    fsd fa0, 8(s1)
    frcsr t0
    sd t0, 16(s1)
    li a0, 1
    mv a1, s1
    li a2, 24
    li a7, 64
    ecall
    addi s2, s2, 8
    bne s2, s3, each_op
    addi s0, s0, 24
    bne s0, s6, sample
    li a0, 0
    li a7, 93
    ecall
ops:"""]
    asm.extend(f".4byte {insn:#010x}\nret" for _, insn in ops)
    asm += ["op_end:\n.data\n.balign 8\noperands:"]
    for i, x in enumerate(bits):
        for y in (x, bits[(i + 5) % len(bits)], 0):
            asm.append(f".8byte {x:#x}, {y:#x}, {bits[(i+3) % len(bits)]:#x}")
    asm += ["operand_end:\n.bss\n.balign 8\nresult: .space 24"]
    return "\n".join(asm) + "\n", 3 * len(bits)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("aemu", type=Path)
    parser.add_argument("encoding", type=Path, help="Spike riscv/encoding.h")
    parser.add_argument("--qemu", default="qemu-riscv64")
    parser.add_argument("--cc")
    args = parser.parse_args()
    ops = list(cases(args.encoding.read_text()))
    program, samples = guest(ops)
    with tcg.workspace() as tmp:
        elf = tmp / "test"
        tcg.assemble("riscv64", elf, program, cc=args.cc, cpp=True,
                        flags=["-march=rv64gc", "-Wl,-e,_start"])

        def describe(index):
            sample, idx = divmod(index, len(ops))
            name, insn = ops[idx]
            return f"{name} sample={sample} opcode={insn:#010x}"

        count = tcg.compare(elf, args.qemu, args.aemu, len(ops) * samples, 24, describe,
                               qcpu="rva23u64", acpu="rva23u64")
    print(f"{count} register/fflags comparisons matched QEMU")


if __name__ == "__main__":
    raise SystemExit(main())
