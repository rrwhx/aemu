#!/usr/bin/env python3
"""Compare SME vector modes, vector registers and the complete ZA with QEMU."""

import argparse
from pathlib import Path
import sys
import re
import resource
import signal
import subprocess

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg

EXTRA_VECTORS = (0, 1, 2, 4, 5, 6, 7)
HEADER = 384 + len(EXTRA_VECTORS) * 256


def dup_bits(size, value, reg):
    gpr = "x16" if size == "d" else "w16"
    code = f"mov {gpr}, #0\n"
    for shift in range(0, value.bit_length(), 16):
        chunk = (value >> shift) & 0xffff
        if chunk:
            code += f"movk {gpr}, #{chunk}, lsl #{shift}\n"
    return code + f"dup z{reg}.{size}, {gpr}\n"


def group(base, size, count):
    return f"{{z{base}.{size}-z{base + count - 1}.{size}}}"


def cases(reference=False):
    yield from (
        "rdsvl x3, #-7",
        "addsvl x3, x0, #3",
        "mov x20, sp\naddspl x3, sp, #-5\nsub x3, x3, x20",
        "mov x20, sp\naddsvl sp, sp, #2\nmov x3, sp\naddsvl sp, sp, #-2\nsub x3, x3, x20",
        "smstop sm\nrdsvl x3, #1\nsmstart sm",
        "smstop sm\nrdvl x3, #1\nsmstart sm",
        "smstart sm\nrdvl x3, #1",
        "smstart za\nmov x20, sp\naddpl x3, sp, #1\nsub x3, x3, x20",
        "cntb x3\nindex z3.b, #0, #1\nadd z3.b, z3.b, #7",
        "msr tpidr2_el0, x21\nmrs x3, tpidr2_el0",
        "mov x0, #1\nmsr svcr, x0\nmrs x3, svcr\nsmstart za",
        "mova za0h.b[w12, 0], p0/m, z0.b\nsmstop za\nsmstart za",
        "mova za0h.b[w12, 0], p0/m, z0.b\nsmstop sm\nsmstart sm",
        "mova za0h.b[w12, 0], p0/m, z0.b\n"
        "mov x8, #172\nsvc #0\nmrs x3, svcr\nsmstart sm",
        "mova za0h.b[w12, 0], p0/m, z0.b\n"
        "mov x0, #63\nmov x1, x21\nmov x8, #167\nsvc #0\nmrs x3, svcr\nsmstart sm",
        "mova za0h.b[w12, 0], p0/m, z0.b\n"
        "mov x1, #16\nmov x20, #32\ncmp x21, #16\ncsel x1, x20, x1, eq\n"
        "mov x0, #63\nmov x8, #167\nsvc #0\nmrs x3, svcr\n"
        "mov x0, #63\nmov x1, x21\nmov x8, #167\nsvc #0\nsmstart",
        "mov x0, #64\nmov x8, #167\nsvc #0\nmov x3, x0\nsmstart sm",
        "mov x0, #63\nmov x1, #31\nmov x8, #167\nsvc #0\nmov x3, x0\nsmstart sm",
        "ldr zt0, [x9]\nmovt x3, zt0[56]",
        "ldr zt0, [x9]\nmovt zt0[40], x21\nmovt x3, zt0[40]",
        "ldr zt0, [x9]\nzero {zt0}\nmovt x3, zt0[0]",
        "ldr zt0, [x9]\nmovt zt0[2, mul vl], z0",
        "ldr za[w12, 3], [x9, #3, mul vl]\nzero {za2.d}",
        "smstop sm\nldr za[w12, 5], [x9, #5, mul vl]\nsmstart sm",
        "mov w12, #-1\nldr za[w12, 3], [x9, #3, mul vl]\n"
        "str za[w12, 3], [x10, #3, mul vl]\nldr z3, [x10, #3, mul vl]",
        "mov x15, #0\nld1b {za0v.b[w12, 0]}, p7/z, [x15]\nst1b {za0v.b[w12, 0]}, p7, [x15]",
    )
    for esz, (size, mem) in enumerate(zip("bhsdq", "bhwdq")):
        tile = (1 << esz) - 1
        suffix = f", lsl #{esz}" if esz else ""
        for hv in "hv":
            sl = f"za{tile}{hv}.{size}[w12, 0]"
            for pg in (0, 1, 7):
                yield f"mov w12, #-1\nmova {sl}, p{pg}/m, z0.{size}\nmova z3.{size}, p{pg}/m, {sl}"
                yield f"mova {sl}, p0/m, z1.{size}\nmova z3.{size}, p{pg}/m, {sl}"
                yield (f"mova {sl}, p0/m, z1.{size}\nmov x15, #1\n"
                       f"ld1{mem} {{{sl}}}, p{pg}/z, [x9, x15{suffix}]\n"
                       f"st1{mem} {{{sl}}}, p{pg}, [x10, x15{suffix}]\nldr z3, [x10]")
            yield f"mova {sl}, p0/m, z1.{size}\nmovaz z3.{size}, {sl}"
            if size == "q":
                continue
            for regs in (2, 4):
                start = 4 - regs
                group = f"{{z{start}.{size}-z3.{size}}}"
                slices = f"za{tile}{hv}.{size}[w12, 0:{regs - 1}]"
                setup = f"cmp x21, #{regs << esz}\nb.lo 1f\nmov w12, #1\n"
                yield setup + f"mova {slices}, {group}\nmova {group}, {slices}\n1:"
                yield setup + f"mova {slices}, {group}\nmovaz {group}, {slices}\n1:"
    for regs in (2, 4):
        group = f"{{z{4 - regs}.d-z3.d}}"
        za = f"za.d[w8, 3, vgx{regs}]"
        setup = f"mov w8, #-1\nmova {za}, {group}\n"
        yield setup + f"mova {group}, {za}"
        yield setup + f"movaz {group}, {za}"
    fill = ("mov w12, #0\n1: ldr za[w12, 0], [x9]\nadd w12, w12, #1\n"
            "cmp x12, x21\nb.lo 1b\nmov w8, #-1\n")
    for rows in ("1, vgx2", "1, vgx4", "2:3", "2:3, vgx2", "2:3, vgx4",
                 "4:7", "4:7, vgx2", "0:3, vgx4"):
        yield fill + f"zero za.d[w8, {rows}]"
    yield from lookup_cases()
    yield from strided_memory_cases()
    yield from vector_arithmetic_cases()
    yield from vector_permutation_cases()
    yield from vector_conversion_cases()
    yield from (
        "aese z3.b, z3.b, z1.b",
        "aesd z3.b, z3.b, z1.b",
        "aesmc z3.b, z3.b",
        "aesimc z3.b, z3.b",
        "aesemc {z0.b-z3.b}, {z0.b-z3.b}, z3.q[3]",
        "aesdimc {z2.b-z3.b}, {z2.b-z3.b}, z2.q[1]",
        "sm4e z3.s, z3.s, z2.s",
        "sm4ekey z3.s, z0.s, z1.s",
        "rax1 z3.d, z2.d, z3.d",
    )
    yield from array_arithmetic_cases()
    yield from outer_product_cases(reference)
    for dst, src in (("s", "b"), ("d", "h"), ("s", "h"), ("s", "s")):
        ops = (("smop", "umop", "sumop", "usmop") if (dst, src) in (("s", "b"), ("d", "h"))
               else ("smop", "umop") if src == "h" else ("bmop",))
        tile = 3 if dst == "s" else 7
        setup = f"index z0.{src}, #-9, #7\nindex z1.{src}, #5, #-3\n"
        for op in ops:
            for pred in ("p0", "p1", "p7"):
                for change in "as":
                    yield setup + f"{op}{change} za{tile}.{dst}, p0/m, {pred}/m, z0.{src}, z1.{src}"
    for dst in "sd":
        for axis in "hv":
            op = f"add{axis}a"
            insn = f"{op} za1.{dst}, p1/m, p2/m, z0.{dst}"
            yield f"index z0.{dst}, #-7, #3\n{insn}\n{insn}"
    for dst, src in ("hh", "ss", "dd", "sh"):
        setup = f"fdup z0.{src}, #-1.5\nfdup z1.{src}, #2.0\n"
        tile = {"h": 1, "s": 3, "d": 7}[dst]
        for op in ("fmopa", "fmops"):
            for mask in ("p0", "p1", "p7"):
                yield setup + f"{op} za{tile}.{dst}, {mask}/m, p0/m, z0.{src}, z1.{src}"
    for dst in "hs":
        for op in ("bfmopa", "bfmops"):
            for value in (0x3fc1, 0x8001, 0xff80, 0x7f80, 0x7f91, 0x7fc1):
                setup = f"mov w17, #{value}\ndup z0.h, w17\nmov w17, #0x4000\ndup z1.h, w17\n"
                for mode in (0, 1 << 13, 1 << 19, 1 << 24):
                    yield (setup + f"mov x17, #{mode}\nmsr fpcr, x17\n"
                           f"{op} za0.{dst}, p1/m, p0/m, z0.h, z1.h")
    for dst in "hs":
        for fmt in (0, 1, 8, 9, 2):
            for scale in (0, 3, 15):
                for mask in ("p0", "p1", "p7"):
                    yield (f"mov x17, #{fmt}\nmovk x17, #{scale}, lsl #16\nmsr fpmr, x17\n"
                           "index z0.b, #3, #7\nindex z1.b, #-9, #5\n"
                           f"fmopa za0.{dst}, {mask}/m, p1/m, z0.b, z1.b")


def lookup_cases():
    setup = "ldr zt0, [x9]\nindex z3.b, #5, #-7\n"
    for i, size in enumerate("bhs"):
        for width in (2, 4):
            for regs in (1, 2, 4):
                for stride in (1, 16 // regs) if regs > 1 and size != "s" else (1,):
                    count = (8 << i) // (width * regs)
                    if not count:
                        continue
                    base = 4 - regs if stride == 1 else 3
                    destinations = [base + r * stride for r in range(regs)]
                    group = ", ".join(f"z{r}.{size}" for r in destinations)
                    if regs > 1:
                        group = "{" + group + "}"
                    for index in range(count):
                        for r in destinations:
                            yield setup + f"luti{width} {group}, zt0, z3[{index}]\nmov z3.d, z{r}.d"
    for group, source, regs in (("{z0.b-z3.b}", "{z2-z3}", (0, 1, 2, 3)),
                                ("{z3.b, z7.b, z11.b, z15.b}", "{z14-z15}", (3, 7, 11, 15))):
        for r in regs:
            yield (setup + "index z14.b, #-13, #5\nindex z15.b, #11, #-9\n"
                   f"luti4 {group}, zt0, {source}\nmov z3.d, z{r}.d")


def strided_memory_cases():
    for esz, (size, mem) in enumerate(zip("bhsd", "bhwd")):
        offset = f"x0, lsl #{esz}" if esz else "x0"
        for regs in (2, 4):
            regs_list = [3 + r * 16 // regs for r in range(regs)]
            group = "{" + ", ".join(f"z{r}.{size}" for r in regs_list) + "}"
            setup = "add x9, x9, #1024\nptrue pn8.b\n"
            prep = "add x20, x21, #1\nwhilelo pn9.b, xzr, x20, vlx4\n"
            for i, r in enumerate(regs_list):
                yield setup + f"ld1{mem} {group}, pn8/z, [x9, {offset}]\nmov z3.d, z{r}.d"
                yield (setup + f"ldnt1{mem} {group}, pn8/z, [x9, #-{regs}, mul vl]\n"
                       f"stnt1{mem} {group}, pn8, [x10]\nldr z3, [x10, #{i}, mul vl]")
                yield (setup + prep + f"ld1{mem} {group}, pn8/z, [x9]\n"
                       f"st1{mem} {group}, pn9, [x10, {offset}]\nldr z3, [x10, #{i}, mul vl]")


def vector_arithmetic_cases():
    for size, bits in zip("bhsd", (8, 16, 32, 64)):
        sign = 1 << (bits - 1)
        init = "".join(f"index z{r}.{size}, #{r - 7}, #{r + 1}\n" for r in range(8))
        for regs in (2, 4):
            dst, other = group(0, size, regs), group(4, size, regs)
            for op in ("smax", "smin", "umax", "umin", "srshl", "urshl", "sqdmulh", "add"):
                for rhs in (f"z{regs - 1}.{size}", f"z7.{size}", dst, other):
                    if op != "add" or not rhs.startswith("{"):
                        yield init + f"{op} {dst}, {dst}, {rhs}"
            for shift in (-bits - 1, -bits, -1, 0, bits - 1, bits, 0x100):
                edge = dup_bits(size, sign, 0) + dup_bits(size, shift & (2 * sign - 1), 1)
                for op in ("srshl", "urshl"):
                    yield init + edge + f"{op} {dst}, {dst}, z1.{size}"
            yield init + dup_bits(size, sign, 0) + f"sqdmulh {dst}, {dst}, z0.{size}"
            for op in ("sclamp", "uclamp"):
                for n, m in ((1, 2), (2, 1), (0, 0)):
                    yield init + f"{op} {dst}, z{n}.{size}, z{m}.{size}"
    fp_values = {
        "half": ("h", 0x3e00, 0xc120, 0x7e05, 0x7c05, 0x8000),
        "single": ("s", 0x3fc00000, 0xc1200000, 0x7fc00005, 0x7f800005, 0x80000000),
        "double": ("d", 0x3ff8000000000000, 0xc024000000000000, 0x7ff8000000000005,
                   0x7ff0000000000005, 0x8000000000000000),
        "bfloat": ("h", 0x3fc0, 0xc120, 0x7fc5, 0x7f85, 0x8000),
    }
    for kind, (size, positive, negative, nan, snan, minus_zero) in fp_values.items():
        prefix = "bf" if kind == "bfloat" else "f"
        init = "".join(dup_bits(size, value, r) for r, value in enumerate(
            (positive, negative, nan, snan, 1, minus_zero, 0, positive)))
        for regs in (2, 4):
            dst, other = group(0, size, regs), group(4, size, regs)
            for name in ("max", "min", "maxnm", "minnm", "mul", "scale"):
                for rhs in (f"z{regs - 1}.{size}", f"z7.{size}", dst, other):
                    n = other if name == "mul" else dst
                    yield init + f"{prefix}{name} {dst}, {n}, {rhs}"
            for n, m in ((1, 5), (2, 3), (3, 2)):
                yield init + f"{prefix}clamp {dst}, z{n}.{size}, z{m}.{size}"
            if prefix == "f":
                for name in ("famax", "famin"):
                    yield init + f"{name} {dst}, {dst}, {other}"


def vector_permutation_cases():
    for esz, size in enumerate("bhsdq"):
        init = "".join(f"index z{r}.b, #{r - 7}, #{r + 1}\n" for r in range(8))
        for regs in (2, 4):
            dst, other = group(0, size, regs), group(4, size, regs)
            for op in ("zip", "uzp"):
                for operands in ((f"z0.{size}, z1.{size}", f"z1.{size}, z7.{size}") if regs == 2 else (dst, other)):
                    yield (init + f"cmp x21, #{regs << esz}\nb.lo 1f\n{op} {dst}, {operands}\n"
                           "1: msr nzcv, xzr")
            if size != "q":
                for raw in (0, 0x8001, 7, 28, 0x8009, 0x8048, 0x03ff, 0xbffc):
                    pred = dup_bits("h", raw, 3) + "pmov p8.b, z3\n"
                    yield init + pred + f"sel {dst}, pn8, {other}, {dst}"
                    yield init + pred + f"sel {other}, pn8, {other}, {dst}"
                for sign in ("lo", "hi"):
                    pred = (f"add x15, x21, #1\nwhile{sign} pn8.b, xzr, x15, vlx{regs}\n" if sign == "lo"
                            else f"add x15, x21, #1\nwhilehi pn8.b, x15, xzr, vlx{regs}\n")
                    yield init + pred + f"sel {dst}, pn8, {dst}, {other}"


def vector_conversion_cases():
    for count, src, dst, max_shift in ((2, "s", "h", 16), (4, "s", "b", 32), (4, "d", "h", 64)):
        top = (1 << (32 if src == "s" else 64)) - 1
        init = "".join(dup_bits(src, value & top, r) for r, value in enumerate(
            (top, top // 2, (top + 1) // 2, 37)))
        for rd in (0, count - 1, 7):
            for op in ("sqcvt", "uqcvt", "sqcvtu", "sqcvtn", "uqcvtn", "sqcvtun"):
                yield init + f"{op} z{rd}.{dst}, {group(0, src, count)}"
            for shift in (1, max_shift // 2, max_shift):
                for op in ("sqrshr", "uqrshr", "sqrshru", "sqrshrn", "uqrshrn", "sqrshrun"):
                    yield init + f"{op} z{rd}.{dst}, {group(0, src, count)}, #{shift}"
    for src, dst in ("bh", "hs", "sd"):
        for op in ("sunpk", "uunpk"):
            init = f"index z0.{src}, #-7, #9\nindex z1.{src}, #7, #-9\n"
            for rn in (0, 1, 6):
                yield init + f"{op} {group(0, dst, 2)}, z{rn}.{src}"
            for rn in (0, 2, 4):
                yield init + f"{op} {group(0, dst, 4)}, {group(rn, src, 2)}"
    for value in (0x7f800001, 0x7fc00021, 0x80000000, 0x000fffff, 0x3fc12345, 0xbf800123, 0xffffffff):
        init = (dup_bits("s", value, 0) + "fdup z1.s, #-1.5\nfdup z2.s, #3.5\n"
                "index z3.s, #-7, #13\n")
        for op in ("fcvt", "fcvtn", "bfcvt", "bfcvtn"):
            for rd in (0, 1, 7):
                yield init + f"{op} z{rd}.h, {group(0, 's', 2)}"
        for op in ("fcvtzs", "fcvtzu", "scvtf", "ucvtf", "frintn", "frintp", "frintm", "frinta"):
            for regs in (2, 4):
                for rd in (0, 4):
                    yield init + f"{op} {group(rd, 's', regs)}, {group(0, 's', regs)}"
    for value in (0x3c00, 0x03ff, 0x7c07, 0x7f10, 0x8000, 0xfe00):
        init = dup_bits("h", value, 0) + "fdup z1.h, #-1.5\nzip1 z0.h, z0.h, z1.h\n"
        for op in ("fcvt", "fcvtl"):
            yield init + f"{op} {group(0, 's', 2)}, z0.h"
    for fpmr in (0, 1 | (1 << 3) | (1 << 6), 3 << 16, (1 << 32) | (5 << 24) | (1 << 15)):
        init = dup_bits("d", fpmr, 7) + "mov x17, v7.d[0]\nmsr fpmr, x17\n"
        for op in ("f1cvt", "f2cvt", "f1cvtl", "f2cvtl", "bf1cvt", "bf2cvt", "bf1cvtl", "bf2cvtl"):
            yield init + f"{op} {group(0, 'h', 2)}, z1.b"
        for op, size, regs in (("fcvt", "h", 2), ("fcvt", "s", 4), ("fcvtn", "s", 4)):
            inputs = "".join(f"fdup z{r}.{size}, #{r + 1}.5\n" for r in range(regs))
            yield init + inputs + f"{op} z1.b, {group(0, size, regs)}"


def array_arithmetic_cases():
    def inputs(size):
        return "".join(f"index z{r}.{size}, #{7 - r}, #{r - 9}\n" for r in range(8))

    def array(size, offset, regs):
        return f"za.{size}[w8, {offset}" + (f", vgx{regs}]" if regs > 1 else "]")

    for regs in (2, 4):
        for size in "sd":
            dst, src = array(size, 7, regs), group(0, size, regs)
            init = inputs(size) + f"mov w8, #-1\nmova {array('d', 7, regs)}, {group(4, 'd', regs)}\n"
            for op in ("add", "sub"):
                for rhs in ("", f", z1.{size}", f", {group(4, size, regs)}"):
                    yield init + f"{op} {dst}, {src}{rhs}"
        for size, prefix, snan in (("h", "f", 0x7c03), ("s", "f", 0x7f800003),
                                   ("d", "f", 0x7ff0000000000003), ("h", "bf", 0x7f83)):
            dst = array(size, 3, regs)
            init = (inputs(size) + "mov w8, #9\n"
                    + f"mova {array('d', 3, regs)}, {group(4, 'd', regs)}\n"
                    + f"fdup z0.{size}, #-1.5\n"
                    + dup_bits(size, snan, 1) + dup_bits(size, 1, 2))
            for op in ("add", "sub"):
                for fpcr in (0, 1 << 13, 1 << 19, 1 << 24, 2 << 22):
                    yield (init + f"mov x16, #{fpcr}\nmsr fpcr, x16\n"
                           f"{prefix}{op} {dst}, {group(0, size, regs)}")
        for dst_size, src_size, last_index in (("s", "b", 3), ("s", "h", 3), ("d", "h", 1)):
            dst, src = array(dst_size, 5, regs), group(0, src_size, regs)
            init = inputs(src_size) + f"mov w8, #-1\nmova {array('d', 5, regs)}, {group(4, 'd', regs)}\n"
            for prefix in (("s", "u", "su", "us") if src_size == "b" else ("s", "u")):
                other = f"z7.{src_size}"
                yield init + f"{prefix}dot {dst}, {src}, {other}"
                if prefix != "su":
                    yield init + f"{prefix}dot {dst}, {src}, {group(4, src_size, regs)}"
                for index in (0, last_index):
                    yield init + f"{prefix}dot {dst}, {src}, {other}[{index}]"
                    if (regs == 2 and (dst_size, src_size) == ("s", "h")) or (
                            regs == 4 and (dst_size == "d" or src_size == "b")):
                        yield init + f"{prefix}vdot {dst}, {src}, {other}[{index}]"

    for dst_size, src_size, slices in (("s", "h", 2), ("s", "b", 4), ("d", "h", 4)):
        base = inputs(src_size) + "mov w8, #-1\nldr za[w12, 0], [x9]\n"
        for regs in (1, 2, 4):
            start = (16 if regs == 1 else 8) - slices
            dst = array(dst_size, f"{start}:{start + slices - 1}", regs)
            src = f"z0.{src_size}" if regs == 1 else group(0, src_size, regs)
            other = f"z7.{src_size}"
            for prefix in ("s", "u", "su", "us") if src_size == "b" else ("s", "u"):
                for op in (("a", "s") if len(prefix) == 1 else ("a",)):
                    insn = prefix + "ml" + op + ("l" if slices == 2 else "ll")
                    if prefix != "su" or regs > 1:
                        yield base + f"{insn} {dst}, {src}, {other}"
                    if regs > 1 and prefix in ("s", "u", "us"):
                        yield base + f"{insn} {dst}, {src}, {group(4, src_size, regs)}"
                    for index in (0, 15 if src_size == "b" else 7):
                        yield base + f"{insn} {dst}, {src}, {other}[{index}]"
    yield (inputs("b") + "index z31.b, #13, #-4\n"
           "sdot za.s[w8, 0, vgx2], {z31.b-z0.b}, z1.b")

    for regs in (2, 4):
        for size, prefix, snan in (("h", "f", 0x7c03), ("s", "f", 0x7f800003),
                                   ("d", "f", 0x7ff0000000000003), ("h", "bf", 0x7f83)):
            dst, src = array(size, 7, regs), group(0, size, regs)
            init = ("mov w8, #-1\n" + inputs(size)
                    + f"mova {array('d', 7, regs)}, {group(4, 'd', regs)}\n"
                    + f"fdup z0.{size}, #-1.5\nfdup z4.{size}, #2.25\n"
                    + dup_bits(size, snan, 1) + dup_bits(size, 1, 2))
            for op in ("mla", "mls"):
                for other in (f"z4.{size}", group(4, size, regs),
                              f"z4.{size}[{dict(h=7, s=3, d=1)[size]}]"):
                    yield init + f"{prefix}{op} {dst}, {src}, {other}"
        for prefix, snan in (("f", 0x7c03), ("bf", 0x7f83)):
            init = (inputs("h") + dup_bits("h", snan, 2) + dup_bits("h", 0x8001, 3)
                    + f"mova {array('d', 2, regs)}, {group(4, 'd', regs)}\n")
            dst, src = array("s", 2, regs), group(0, "h", regs)
            for fpcr in (0, 1 << 13, 1 << 19):
                setup = init + f"mov x16, #{fpcr}\nmsr fpcr, x16\n"
                for other in ("z4.h", group(4, "h", regs), "z4.h[3]"):
                    yield setup + f"{prefix}dot {dst}, {src}, {other}"
                if regs == 2:
                    yield setup + f"{prefix}vdot {dst}, {src}, z4.h[1]"

    for regs in (1, 2, 4):
        dst = array("s", "2:3", regs)
        src = "z0.h" if regs == 1 else group(0, "h", regs)
        init = inputs("h") + dup_bits("h", 0x3f9f, 0) + "ldr za[w12, 0], [x9]\n"
        for op in ("fmlal", "fmlsl", "bfmlal", "bfmlsl"):
            for other in ("z4.h", "z4.h[7]"):
                yield init + f"{op} {dst}, {src}, {other}"
            if regs > 1:
                yield init + f"{op} {dst}, {src}, {group(4, 'h', regs)}"

    for regs in (1, 2, 4):
        src = "z0.b" if regs == 1 else group(0, "b", regs)
        for fpmr in (0, 1, 8, 9 | (1 << 14), 3 << 16, 2):
            init = (inputs("b") + dup_bits("d", fpmr, 7)
                    + "mov x17, v7.d[0]\nmsr fpmr, x17\n"
                    "mov w8, #-1\nldr za[w12, 0], [x9]\n")
            for size, slices, op in (("h", "2:3", "fmlal"), ("s", "4:7", "fmlall")):
                dst = array(size, slices, regs)
                for other in ("z4.b", "z4.b[15]"):
                    yield init + f"{op} {dst}, {src}, {other}"
                if regs > 1:
                    yield init + f"{op} {dst}, {src}, {group(4, 'b', regs)}"
                    dst = array(size, 3, regs)
                    for other in ("z4.b", group(4, "b", regs), f"z4.b[{7 if size == 'h' else 3}]"):
                        yield init + f"fdot {dst}, {src}, {other}"


def tmop_reference(op, tile, dst, src, terms, zk, index):
    """Pack dense operands for one column and evaluate it with MOPA."""
    bytes_per_row = 1 << "bhsd".index(dst)
    src_bytes = bytes_per_row // terms
    src_bits = src_bytes * 8
    count_shift = bytes_per_row.bit_length() - 1
    control_shift = terms.bit_length()
    size = "bhsd".index(src)
    load = ("ldrb w19", "ldrh w19", "ldr w19")[size]
    store = "strh w16" if dst == "h" else "str w16"
    groups = 2 if terms == 4 else 1
    selected = terms // groups
    code = [
        "str z0, [x10]", "str z1, [x10, #1, mul vl]",
        f"str z{zk}, [x10, #2, mul vl]",
        "addsvl x4, x10, #1", "addsvl x5, x10, #2", "addsvl x6, x10, #3",
        f"lsr x13, x21, #{count_shift}", f"lsl x14, x13, #{control_shift}",
        "lsr x14, x14, #3", f"mov x15, #{index}", "madd x5, x14, x15, x5",
        "mov x7, #0", "ptrue p4.b", f"index z17.{src}, #0, #1",
    ]
    if terms > 1:
        code.append(f"lsr z17.{src}, z17.{src}, #{terms.bit_length() - 1}")
    code += [
        f"1: lsl x14, x7, #{control_shift}", "lsr x15, x14, #3",
        "ldrb w15, [x5, x15]", "and w14, w14, #7", "lsr w15, w15, w14",
        "mov x22, #0", "2: mov x16, #0", f"lsl x18, x22, #{count_shift}",
    ]
    for part in range(groups):
        code.append(f"mov w17, #{selected * src_bits * part}")
        for i in range(2 * selected):
            base = "x4" if part or i >= terms else "x10"
            offset = (i % terms) * src_bytes
            code += [
                f"tbz w15, #{2 * selected * part + i}, 3f",
                f"cmp w17, #{(part + 1) * selected * src_bits}", "b.hs 3f",
                f"add x19, {base}, x18", f"{load}, [x19, #{offset}]",
                "lsl x19, x19, x17", "orr x16, x16, x19",
                f"add w17, w17, #{src_bits}", "3:",
            ]
    code += [
        f"{store}, [x6, x18]", "add x22, x22, #1", "cmp x22, x13", "b.lo 2b",
        "ldr z16, [x6]", f"dup z18.{src}, w7", f"cmpeq p5.{src}, p4/z, z17.{src}, z18.{src}",
        f"{op} za{tile}.{dst}, p4/m, p5/m, z16.{src}, z2.{src}",
        "add x7, x7, #1", "cmp x7, x13", "b.lo 1b", "msr nzcv, xzr",
    ]
    return "\n".join(code)


def outer_product_cases(reference):
    def operands(prefix, src, registers):
        if prefix == "bf":
            return "".join(dup_bits("h", value, reg) for reg, value in
                           zip(registers, (0xbfc0, 0x4000, 0x4040, 0x7f85)))
        if prefix == "f" and src != "b":
            return "".join(f"fdup z{reg}.{src}, #{value}\n" for reg, value in
                           zip(registers, (-1.5, 2.25, 3.5, -0.25)))
        return "".join(f"index z{reg}.{src}, #{value}, #{step}\n"
                       for reg, (value, step) in zip(registers, ((-11, 5), (5, -9), (13, -2), (3, 11))))

    shapes = (
        ("f", "h", "h", 1), ("f", "s", "s", 1), ("f", "d", "d", 1),
        ("bf", "h", "h", 1), ("f", "s", "h", 2), ("bf", "s", "h", 2),
        ("f", "h", "b", 2), ("f", "s", "b", 4),
        ("s", "s", "h", 2), ("u", "s", "h", 2),
        ("s", "s", "b", 4), ("u", "s", "b", 4), ("su", "s", "b", 4), ("us", "s", "b", 4),
        ("s", "d", "h", 4), ("u", "d", "h", 4), ("su", "d", "h", 4), ("us", "d", "h", 4),
    )
    for prefix, dst, src, terms in shapes:
        tile = {"h": 1, "s": 3, "d": 7}[dst]
        init = f"mov w12, #{tile}\nldr za[w12, 0], [x9]\n"
        init += operands(prefix, src, (0, 1, 30, 31))
        modes = (0, 1 << 13) if prefix == "bf" else (0,)
        for fpcr in modes:
            setup = init + f"mov x16, #{fpcr}\nmsr fpcr, x16\n"
            for n in (f"z0.{src}", group(0, src, 2)):
                for m in (f"z30.{src}", group(30, src, 2)):
                    for change in ("a" if src == "b" and prefix == "f" else "as"):
                        yield setup + f"{prefix}mop4{change} za{tile}.{dst}, {n}, {m}"

    for prefix, dst, src, terms in (shape for shape in shapes if shape[1] != "d"):
        tile = {"h": 1, "s": 3}[dst]
        init = f"mov w12, #{tile}\nldr za[w12, 0], [x9]\n" + operands(prefix, src, (0, 1, 2))
        if prefix == "f" and src == "b":
            init += "mov w16, #1\nmovk w16, #19, lsl #16\nmsr fpmr, x16\n"
        for zk, index in ((20, 0), (21, 1), (29, 2), (31, 3)):
            setup = init + f"index z{zk}.b, #{zk - 24}, #{index * 2 + 1}\n"
            if reference:
                yield setup + tmop_reference(f"{prefix}mopa", tile, dst, src, terms, zk, index)
            else:
                yield setup + f"{prefix}tmopa za{tile}.{dst}, {group(0, src, 2)}, z2.{src}, z{zk}[{index}]"

    for fpmr in (0, 1, 8, 9 | (1 << 14), 3 << 16, 2):
        init = (dup_bits("d", fpmr, 7) + "mov x17, v7.d[0]\nmsr fpmr, x17\n"
                "mov w8, #-1\nindex z0.b, #-5, #7\nindex z1.b, #11, #-7\nindex z2.b, #9, #3\n")
        for index in range(8):
            if reference:
                yield (init + "trn1 z16.b, z0.b, z1.b\ntrn2 z17.b, z0.b, z1.b\n"
                       f"fdot za.h[w8, 7, vgx2], {{z16.b-z17.b}}, z2.b[{index}]")
            else:
                yield init + f"fvdot za.h[w8, 7, vgx2], {{z0.b-z1.b}}, z2.b[{index}]"
        for change in "bt":
            for index in range(4):
                if reference:
                    select = ("and z8.s, z8.s, #0xffff" if change == "b"
                              else "lsr z8.s, z8.s, #16")
                    yield (init + "trn1 z21.b, z0.b, z1.b\ntrn2 z22.b, z0.b, z1.b\n"
                           "dup z23.h, #0\ntrn1 z16.h, z21.h, z23.h\n"
                           "trn1 z17.h, z22.h, z23.h\ntrn2 z18.h, z21.h, z23.h\n"
                           "trn2 z19.h, z22.h, z23.h\nmov z8.d, z2.d\n"
                           + select + "\n"
                           + f"fdot za.s[w8, 7, vgx4], {{z16.b-z19.b}}, z8.b[{index}]")
                else:
                    yield init + f"fvdot{change} za.s[w8, 7, vgx4], {{z0.b-z1.b}}, z2.b[{index}]"


def assembly(tests):
    text = [
        ".arch armv9.2-a+sme2p2+sme-f16f16+sme-b16b16+sme-i16i64+sme-f64f64+sme-lutv2"
        "+sme-f8f16+sme-f8f32+fp8+sve-b16b16+sve-bfscale+faminmax+sme-mop4+sme-tmop"
        "+sve2-aes+sve-aes2+sve2-sm4+sve2-sha3",
        ".text", ".globl _start", "_start:",
        "ldr x24, [sp]", "mov w25, #0", "cmp x24, #3", "b.ne 1f",
        "ldr x0, [sp, #24]", "ldrb w25, [x0]", "cmp w25, #'d'", "b.eq disabled",
        "1: rdsvl x20, #1", "cmp x20, #32", "b.ne fail",
        "ldr x1, [sp, #16]", "ldrb w1, [x1]", "sub w1, w1, #64", "lsl x1, x1, #4",
        "mov x0, #63", "mov x8, #167", "svc #0", "mov x21, x0",
        "rdsvl x20, #1", "cmp x20, x21", "b.ne fail",
        "cmp w25, #'z'", "b.eq inactive_za", "cmp w25, #'m'", "b.eq nonstreaming",
        "cmp w25, #'s'", "b.eq short_group", "cmp w25, #'t'", "b.eq nonstreaming_strided",
        "cmp w25, #'v'", "b.eq nonstreaming_vectors", "cmp w25, #'p'", "b.eq short_zip",
    ]
    for case in tests:
        text.extend(("bl init", case, "bl emit"))
    text.extend((
        "mov x0, #0", "b done", "fail:", "mov x0, #1", "done:", "mov x8, #93", "svc #0",
        "disabled:", "rdsvl x3, #1", "b fail",
        "inactive_za:", "smstart sm", "zero {za}", "b fail",
        "nonstreaming:", "smstart za", "mova z3.s, p0/m, za0h.s[w12, 0]", "b fail",
        "short_group:", "smstart", "mova {z0.d-z3.d}, za0h.d[w12, 0:3]", "b fail",
        "nonstreaming_strided:", "ld1w {z3.s, z11.s}, pn8/z, [x9]", "b fail",
        "nonstreaming_vectors:", "smin {z0.d-z1.d}, {z0.d-z1.d}, z2.d", "b fail",
        "short_zip:", "smstart", "zip {z0.q-z3.q}, {z4.q-z7.q}", "b fail",
        "init:", "smstop", "smstart", "msr fpcr, xzr", "msr fpsr, xzr", "msr nzcv, xzr",
        "adr x9, input", "adr x10, scratch", "mov x11, x10", "add x16, x10, #1024",
        "1: stp xzr, xzr, [x11], #16", "cmp x11, x16", "b.lo 1b", "msr nzcv, xzr",
        "mov w12, #0", "mov w8, #0", "mov x3, #0", "mov x0, #7",
        "index z0.b, #5, #3", "index z1.b, #-3, #4", "index z2.b, #-7, #5", "dup z3.b, #0x52",
        "ptrue p0.b", "ptrue p1.b, vl7", "ptrue p2.s, vl3", "ptrue p3.b, vl1", "pfalse p7.b", "ret",
        "emit:", "adr x17, result", "str z3, [x17]", "add x18, x17, #256", "str p3, [x18]",
        "str x3, [x17, #288]", "mrs x0, fpsr", "mrs x1, nzcv", "stp x0, x1, [x17, #296]",
        "mrs x0, svcr", "str x0, [x17, #312]", "add x18, x17, #320", "str zt0, [x18]",
        *(f"add x18, x17, #{384 + i * 256}\nstr z{r}, [x18]"
          for i, r in enumerate(EXTRA_VECTORS)),
        f"add x18, x17, #{HEADER}", "mov w12, #0",
        "2: str za[w12, 0], [x18]", "add x18, x18, x21", "add w12, w12, #1",
        "cmp x12, x21", "b.lo 2b", "smstop",
        "mov x0, #1", "mov x1, x17", "sub x2, x18, x17", "mov x8, #64", "svc #0", "ret",
        ".section .rodata", ".balign 256", "input:", ".set n, 0", ".rept 256",
        ".quad 0xdeadbeef7fffffff ^ n, 0x0123456789abcdef ^ n",
        ".set n, n + 0x01020304050607", ".endr",
        ".bss", ".balign 256", "scratch: .space 1024", f"result: .space {HEADER + 256 * 256}",
        '.section .note.GNU-stack,"",@progbits',
    ))
    return "\n".join(text) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("emulator")
    parser.add_argument("--qemu", default="qemu-aarch64")
    parser.add_argument("--cc")
    args = parser.parse_args()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    tests = list(cases())
    # Use equivalent sequences for QEMU versions with TMOP and FP8 FVDOT bugs.
    reference = list(cases(reference=True))
    assert len(reference) == len(tests)
    requests = (0, 16, 32, 48, 64, 80, 96, 112, 128, 160, 224, 256, 272)
    with tcg.workspace() as tmp:
        guest, reference_guest = Path(tmp) / "sme", Path(tmp) / "sme-reference"
        for binary, instructions in ((guest, tests), (reference_guest, reference)):
            tcg.assemble("aarch64", binary, assembly(instructions), cc=args.cc)
        emulators = ((args.qemu, "max", "max,sme=off", reference_guest),
                     (args.emulator, "max", "max,-sme", guest))
        for emulator, cpu, disabled, binary in emulators:
            for mode in "dzmstvp":
                run = subprocess.run([emulator, "-cpu", disabled if mode == "d" else cpu,
                                      binary, "A", mode], capture_output=True, timeout=20)
                if run.returncode not in (-signal.SIGILL, 128 + signal.SIGILL):
                    raise SystemExit(f"{emulator}: expected SIGILL for {mode}: {run.returncode} {run.stderr!r}")
        for req in requests:
            vl = 1 << (min(256, max(16, req)).bit_length() - 1)
            size = HEADER + vl * vl
            results = tcg.records(guest, args.qemu, args.emulator, len(tests), size,
                                  qcpu="max", acpu="max", args=[chr(64 + req // 16)],
                                  reference_guest=reference_guest, timeout=20)
            for i, case in enumerate(tests):
                ref, result = (data[i * size:(i + 1) * size] for data in results)
                if match := re.search(r"ld1([bhwdq]) \{za(\d+)v\.\w+\[w12, 0\]\}, p1/z", case):
                    # QEMU's vertical RAM load skips zeroing after the last active lane.
                    esz = 1 << "bhwdq".index(match[1])
                    tile = int(match[2])
                    ref = bytearray(ref)
                    for row in range((7 + esz - 1) // esz * esz, vl, esz):
                        offset = HEADER + (row + tile) * vl
                        ref[offset:offset + esz] = bytes(esz)
                if result != ref:
                    offset = next(j for j in range(size) if result[j] != ref[j])
                    raise SystemExit(f"SVL={vl}, {case}, byte {offset}: "
                                     f"QEMU={ref[offset]:02x}, AEMU={result[offset]:02x}")
    print(f"{len(requests) * len(tests)} SME state comparisons passed at {len(requests)} length requests")


if __name__ == "__main__":
    main()
