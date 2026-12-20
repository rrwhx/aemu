#!/usr/bin/env python3
"""Compare integer and vector memory instructions, base writeback and untouched bytes."""
import argparse
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg


def encodings():
    for load in ("ld", "st"):
        for fields in range(1, 5):
            for size, elem in ((1, "b"), (2, "h"), (4, "s"), (8, "d")):
                for width in (8, 16):
                    regs = ",".join(f"v{(30 + n) % 32}.{width // size}{elem}"
                                    for n in range(fields))
                    if fields == 1 or size != 8 or width != 8:
                        yield f"{load}{fields} {{{regs}}}", fields * width
                    if fields != 1:
                        yield f"{load}1 {{{regs}}}", fields * width
                    if load == "ld":
                        yield f"ld{fields}r {{{regs}}}", fields * size
                regs = ",".join(f"v{(30 + n) % 32}.{elem}" for n in range(fields))
                for lane in range(16 // size):
                    yield f"{load}{fields} {{{regs}}}[{lane}]", fields * size


def single_register():
    for load in ("ld", "st"):
        shapes = [("b", "w", 0), ("h", "w", 1), ("", "w", 2), ("", "x", 3)]
        shapes += [("", view, n) for n, view in enumerate("bhsdq")]
        if load == "ld":
            shapes += [(op, r, scale) for op, scale in (("sb", 0), ("sh", 1))
                       for r in ("w", "x")]
            shapes.append(("sw", "x", 2))
        for suffix, reg, scale in shapes:
            prefix = f"{load}r{suffix} {reg}0"
            yield f"{prefix},[x13,#{2 << scale}]"
            yield f"{prefix},[x13,#-3]!"
            yield f"{prefix},[x13],#5"
            yield f"{load}ur{suffix} {reg}0,[x13,#-3]"
            if reg in "wx":
                yield f"{load}tr{suffix} {reg}0,[x13,#-3]"
            for index, ext in (("w10", "uxtw"), ("w10", "sxtw"),
                               ("x10", "lsl"), ("x10", "sxtx")):
                for amt in {0, scale}:
                    yield f"{prefix},[x13,{index},{ext} #{amt}]"
    for op in ("ldp", "stp", "ldnp", "stnp", "ldpsw"):
        for reg in ("x",) if op == "ldpsw" else "wxsdq":
            stride = 4 if reg in "ws" or op == "ldpsw" else 8 if reg in "xd" else 16
            prefix = f"{op} {reg}0,{reg}1"
            yield f"{prefix},[x13,#{stride}]"
            if op not in ("ldnp", "stnp"):
                yield f"{prefix},[x13,#-{stride}]!"
                yield f"{prefix},[x13],#{stride}"
    for op, reg in (("ldr", "w"), ("ldr", "x"), ("ldrsw", "x"),
                    ("ldr", "s"), ("ldr", "d"), ("ldr", "q")):
        yield f"{op} {reg}0,data"
    for op in ("prfm pldl1keep,[x13,#8]", "prfum pldl3strm,[x13,#-1]",
               "prfm pstl2strm,[x13,x10,lsl #3]", "prfm plil1keep,data"):
        yield op


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("emulator")
    p.add_argument("--qemu", default="qemu-aarch64")
    p.add_argument("--cc")
    args = p.parse_args()
    ops = [f"{op},[x13]{wb}" for op, stride in encodings()
           for wb in ("", f",#{stride}", ",x14")]
    ops += list(single_register())
    # Each form runs at two starting alignments. Capture the entire destination
    # region (including surrounding bytes), registers and writeback.
    asm = [".text", ".globl _start", "_start:", "sub sp,sp,#208",
           "adr x19,table", "adr x20,data", "mov x21,#0", "mov x14,#47", "1:",
           "mov x22,#0", "2:", "add x13,sp,#64", "ldp q0,q1,[x20]",
           "stp q0,q1,[x13]", "ldp q0,q1,[x20,#32]", "stp q0,q1,[x13,#32]",
           "ldp q0,q1,[x20,#64]", "stp q0,q1,[x13,#64]",
           "ldr q0,[x20,#96]", "str q0,[x13,#96]", "add x13,x13,#16", "add x13,x13,x22",
           "ldp q30,q31,[x20,#64]", "ldp q0,q1,[x20,#96]",
           "ldp x0,x1,[x20,#112]", "mov x10,#2",
           "ldr x15,[x19,x21,lsl #3]", "blr x15",
           "stp q30,q31,[sp]", "stp q0,q1,[sp,#32]", "mov x12,sp", "sub x13,x13,x12",
           "stp x0,x1,[sp,#176]", "str x13,[sp,#192]", "mov x0,#1", "mov x1,sp", "mov x2,#200",
           "mov x8,#64", "svc #0", "add x22,x22,#3", "cmp x22,#6", "b.lo 2b",
           "add x21,x21,#1", f"cmp x21,#{len(ops)}", "b.lo 1b",
           "mov x0,#0", "mov x8,#93", "svc #0"]
    for n, op in enumerate(ops):
        asm.extend([f"op{n}:", op, "ret"])
    asm += [".balign 8", "table:"] + [f".quad op{n}" for n in range(len(ops))]
    asm += ["data:", ".byte " + ",".join(str((n * 91 + 25) % 256) for n in range(128))]
    with tcg.workspace() as tmp:
        guest = Path(tmp) / "guest"
        tcg.assemble("aarch64", guest, "\n".join(asm), cc=args.cc, flags=["-march=armv8-a"])
        tcg.compare(guest, args.qemu, args.emulator, len(ops) * 2, 200,
                       lambda n: f"{ops[n // 2]}, alignment {n % 2}", qcpu="cortex-a53")
    print(f"{len(ops)} load/store forms at two alignments matched QEMU")


if __name__ == "__main__":
    main()
