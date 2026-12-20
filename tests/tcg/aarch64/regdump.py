"""Generate a Linux guest to capture V3, X3, NZCV and FPSR after each instruction."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg


# Exercise all signs, rounding and range boundaries, normal and alternate NaNs,
# infinities and denormals. Include packed binary32 and binary16 bit patterns.
VALUES = [
    0, 0x8000000000000000, 1, 0x0010000000000000, 0x3ff0000000000000,
    0x3fe0000000000000, 0x3ff8000000000000, 0xc004000000000000,
    0x7fefffffffffffff, 0x7ff0000000000000, 0xfff0000000000000,
    0x7ff0000000001234, 0x7ff8000000001234, 0x43e0000000000000,
    0x43f0000000000000, 0x3f800000, 0x40200000, 0xc0200000, 0x7fc00123,
    0x7f800123, 0x7f800000, 0xff800000, 0x7f7fffff, 0x3c00, 0x7c00, 0x7d01,
    0x81407f01ff208010, 0x8000800080008000, 0x7fff7fff7fff7fff,
    0x0123456789abcdef, 0xfedcba9876543210,
]
MODES = [0, 1 << 22, 2 << 22, 3 << 22, 1 << 24, 1 << 25, 1 << 26]
RECORD_SIZE = 40


def make_asm(ops, modes):
    text = [".text", ".globl _start", "_start:", "sub sp, sp, #48",
            "adr x19, ops", "adr x20, inputs", "adr x21, modes",
            "mov x22, #0", "1:", "ldr x23, [x21, x22, lsl #3]",
            "msr fpcr, x23", "mov x24, #0", "2:", "mov x25, #0", "3:",
            "ldr x0, [x20, x25, lsl #3]", "mov x4, #0x3ff0", "lsl x4,x4,#48",
            "add x6, x25, #2", "ldr x5, [x20, x6, lsl #3]",
            "str x0,[sp]", "str x5,[sp,#8]", "ldr q0,[sp]",
            "stp x5,x0,[sp]", "ldr q1,[sp]",
            "fmov d2,x4", "movi v3.16b,#0x5a", "mov x3,#0xbeef",
            "mov x1,x5", "mov x2,x4", "mov x16,x0", "mov x17,x5",
            "lsl x7,x25,#28", "msr nzcv,x7", "msr fpsr,xzr",
            "ldr x8,[x19,x24,lsl #3]", "blr x8",
            "str q3,[sp]", "str x3,[sp,#16]", "mrs x6,nzcv", "mrs x7,fpsr",
            "stp x6,x7,[sp,#24]", "mov x0,#1", "mov x1,sp",
            f"mov x2,#{RECORD_SIZE}", "mov x8,#64", "svc #0",
            "add x25,x25,#1", f"cmp x25,#{len(VALUES)}", "b.lo 3b",
            "add x24,x24,#1", f"cmp x24,#{len(ops)}", "b.lo 2b",
            "add x22,x22,#1", f"cmp x22,#{len(modes)}", "b.lo 1b",
            "mov x0,#0", "mov x8,#93", "svc #0"]
    for k, op in enumerate(ops):
        text.extend([f"op{k}:", op, "ret"])
    text += [".balign 8", "ops:"] + [f".quad op{k}" for k in range(len(ops))]
    text += ["inputs:"] + [f".quad {v}" for v in VALUES + VALUES[:2]]
    text += ["modes:"] + [f".quad {v}" for v in modes]
    return "\n".join(text) + "\n"


def compare(opts, ops, modes, *, cpu="cortex-a53", arch=None, extra_asm=""):
    with tcg.workspace() as tmp:
        guest = Path(tmp) / "guest"
        asm = make_asm(ops, modes) + extra_asm
        if arch:
            asm = f".arch {arch}\n" + asm
        tcg.assemble("aarch64", guest, asm, cc=opts.cc, flags=["-march=armv8-a"])

        def describe(n):
            case, val = divmod(n, len(VALUES))
            mode, insn = divmod(case, len(ops))
            return f"{ops[insn]} input={VALUES[val]:#x} FPCR={modes[mode]:#x}"

        count = len(modes) * len(ops) * len(VALUES)
        return tcg.compare(guest, opts.qemu, opts.emulator, count, RECORD_SIZE, describe,
                              qcpu=cpu, acpu=cpu)
