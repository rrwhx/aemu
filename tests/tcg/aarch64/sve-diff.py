#!/usr/bin/env python3
"""Compare Linux-user SVE register, flag and memory results at several VLs."""

import argparse
from pathlib import Path
import sys
import resource
import signal
import struct
import subprocess

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg

RECORD_SIZE = 576
LENGTHS = tuple(range(16, 257, 16))
PREDICATES = (
    bytes.fromhex("caf5de21ac08ec26519e43fdbe65d27ba1372b95f612e9847c9d638015ab34e2"),
    bytes.fromhex("22ad76263c81e6d15a91e43d23ca34fd61f4e8b5097bd2a625df4f7c13f9010d"),
)


def dup_bits(size, value, register):
    gp = "x20" if size == "d" else "w20"
    lines = [f"mov {gp}, #0"]
    for offset in range(0, value.bit_length(), 16):
        part = (value >> offset) & 0xffff
        if part:
            lines.append(f"movk {gp}, #{part}, lsl #{offset}")
    lines.append(f"dup z{register}.{size}, {gp}")
    return "\n".join(lines) + "\n"


def arithmetic_cases(size):
    bits = 8 << "bhsd".index(size)
    init = f"index z3.{size}, #-5, #3\nindex z1.{size}, #-1, #3\n"
    for op in ("asr", "lsr", "lsl"):
        for shift in (0 if op == "lsl" else 1, bits // 2, bits - (op == "lsl")):
            yield init + f"{op} z3.{size}, z3.{size}, #{shift}"
            yield init + f"{op} z3.{size}, p1/m, z3.{size}, #{shift}"
        yield init + f"{op} z3.{size}, p1/m, z3.{size}, z1.{size}"
        yield init + f"{op}r z3.{size}, p1/m, z3.{size}, z1.{size}"
        if size != "d":
            yield init + f"index z3.d, #3, #-1\n{op} z3.{size}, z1.{size}, z3.d"
            yield init + f"index z3.d, #1, #8\n{op} z3.{size}, p0/m, z3.{size}, z3.d"
    for op in ("asrd", "srshr", "urshr", "sqshl", "uqshl", "sqshlu"):
        for shift in (1, bits // 2, bits - (op.endswith("shl") or op == "sqshlu")):
            yield init + f"{op} z3.{size}, p1/m, z3.{size}, #{shift}"
    for op in ("cls", "clz", "cnt", "cnot", "not", "abs", "neg") + (() if size == "b" else ("fabs", "fneg")):
        yield init + f"{op} z3.{size}, p1/m, z1.{size}"
        yield init + f"{op} z3.{size}, p1/z, z3.{size}"
    for source in "bhw"[:"bhsd".index(size)]:
        for sign in "su":
            yield init + f"{sign}xt{source} z3.{size}, p1/m, z1.{size}"
            yield init + f"{sign}xt{source} z3.{size}, p1/z, z3.{size}"
    for op in ("mla", "mls", "mad", "msb"):
        yield init + f"{op} z3.{size}, p1/m, z1.{size}, z0.{size}"
    for op in ("smulh", "umulh"):
        yield init + f"{op} z3.{size}, p1/m, z3.{size}, z1.{size}"
    if size in "sd":
        for op in ("sdiv", "udiv", "sdivr", "udivr"):
            yield init + f"{op} z3.{size}, p1/m, z3.{size}, z1.{size}"
            yield init + f"dup z1.{size}, #0\n{op} z3.{size}, p0/m, z3.{size}, z1.{size}"
        yield dup_bits(size, 1 << (bits - 1), 3) + f"dup z1.{size}, #-1\nsdiv z3.{size}, p0/m, z3.{size}, z1.{size}"
    for op in ("add", "sub", "subr", "sqadd", "uqadd", "sqsub", "uqsub"):
        yield init + f"{op} z3.{size}, z3.{size}, #253"
        if size != "b":
            yield init + f"{op} z3.{size}, z3.{size}, #65280"
    for op in ("smax", "smin", "mul"):
        yield init + f"{op} z3.{size}, z3.{size}, #-103"
    for op in ("umax", "umin"):
        yield init + f"{op} z3.{size}, z3.{size}, #253"
    if size != "b":
        for op in ("mla", "mls"):
            yield init + f"{op} z3.{size}, z1.{size}, z3.{size}[{128 // bits - 1}]"
        scalar_suffix = "w" if size == "s" else size
        yield init + f"inc{scalar_suffix} z3.{size}, vl2, mul #4"
        yield init + f"dec{scalar_suffix} z3.{size}, all, mul #3"

def saturating_integer_cases(size):
    bits = 8 << "bhsd".index(size)
    sign = 1 << (bits - 1)
    mask = (1 << bits) - 1
    setup = f"index z3.{size}, #-5, #3\nindex z1.{size}, #-1, #3\n"
    setup += (f"index z2.{size}, #0, #1\nand z2.{size}, z2.{size}, #1\n"
              f"cmpne p2.{size}, p0/z, z2.{size}, #0\n")
    arithmetic = ("sqadd", "uqadd", "sqsub", "uqsub", "sqsubr", "uqsubr", "suqadd", "usqadd",
                  "shadd", "uhadd", "shsub", "uhsub", "shsubr", "uhsubr", "srhadd", "urhadd")
    shifts = ("srshl", "urshl", "sqshl", "uqshl", "sqrshl", "uqrshl")
    for pred in (0, 1, 2, 7):
        for op in (*arithmetic, "addp", "smaxp", "sminp", "umaxp", "uminp"):
            for m in (1, 3):
                yield setup + f"{op} z3.{size}, p{pred}/m, z3.{size}, z{m}.{size}"
        for op in ("sqabs", "sqneg"):
            for mode in ("m", "z"):
                yield setup + f"{op} z3.{size}, p{pred}/{mode}, z3.{size}"
                yield (setup + dup_bits(size, sign, 1)
                       + f"{op} z3.{size}, p{pred}/{mode}, z1.{size}")
        if size != "b":
            narrow = "bhs"["hsd".index(size)]
            for op in ("sadalp", "uadalp"):
                for n in (1, 3):
                    yield setup + f"{op} z3.{size}, p{pred}/m, z{n}.{narrow}"
    for op in arithmetic:
        for n, m in ((sign, sign), (sign - 1, sign - 1), (mask, 1), (1, mask), (sign, 1)):
            yield (dup_bits(size, n, 3) + dup_bits(size, m, 1)
                   + f"{op} z3.{size}, p0/m, z3.{size}, z1.{size}")
    for op in ("sclamp", "uclamp"):
        for n, m in ((0, 1), (1, 0), (1, 3), (3, 1)):
            yield setup + f"{op} z3.{size}, z{n}.{size}, z{m}.{size}"
    for op in (*shifts, *(op + "r" for op in shifts)):
        for shift in (-bits - 1, -bits, -bits + 1, -1, 0, 1, bits - 1, bits, bits + 1,
                      -sign, sign - 1):
            for value in (0, 1, sign - 1, sign, mask):
                n, m = (shift & mask, value) if op.endswith("r") else (value, shift & mask)
                yield (dup_bits(size, n, 3) + dup_bits(size, m, 1)
                       + f"{op} z3.{size}, p1/m, z3.{size}, z1.{size}")


def integer_dot_cases():
    for out, inp in (("s", "b"), ("s", "h"), ("d", "h")):
        prepare = (f"index z3.{out}, #-1, #7\nindex z0.{inp}, #-4, #7\n"
                   f"index z1.{inp}, #3, #-5\n")
        ops = ("sdot", "udot", "usdot", "sudot") if (out, inp) == ("s", "b") else ("sdot", "udot")
        for op in ops:
            for n, m in ((0, 1), (0, 3), (3, 1), (3, 3)):
                if op != "sudot":
                    yield prepare + f"{op} z3.{out}, z{n}.{inp}, z{m}.{inp}"
                for index in range(4 if out == "s" else 2):
                    yield prepare + f"{op} z3.{out}, z{n}.{inp}, z{m}.{inp}[{index}]"
            for raw in (0xff, 0x80, 0xff00, 0x8000, 0xffff):
                n = raw & (0xff if inp == "b" else 0xffff)
                op_suffix = "[0]" if op == "sudot" else ""
                yield (prepare + dup_bits(inp, n, 0) + dup_bits(inp, n, 1)
                       + f"{op} z3.{out}, z0.{inp}, z1.{inp}{op_suffix}")
    for op in ("smmla", "ummla", "usmmla"):
        prepare = "index z3.s, #3, #-5\nindex z0.b, #-7, #9\nindex z1.b, #5, #-11\n"
        for n, m in ((0, 1), (0, 3), (3, 1), (3, 3)):
            yield prepare + f"{op} z3.s, z{n}.b, z{m}.b"


def integer_complex_cases():
    aliases = ((0, 1), (0, 3), (3, 1), (3, 3))
    for size in "bhsd":
        bits = 8 << "bhsd".index(size)
        sign = 1 << (bits - 1)
        setup = (f"index z3.{size}, #-7, #5\nindex z0.{size}, #9, #-5\n"
                 f"index z1.{size}, #-3, #7\n")
        extrema = (dup_bits(size, sign, 0) + dup_bits(size, sign - 1, 1)
                   + f"zip1 z3.{size}, z0.{size}, z1.{size}\n"
                   + f"zip1 z1.{size}, z1.{size}, z0.{size}\n")
        for rot in (90, 270):
            for op in ("cadd", "sqcadd"):
                yield setup + f"{op} z3.{size}, z3.{size}, z1.{size}, #{rot}"
                yield extrema + f"{op} z3.{size}, z3.{size}, z1.{size}, #{rot}"
        for rot in (0, 90, 180, 270):
            for op in ("cmla", "sqrdcmlah"):
                for n, m in aliases:
                    yield setup + f"{op} z3.{size}, z{n}.{size}, z{m}.{size}, #{rot}"
                    if size in "hs":
                        for index in range(64 // bits):
                            yield setup + f"{op} z3.{size}, z{n}.{size}, z{m}.{size}[{index}], #{rot}"
                yield extrema + f"{op} z3.{size}, z0.{size}, z1.{size}, #{rot}"
    for out, inp, count in (("s", "b", 4), ("d", "h", 2)):
        setup = f"index z3.{out}, #3, #-5\nindex z0.{inp}, #-7, #9\nindex z1.{inp}, #5, #-11\n"
        for rot in (0, 90, 180, 270):
            for n, m in aliases:
                yield setup + f"cdot z3.{out}, z{n}.{inp}, z{m}.{inp}, #{rot}"
                for index in range(count):
                    yield setup + f"cdot z3.{out}, z{n}.{inp}, z{m}.{inp}[{index}], #{rot}"


def lookup_and_histogram_cases():
    for size in "bh":
        setup = (f"index z31.{size}, #3, #7\nindex z0.{size}, #-7, #5\n"
                 f"index z3.{size}, #5, #7\nindex z1.b, #9, #-5\n")
        for width, count in ((2, 4), (4, 2)):
            for index in range(count * (1 if size == "b" else 2)):
                for n, m in ((0, 1), (0, 3), (3, 1), (3, 3)):
                    insn = f"luti{width} z3.{size}, {{z{n}.{size}}}, z{m}[{index}]"
                    if (width, size) == (4, "h"):
                        insn = f"rdvl x20, #1\ncmp x20, #32\nb.lo 1f\n{insn}\n1:"
                    yield setup + insn
                if (width, size) == (4, "h"):
                    yield setup + f"luti4 z3.h, {{z31.h-z0.h}}, z1[{index}]"
                    yield setup + f"luti4 z3.h, {{z2.h-z3.h}}, z3[{index}]"
        setup = f"index z0.{size}, #0, #1\nindex z1.{size}, #2, #2\n"
        for op in ("match", "nmatch"):
            for pg in (0, 1, 3, 7):
                for m in (0, 1):
                    yield setup + f"{op} p3.{size}, p{pg}/z, z0.{size}, z{m}.{size}"
    for size in "sd":
        setup = (f"index z0.{size}, #0, #1\nand z0.{size}, z0.{size}, #3\n"
                 f"index z1.{size}, #1, #1\nand z1.{size}, z1.{size}, #3\n"
                 f"dup z3.{size}, #1\n")
        for pg in (0, 1, 2, 7):
            for n, m in ((0, 1), (0, 3), (3, 1), (3, 3)):
                yield setup + f"histcnt z3.{size}, p{pg}/z, z{n}.{size}, z{m}.{size}"
    for n, m in ((0, 1), (0, 3), (3, 1), (3, 3)):
        yield ("index z0.b, #0, #1\nindex z1.b, #1, #1\nlsr z1.b, z1.b, #1\n"
               f"index z3.b, #6, #1\nhistseg z3.b, z{n}.b, z{m}.b")
    for op in ("urecpe", "ursqrte"):
        for value in (0, 0x3fffffff, 0x40000000, 0x7fffffff, 0x80000000, 0xffffffff):
            for pg, mode in ((0, "m"), (1, "m"), (1, "z"), (7, "m"), (7, "z")):
                yield dup_bits("s", value, 3) + f"{op} z3.s, p{pg}/{mode}, z3.s"


def polynomial_cases():
    for out, inp in (("b", "b"), ("h", "b"), ("d", "s"), ("q", "d")):
        bits = 8 << "bhsd".index(inp)
        setup = (dup_bits(inp, (1 << bits) - 1, 3)
                 + f"index z0.{inp}, #-5, #7\nindex z1.{inp}, #3, #-5\n")
        for op in (("pmul",) if out == "b" else ("pmullb", "pmullt")):
            for n, m in ((0, 1), (0, 3), (3, 1), (3, 3)):
                yield setup + f"{op} z3.{out}, z{n}.{inp}, z{m}.{inp}"
    setup = ("index z0.d, #-5, #7\nindex z1.d, #3, #-5\n"
             "index z2.d, #1, #5\nindex z3.d, #7, #-3\n")
    for op in ("pmull", "pmlal"):
        for n, m in ((0, 1), (0, 3), (2, 1), (3, 2), (3, 3)):
            for result in ("", "\nmov z3.d, z2.d"):
                yield setup + f"{op} {{z2.q-z3.q}}, z{n}.d, z{m}.d" + result


def crypto_cases():
    setup = "index z3.b, #5, #7\n"
    for op in ("aesmc", "aesimc"):
        yield setup + f"{op} z3.b, z3.b"
    for m in (0, 1, 3):
        for op in ("aese", "aesd"):
            yield setup + f"{op} z3.b, z3.b, z{m}.b"
        yield setup + f"sm4e z3.s, z3.s, z{m}.s"
        for n in (0, 1, 3):
            yield setup + f"sm4ekey z3.s, z{n}.s, z{m}.s"
            yield setup + f"rax1 z3.d, z{n}.d, z{m}.d"
    setup += "index z2.b, #-5, #-7\n"
    for op in ("aese", "aesd", "aesemc", "aesdimc"):
        for count in (2, 4):
            base = 4 - count
            group = f"{{z{base}.b-z3.b}}"
            for key in (base, 3, 7):
                for index in range(4):
                    init = setup if key != 7 else setup + "index z7.b, #7, #3\n"
                    insn = f"{op} {group}, {group}, z{key}.q[{index}]"
                    yield init + insn
                    yield init + insn + f"\nmov z3.d, z{base}.d"


def widening_integer_cases():
    arithmetic = ("saddlb", "saddlt", "uaddlb", "uaddlt", "ssublb", "ssublt", "usublb", "usublt",
                  "sabdlb", "sabdlt", "uabdlb", "uabdlt", "saddlbt", "ssublbt", "ssubltb",
                  "sabalb", "sabalt", "uabalb", "uabalt")
    wide = ("saddwb", "saddwt", "uaddwb", "uaddwt", "ssubwb", "ssubwt", "usubwb", "usubwt")
    multiply = ("smullb", "smullt", "umullb", "umullt", "sqdmullb", "sqdmullt",
                "smlalb", "smlalt", "smlslb", "smlslt", "umlalb", "umlalt", "umlslb", "umlslt",
                "sqdmlalb", "sqdmlalt", "sqdmlslb", "sqdmlslt")
    for out, inp in zip("hsd", "bhs"):
        bits = 8 << "bhsd".index(inp)
        prepare = f"index z3.{out}, #-1, #7\nindex z0.{inp}, #-4, #7\nindex z1.{inp}, #3, #-5\n"
        for op in (*arithmetic, *multiply, "sqdmlalbt", "sqdmlslbt"):
            for n, m in ((0, 1), (0, 3), (3, 1), (3, 3)):
                yield prepare + f"{op} z3.{out}, z{n}.{inp}, z{m}.{inp}"
        for op in wide:
            yield prepare + f"{op} z3.{out}, z3.{out}, z1.{inp}"
            yield prepare + f"{op} z3.{out}, z0.{out}, z3.{inp}"
        for op in multiply:
            if out != "h":
                for index in range(128 // bits):
                    yield prepare + f"{op} z3.{out}, z0.{inp}, z3.{inp}[{index}]"
        edges = (0, 1, (1 << (bits - 1)) - 1, 1 << (bits - 1), (1 << bits) - 1)
        for op in ("sqdmullb", "sqdmlalb", "sqdmlslb", "sqdmlalbt", "sqdmlslbt"):
            for n, m in ((edges[3], edges[3]), (edges[2], edges[3]), (edges[3], edges[2])):
                for acc in (0, (1 << (2 * bits)) - 1, 1 << (2 * bits - 1), (1 << (2 * bits - 1)) - 1):
                    yield (dup_bits(out, acc, 3) + dup_bits(inp, n, 0) + dup_bits(inp, m, 1)
                           + f"{op} z3.{out}, z0.{inp}, z1.{inp}")


def integer_high_multiply_cases(size):
    bits = 8 << "bhsd".index(size)
    sign = 1 << (bits - 1)
    prepare = f"index z3.{size}, #-1, #7\nindex z0.{size}, #-4, #7\nindex z1.{size}, #3, #-5\n"
    for op in ("sqdmulh", "sqrdmulh", "sqrdmlah", "sqrdmlsh"):
        for n, m in ((0, 1), (0, 3), (3, 1), (3, 3)):
            yield prepare + f"{op} z3.{size}, z{n}.{size}, z{m}.{size}"
        if size != "b":
            for index in range(128 // bits):
                yield prepare + f"{op} z3.{size}, z0.{size}, z3.{size}[{index}]"
        for n, m in ((sign, sign), (sign, sign - 1), (sign - 1, sign - 1), (sign >> 1, 1)):
            for acc in (0, sign, sign - 1, 2 * sign - 1):
                yield (dup_bits(size, acc, 3) + dup_bits(size, n, 0) + dup_bits(size, m, 1)
                       + f"{op} z3.{size}, z0.{size}, z1.{size}")

def integer_bit_and_multiply_cases(size):
    bits = 8 << "bhsd".index(size)
    prep = f"index z3.{size}, #3, #5\nindex z0.{size}, #-7, #9\nindex z1.{size}, #5, #-11\n"
    for op in ("mul", "smulh", "umulh", "saba", "uaba", "eorbt", "eortb", "bext", "bdep", "bgrp"):
        for n, m in ((0, 1), (0, 3), (3, 1), (3, 3)):
            yield prep + f"{op} z3.{size}, z{n}.{size}, z{m}.{size}"
    for mask in (0, (1 << bits) - 1, 1 << (bits - 1), 0x5555555555555555 & ((1 << bits) - 1)):
        for op in ("bext", "bdep", "bgrp"):
            yield prep + dup_bits(size, mask, 1) + f"{op} z3.{size}, z3.{size}, z1.{size}"
    if size != "b":
        for index in range(128 // bits):
            yield prep + f"mul z3.{size}, z0.{size}, z3.{size}[{index}]"
    if size == "d":
        for op in ("eor3", "bcax", "bsl", "bsl1n", "bsl2n", "nbsl"):
            for n, m in ((0, 1), (0, 3), (3, 1), (3, 3)):
                yield prep + f"{op} z3.d, z3.d, z{n}.d, z{m}.d"

def narrowing_integer_cases():
    for narrow, wide in zip("bhs", "hsd"):
        bits = 8 << "bhsd".index(narrow)
        mask = (1 << (2 * bits)) - 1
        prepare = f"index z3.{wide}, #3, #5\nindex z0.{wide}, #-7, #9\nindex z1.{wide}, #5, #-11\n"
        for top in ("b", "t"):
            for op in ("shrn", "rshrn", "sqshrn", "sqrshrn", "uqshrn", "uqrshrn", "sqshrun", "sqrshrun"):
                for shift in (1, bits // 2, bits - 1, bits):
                    for n in (1, 3):
                        yield prepare + f"{op}{top} z3.{narrow}, z{n}.{wide}, #{shift}"
                    # Values just below and above a rounding boundary and both extrema.
                    for raw in ((1 << (shift - 1)) - 1, 1 << (shift - 1),
                                (1 << (2 * bits - 1)) - 1, 1 << (2 * bits - 1), mask):
                        yield (prepare + dup_bits(wide, raw, 1)
                               + f"{op}{top} z3.{narrow}, z1.{wide}, #{shift}")
            for op in ("sqxtn", "uqxtn", "sqxtun"):
                for raw in (0, 1, (1 << (bits - 1)) - 1, 1 << (bits - 1), 1 << bits,
                            (1 << (2 * bits - 1)) - 1, 1 << (2 * bits - 1), mask):
                    yield (prepare + dup_bits(wide, raw, 3)
                           + f"{op}{top} z3.{narrow}, z3.{wide}")
            for op in ("addhn", "raddhn", "subhn", "rsubhn"):
                for n, m in ((0, 1), (3, 1), (0, 3), (3, 3)):
                    yield prepare + f"{op}{top} z3.{narrow}, z{n}.{wide}, z{m}.{wide}"
                yield (prepare + dup_bits(wide, mask - (1 << (bits - 1)) + 1, 0)
                       + dup_bits(wide, mask, 1) + f"{op}{top} z3.{narrow}, z0.{wide}, z1.{wide}")

    cases = (("sqcvtn", "sqrshrn"), ("uqcvtn", "uqrshrn"), ("sqcvtun", "sqrshrun"))
    for cvt, rounded in cases:
        for rd, rn in ((3, 0), (3, 2), (2, 2), (3, 30)):
            prepare = (f"index z{rn}.s, #3, #-7\nindex z{rn + 1}.s, #-7, #5\n"
                       f"lsl z{rn}.s, z{rn}.s, #16\nlsl z{rn + 1}.s, z{rn + 1}.s, #18\n")
            registers = f"{{z{rn}.s-z{rn + 1}.s}}"
            yield prepare + f"{cvt} z{rd}.h, {registers}\nmov z3.d, z{rd}.d"
            for shift in (1, 8, 15, 16):
                yield prepare + f"{rounded} z{rd}.h, {registers}, #{shift}\nmov z3.d, z{rd}.d"


def shift_accumulate_cases():
    for size in "bhsd":
        bits = 8 << "bhsd".index(size)
        setup = f"index z3.{size}, #-4, #5\nindex z1.{size}, #-5, #9\n"
        for op in ("ssra", "usra", "srsra", "ursra", "sri", "sli"):
            amounts = (0, 1, bits - 1) if op == "sli" else (1, bits // 2, bits - 1, bits)
            for amount in amounts:
                for n in (1, 3):
                    yield setup + f"{op} z3.{size}, z{n}.{size}, #{amount}"
                for raw in ((1 << bits) - 1, 1 << (bits - 1), 1 << (bits - 2)):
                    yield setup + dup_bits(size, raw, 1) + f"{op} z3.{size}, z1.{size}, #{amount}"
        for amount in (1, bits // 2, bits - 1, bits):
            yield setup + f"xar z3.{size}, z3.{size}, z1.{size}, #{amount}"
        if size != "d":
            wide = "hsd"["bhs".index(size)]
            for op in ("sshllb", "sshllt", "ushllb", "ushllt"):
                for shift in (0, 1, bits // 2, bits - 1):
                    for n in (1, 3):
                        yield setup + f"{op} z3.{wide}, z{n}.{size}, #{shift}"


def carry_long_cases():
    for size in "sd":
        bits = 8 << "bhsd".index(size)
        mask = (1 << bits) - 1
        prepare = f"index z3.{size}, #-1, #3\nindex z0.{size}, #-4, #7\nindex z1.{size}, #3, #-5\n"
        for op in ("adclb", "adclt", "sbclb", "sbclt"):
            for n, m in ((0, 1), (3, 1), (0, 3), (3, 3)):
                yield prepare + f"{op} z3.{size}, z{n}.{size}, z{m}.{size}"
            for value, addend in ((mask, 0), (mask, mask), (0, 0), (0, 1), (1, 1), (1 << (bits - 1), 1)):
                for carry in (mask - 1, mask):
                    yield (dup_bits(size, value, 3) + dup_bits(size, addend, 0) + dup_bits(size, carry, 1)
                           + f"{op} z3.{size}, z0.{size}, z1.{size}")


def quadword_integer_cases():
    for size, lanes in zip("bhsd", (16, 8, 4, 2)):
        prepare = (f"index z1.{size}, #-4, #7\nindex z3.{size}, #3, #-5\n"
                   f"index z2.{size}, #0, #1\nand z2.{size}, z2.{size}, #1\n"
                   f"cmpne p2.{size}, p0/z, z2.{size}, #0\n")
        for op in ("addqv", "smaxqv", "umaxqv", "sminqv", "uminqv", "orqv", "eorqv", "andqv"):
            for pg in (0, 1, 2, 7):
                for n in (1, 3):
                    yield prepare + f"{op} v3.{lanes}{size}, p{pg}, z{n}.{size}"

def predicate_transfer_cases():
    for esz, size in enumerate("bhsd"):
        prep = (f"index z2.{size}, #0, #1\nand z2.{size}, z2.{size}, #3\n"
                f"cmpeq p2.{size}, p0/z, z2.{size}, #3\n")
        for op in ("firstp", "lastp"):
            for guard, pred in ((0, 2), (1, 2), (7, 2), (2, 7), (2, 2)):
                yield prep + f"{op} x3, p{guard}, p{pred}.{size}"
        for reg in (12, 13, 14, 15):
            for idx in (0, (16 >> esz) - 1):
                for value in (0, 1, -1, 17):
                    yield (prep + f"mov x{reg}, #{value}\n"
                           + f"psel p3, p0, p2.{size}[w{reg}, #{idx}]")
        yield (prep + "rdvl x12, #1\nlsl x12, x12, #34\n"
               + f"psel p3, p3, p2.{size}[w12, #1]")
        for index in range(1 << esz):
            vec = "" if not esz else f"[{index}]"
            yield prep + f"pmov p3.{size}, z1{vec}"
            yield prep + f"pmov z3{vec}, p2.{size}"


def predicate_counter_cases():
    for src_esz, shape in enumerate("bhsd"):
        for dst in "bhsd":
            yield f"ptrue pn8.{shape}\ncntp x3, pn8.{dst}, vlx2"
            yield f"ptrue pn8.{shape}\ncntp x3, pn8.{dst}, vlx4"
            for part in range(4):
                yield f"ptrue pn8.{shape}\npext p3.{dst}, pn8[{part}]"
            for raw in (0, 0x8000, 7, 28, 0x8102, 0x3fff, 0xbffc):
                prep = dup_bits("h", raw, 0) + "pmov p8.b, z0\n"
                yield prep + f"cntp x3, pn8.{dst}, vlx2"
                yield prep + f"pext p3.{dst}, pn8[1]"

        for op in ("whilelt", "whilele", "whilelo", "whilels",
                   "whilegt", "whilege", "whilehi", "whilehs"):
            for vlx in (2, 4):
                for offset in (-1, 0, 1):
                    prep = ("rdvl x11, #1\n" + f"lsr x11, x11, #{src_esz}\n"
                            + f"add x11, x11, #{offset}\nmov x10, #0\n")
                    greater = op in ("whilegt", "whilege", "whilehi", "whilehs")
                    regs = "x11, x10" if greater else "x10, x11"
                    tests = prep + f"{op} pn9.{shape}, {regs}, vlx{vlx}\n"
                    yield tests + f"cntp x3, pn9.{shape}, vlx{vlx}\nmov p3.b, p9.b"
                    for part in range(2):
                        yield tests + f"pext {{p2.{shape}-p3.{shape}}}, pn9[{part}]"
                    if vlx == 2:
                        pair = prep + f"{op} {{p2.{shape}-p3.{shape}}}, {regs}"
                        yield pair
                        yield pair + "\nmov p3.b, p2.b"
            for a, b in ((0, 0), (5, 0), (0, -1), (-1, 0), (0, 1)):
                inputs = f"mov x10, #{a}\nmov x11, #{b}\n"
                yield (inputs + f"{op} pn8.{shape}, x10, x11, vlx4\n"
                       f"cntp x3, pn8.{shape}, vlx4\npext p3.{shape}, pn8[3]")


def conversion_cases():
    for src, dst in ("hh", "sh", "dh", "ss", "sd", "ds", "dd"):
        shape = "hsd"[max("hsd".index(src), "hsd".index(dst))]
        for signed in ("s", "u"):
            for pred in ("p1/m", "p1/z"):
                op = f"{signed}cvtf"
                yield f"index z1.{shape}, #-7, #3\n{op} z3.{dst}, {pred}, z1.{src}"
                yield f"index z3.{shape}, #-7, #3\n{op} z3.{dst}, {pred}, z3.{src}"
                op = f"fcvtz{signed}"
                yield f"fdup z1.{dst}, #-1.5\n{op} z3.{src}, {pred}, z1.{dst}"
                nan = {"h": 0x7e11, "s": 0x7fc00011, "d": 0x7ff8000000000011}[dst]
                yield dup_bits(dst, nan, 1) + f"{op} z3.{src}, {pred}, z1.{dst}"


def fp_environment(fpcr):
    return f"mov x20, #{fpcr & 0xffff}\nmovk x20, #{fpcr >> 16}, lsl #16\nmsr fpcr, x20\n"

def fp8_environment(fpmr):
    return ("mov x20, #0\n" + "".join(
        f"movk x20, #{(fpmr >> shift) & 0xffff}, lsl #{shift}\n" for shift in (0, 16, 32)
    ) + "msr fpmr, x20\n")


FP_EDGE = {
    "h": (0, 0x8000, 1, 0x03ff, 0x0600, 0x3800, 0x7bff, 0xfc00, 0xfe04, 0x7c03),
    "s": (0, 0x80000000, 1, 0x007fffff, 0x33000000, 0x3f808001,
          0x7f7fffff, 0xff800000, 0xffc03401, 0x7f803401),
    "d": (0, 0x8000000000000000, 1, 0x000fffffffffffff, 0x3690000000000000,
          0x3ff0000010000001, 0x7fefffffffffffff, 0xfff0000000000000,
          0xfff8000800000401, 0x7ff0000800000401),
}

def quadword_reduction_cases():
    for size, arrangement, fmt in (("h", "8h", "<8e"), ("s", "4s", "<4f"),
                                   ("d", "2d", "<2d")):
        for op in ("faddqv", "fminqv", "fmaxqv", "fminnmqv", "fmaxnmqv"):
            step = -1 if "min" in op else 1
            assembly = (f"index z3.{size}, #{step}, #{step}\n"
                        f"scvtf z3.{size}, p0/m, z3.{size}\n"
                        f"{op} v3.{arrangement}, p0, z3.{size}")
            yield assembly, (op, fmt, step)


def expected_quadword_reduction(op, fmt, step, segments):
    lanes = int(fmt[1])
    if op == "faddqv":
        values = [segments * (i + 1) + lanes * segments * (segments - 1) // 2
                  for i in range(lanes)]
    else:
        values = [step * (i + 1 + (segments - 1) * lanes)
                  for i in range(lanes)]
    return struct.pack(fmt, *values)


def predicate_uzp_cases():
    for esz, size in enumerate("bhsd"):
        for part in (0, 1):
            for n, m in ((1, 2), (3, 2), (1, 3)):
                asm = (f"adr x20, predicate_inputs\nldr p{n}, [x20]\n"
                       f"add x20, x20, #32\nldr p{m}, [x20]\n"
                       f"uzp{part + 1} p3.{size}, p{n}.{size}, p{m}.{size}")
                yield asm, (1 << esz, part)


def expected_predicate_uzp(width, part, vl):
    mask = (1 << width) - 1
    out = 0
    dst = 0
    for predicate in PREDICATES:
        value = int.from_bytes(predicate, "little")
        for lane in range(part, vl // width, 2):
            out |= ((value >> (lane * width)) & mask) << dst
            dst += width
    return out.to_bytes(32, "little")


def fp_complex_and_math_cases():
    for size, arrangement in (("h", "8h"), ("s", "4s"), ("d", "2d")):
        # Use distinct adjacent lanes and distinct 128-bit segments.
        setup = (f"index z1.{size}, #-7, #3\nscvtf z1.{size}, p0/m, z1.{size}\n"
                 f"index z0.{size}, #11, #-2\nscvtf z0.{size}, p0/m, z0.{size}\n"
                 f"fdup z3.{size}, #1.25\n")
        odd_lanes = f"index z2.{size}, #0, #1\nand z2.{size}, z2.{size}, #1\ncmpne p2.{size}, p0/z, z2.{size}, #0\n"
        for pred in ("p0", "p1", "p2", "p7"):
            for rot in (90, 270):
                for m in (1, 3):
                    yield setup + odd_lanes + f"fcadd z3.{size}, {pred}/m, z3.{size}, z{m}.{size}, #{rot}"
            for rot in (0, 90, 180, 270):
                for n, m in ((0, 1), (3, 1), (0, 3), (3, 3)):
                    yield setup + odd_lanes + f"fcmla z3.{size}, {pred}/m, z{n}.{size}, z{m}.{size}, #{rot}"
                for fpcr in (0, (1 << 25) | (1 << 24) | (1 << 19)):
                    yield (setup + odd_lanes + fp_environment(fpcr) + dup_bits(size, FP_EDGE[size][-1], 1)
                           + f"fcmla z3.{size}, {pred}/m, z0.{size}, z1.{size}, #{rot}")
            for op in ("faddp", "fminp", "fmaxp", "fminnmp", "fmaxnmp"):
                for m in (1, 3):
                    yield setup + odd_lanes + f"{op} z3.{size}, {pred}/m, z3.{size}, z{m}.{size}"
                yield (setup + odd_lanes + dup_bits(size, FP_EDGE[size][-1], 1)
                       + f"{op} z3.{size}, {pred}/m, z3.{size}, z1.{size}")
        for op in ("faddqv", "fminqv", "fmaxqv", "fminnmqv", "fmaxnmqv"):
            for pred in ("p1", "p7"):
                for n in (1, 3):
                    yield setup + f"{op} v3.{arrangement}, {pred}, z{n}.{size}"
        if size != "d":
            for rot in (0, 90, 180, 270):
                for index in range(4 if size == "h" else 2):
                    for n, m in ((0, 1), (3, 3)):
                        yield setup + f"fcmla z3.{size}, z{n}.{size}, z{m}.{size}[{index}], #{rot}"
        for n, m in ((0, 1), (1, 0), (0, 3), (3, 1)):
            yield setup + f"fclamp z3.{size}, z{n}.{size}, z{m}.{size}"
        for raw in FP_EDGE[size]:
            yield (setup + dup_bits(size, raw, 3) + dup_bits(size, FP_EDGE[size][-2], 1)
                   + f"fclamp z3.{size}, z1.{size}, z0.{size}")
        exp_bits, index_bits = {"h": (5, 5), "s": (8, 6), "d": (11, 6)}[size]
        # The upper bits are ignored. An exponent of all ones still uses the table.
        for exp in (0, 1 << (exp_bits - 1), (1 << exp_bits) - 1):
            for index in range(1 << index_bits):
                high_bit = 1 << ((8 << "bhsd".index(size)) - 1)
                raw = high_bit | exp << index_bits | index
                yield dup_bits(size, raw, 3) + f"fexpa z3.{size}, z3.{size}"
        for raw in (FP_EDGE[size][-1], FP_EDGE[size][1]):
            yield (dup_bits(size, raw, 3) + f"index z1.{size}, #12, #1\n"
                   + f"ftssel z3.{size}, z3.{size}, z1.{size}")
        for imm in range(8):
            for raw in FP_EDGE[size]:
                yield setup + dup_bits(size, raw, 1) + f"ftmad z3.{size}, z3.{size}, z1.{size}, #{imm}"
            yield setup + f"ftmad z3.{size}, z3.{size}, z3.{size}, #{imm}"

    # BFCLAMP z3.h, z0.h, z1.h (FEAT_SVE_B16B16).
    for raw in (0, 0x8000, 1, 0x4000, 0x7f81, 0xffc3):
        yield (dup_bits("h", raw, 3) + dup_bits("h", 0x3f80, 0) + dup_bits("h", 0x4040, 1)
               + ".inst 0x64212403")

def bfloat_arithmetic_cases():
    values = (0, 0x8000, 0x0001, 0x807f, 0x3f7f, 0x3f80, 0x3f81, 0x7f7f,
              0x7f80, 0xff80, 0xffc2, 0x7f83)
    for fpcr in (0, 1 << 19, 1 << 24, 1 << 25, 1 << 22, 2 << 22, 3 << 22):
        setup = fp_environment(fpcr) + dup_bits("h", 0x3f81, 0) + dup_bits("h", 0xbf7f, 3)
        for raw in values:
            inputs = setup + dup_bits("h", raw, 1)
            for op in ("bfadd", "bfsub", "bfmul"):
                yield inputs + f"{op} z3.h, z3.h, z1.h"
            for op in ("bfadd", "bfsub", "bfmul", "bfmax", "bfmin", "bfmaxnm", "bfminnm"):
                yield inputs + f"{op} z3.h, p0/m, z3.h, z1.h"
            for op in ("bfmla", "bfmls"):
                for pg in (0, 1, 7):
                    yield inputs + f"{op} z3.h, p{pg}/m, z0.h, z1.h"
        for raw in (0, 1, 0x7fff, 0x8000, 0xff7f, 0xffff):
            yield setup + dup_bits("h", raw, 1) + "bfscale z3.h, p1/m, z3.h, z1.h"

    inputs = "index z3.h, #0, #1\nadd z3.h, z3.h, #16128\n" + dup_bits("h", 0x3f81, 0)
    for op in ("bfmla", "bfmls", "bfmul"):
        for index in range(8):
            yield inputs + f"{op} z3.h, z0.h, z3.h[{index}]"
    for op in ("bfadd", "bfsub", "bfmul", "bfmax", "bfmin", "bfmaxnm", "bfminnm", "bfscale"):
        yield inputs + f"{op} z3.h, p1/m, z3.h, z3.h"

    for size in "hsd":
        for op in ("famax", "famin"):
            for n, m in zip(FP_EDGE[size], reversed(FP_EDGE[size])):
                setup = fp_environment((1 << 24) | (1 << 19))
                for pg in (0, 1, 7):
                    yield (setup + dup_bits(size, n, 3) + dup_bits(size, m, 1)
                           + f"{op} z3.{size}, p{pg}/m, z3.{size}, z1.{size}")
            n, m = FP_EDGE[size][-2:]
            for first, second in ((n, m), (m, n), (n, n), (m, m)):
                yield (fp_environment(1 << 25) + dup_bits(size, first, 3) + dup_bits(size, second, 1)
                       + f"{op} z3.{size}, p0/m, z3.{size}, z1.{size}")


def fp8_conversion_cases():
    for prefix in ("f", "bf"):
        for source, top in ((1, ""), (1, "lt"), (2, ""), (2, "lt")):
            op = f"{prefix}{source}cvt{top}"
            for fmt in (0, 1, 7):
                for scale in (0, 5, 17, 63):
                    fpmr = (fmt | ((fmt ^ 1) << 3)) if source == 1 else ((fmt << 3) | (fmt ^ 1))
                    fpmr |= scale << (16 if source == 1 else 32)
                    setup = fp8_environment(fpmr) + "index z3.b, #12, #3\n"
                    yield setup + f"{op} z3.h, z3.b"
                    yield setup + "index z1.b, #-10, #7\n" + f"{op} z3.h, z1.b"

    sources = (("fcvtn", "h", FP_EDGE["h"]), ("bfcvtn", "h", (1, 0x807f, 0x3f81, 0x7f7f,
                                                           0x7f80, 0xff80, 0x7fc1, 0xff83)),
               ("fcvtnb", "s", FP_EDGE["s"]), ("fcvtnt", "s", FP_EDGE["s"]))
    for op, size, values in sources:
        for fmt in (0, 1, 7):
            for scale in (0, 3, 0xff, 0x80, 0x10):
                for saturate in (0, 1):
                    setup = fp8_environment((fmt << 6) | (scale << 24) | (saturate << 15))
                    setup += fp_environment((1 << 24) | (1 << 19) | (2 << 22))
                    for n, m in zip(values, reversed(values)):
                        yield (setup + dup_bits(size, n, 0) + dup_bits(size, m, 1)
                               + f"{op} z3.b, {{z0.{size}-z1.{size}}}")
        for rd in (2, 3):
            yield (fp8_environment(1 << 6) + f"index z2.{size}, #0, #3\n"
                   + f"index z3.{size}, #12, #-9\n{op} z{rd}.b, {{z2.{size}-z3.{size}}}\n"
                   + f"mov z3.d, z{rd}.d")


def fp8_multiply_cases():
    for size, mac in (("h", ("fmlalb", "fmlalt")),
                      ("s", ("fmlallbb", "fmlallbt", "fmlalltb", "fmlalltt"))):
        for formats in (0, 1, 8, 9, 7):
            for scale in (0, 4, 15, 127):
                for osm in (0, 1):
                    fpmr = formats | (scale << 16) | (osm << 14)
                    setup = (fp8_environment(fpmr) + "mov x20, #0x12\nmsr fpsr, x20\n"
                             "index z0.b, #-7, #5\nindex z1.b, #9, #3\n"
                             f"fdup z3.{size}, #0.5\n")
                    for op in (*mac, "fdot"):
                        for n, m in ((0, 1), (0, 3), (3, 1)):
                            yield setup + f"{op} z3.{size}, z{n}.b, z{m}.b"
                    for n, m in ((0, 1), (0, 3), (3, 1), (3, 3)):
                        # FMMLA z3.{h,s}, zN.b, zM.b. Assemble the FP8 encoding directly.
                        word = 0x6420e003 | ((size == "h") << 22) | (m << 16) | (n << 5)
                        yield setup + f".inst 0x{word:08x}"
        inputs = fp8_environment(1 << 3) + "index z0.b, #0, #2\nindex z3.b, #5, #3\n"
        for op in mac:
            for index in range(16):
                yield inputs + f"{op} z3.{size}, z0.b, z3.b[{index}]"
        for index in range(8 if size == "h" else 4):
            yield inputs + f"fdot z3.{size}, z0.b, z3.b[{index}]"


def half_dot_cases():
    pairs = (0, 0x80008000, 0x000103ff, 0x80010001, 0x3c003801, 0x7bff0400,
             0xfc007c00, 0xfe057e03, 0xfe057c05, 0x7c037c01)
    for fpcr in (0, 1 << 19, 1 << 24, 1 << 25, 1 << 22, 2 << 22, 3 << 22):
        for n in pairs:
            for m in pairs:
                inputs = (fp_environment(fpcr) + dup_bits("s", n, 0) + dup_bits("s", m, 1)
                          + "fdup z3.s, #1.25\n")
                yield inputs + "fdot z3.s, z0.h, z1.h"
    inputs = "index z0.h, #0, #1\nadd z0.h, z0.h, #15360\n"
    inputs += "index z3.h, #7, #4\nadd z3.h, z3.h, #15360\n"
    for index in range(4):
        yield inputs + f"fdot z3.s, z0.h, z3.h[{index}]"
    yield inputs + "fdot z3.s, z3.h, z3.h"


def fp_precision_cases():
    for op, src, dst in (("fcvt", "h", "s"), ("fcvt", "h", "d"), ("fcvt", "s", "h"),
                         ("fcvt", "s", "d"), ("fcvt", "d", "h"), ("fcvt", "d", "s"),
                         ("fcvtnt", "s", "h"), ("fcvtnt", "d", "s"),
                         ("fcvtlt", "h", "s"), ("fcvtlt", "s", "d"),
                         ("fcvtx", "d", "s"), ("fcvtxnt", "d", "s"),
                         ("bfcvt", "s", "h"), ("bfcvtnt", "s", "h")):
        shape = "hsd"[max("hsd".index(src), "hsd".index(dst))]
        for pred in ("p1/m", "p1/z", "p7/m", "p7/z"):
            yield f"fdup z1.{shape}, #-1.5\n{op} z3.{dst}, {pred}, z1.{src}"
            yield (f"fdup z3.{src}, #2.0\nfdup z1.{src}, #3.0\n"
                   f"zip1 z3.{src}, z3.{src}, z1.{src}\n{op} z3.{dst}, {pred}, z3.{src}")
        for raw in FP_EDGE[src]:
            for fpcr in (0, (1 << 24) | (1 << 19), 1 << 25, 1 << 26):
                yield (fp_environment(fpcr) + dup_bits(src, raw, 1) +
                       f"{op} z3.{dst}, p0/m, z1.{src}")
        for mode in range(4):
            raw = FP_EDGE[src][5]
            yield (fp_environment(mode << 22) + dup_bits(src, raw, 1) +
                   f"{op} z3.{dst}, p1/z, z1.{src}\nmrs x3, fpcr")


def fp_unary_cases():
    for size in "hsd":
        for op in ("frintn", "frintp", "frintm", "frintz", "frinta", "frintx", "frinti",
                   "fsqrt", "frecpx", "flogb"):
            for pred in ("p1/m", "p1/z", "p7/m", "p7/z"):
                yield f"fdup z3.{size}, #-1.5\n{op} z3.{size}, {pred}, z3.{size}"
            for mode in range(4):
                yield (fp_environment(mode << 22) +
                       f"fdup z1.{size}, #-1.5\n{op} z3.{size}, p0/m, z1.{size}\nmrs x3, fpcr")
            for raw in FP_EDGE[size]:
                for fpcr in (0, (1 << 24) | (1 << 19)):
                    yield (fp_environment(fpcr) + dup_bits(size, raw, 1) +
                           f"{op} z3.{size}, p0/z, z1.{size}")
        for op in ("frecpe", "frsqrte"):
            for raw in FP_EDGE[size]:
                for fpcr in (0, (1 << 24) | (1 << 19), 1 << 25):
                    yield fp_environment(fpcr) + dup_bits(size, raw, 3) + f"{op} z3.{size}, z3.{size}"
        if size != "h":
            edge32 = (0x4effffff, 0x4f000000, 0xcf000000) if size == "s" else (
                0x41dfffffffe00000, 0x41e0000000000000, 0xc1e0000000000000
            )
            edge64 = (0x5effffff, 0x5f000000, 0xdf000000) if size == "s" else (
                0x43dfffffffffffff, 0x43e0000000000000, 0xc3e0000000000000
            )
            for width, edges in ((32, edge32), (64, edge64)):
                for suffix in "xz":
                    op = f"frint{width}{suffix}"
                    for raw in (*edges, *FP_EDGE[size][-3:]):
                        yield dup_bits(size, raw, 3) + f"{op} z3.{size}, p1/m, z3.{size}"
                        yield dup_bits(size, raw, 1) + f"{op} z3.{size}, p0/z, z1.{size}"
                    for mode in range(4):
                        yield (fp_environment(mode << 22) +
                               f"fdup z1.{size}, #-1.5\n{op} z3.{size}, p0/z, z1.{size}")


def fp_binary_cases():
    for size in "hsd":
        setup = f"fdup z3.{size}, #1.5\nfdup z1.{size}, #-2.0\n"
        for op in ("fabd", "fmulx", "fsubr", "fdivr", "fscale"):
            for pg in (0, 1, 7):
                yield setup + f"{op} z3.{size}, p{pg}/m, z3.{size}, z1.{size}"
        for scale in (-3, 0, 5, 120):
            yield setup + f"dup z1.{size}, #{scale}\nfscale z3.{size}, p1/m, z3.{size}, z1.{size}"
        for op in ("fabd", "fmulx", "frecps", "frsqrts", "ftsmul"):
            instruction = (f"{op} z3.{size}, p1/m, z3.{size}, z1.{size}" if op in ("fabd", "fmulx") else
                           f"{op} z3.{size}, z3.{size}, z1.{size}")
            yield setup + instruction
            for raw in FP_EDGE[size]:
                for n, m in ((0, raw), (raw, 0), (raw, 1)):
                    yield dup_bits(size, n, 3) + dup_bits(size, m, 1) + instruction
        for op in ("frecps", "frsqrts", "ftsmul"):
            yield setup + f"{op} z3.{size}, z3.{size}, z3.{size}"
        for index in (0, (128 // (16 << "hsd".index(size))) - 1):
            yield (setup + f"fdup z0.{size}, #-3.0\nzip1 z3.{size}, z3.{size}, z0.{size}\n"
                   f"fmul z3.{size}, z3.{size}, z3.{size}[{index}]")


def fp_mac_cases():
    for prefix, low, high in (("f", 0xbd00, 0x4100), ("bf", 0xbfa0, 0x4020)):
        setup = (dup_bits("h", low, 0) + dup_bits("h", high, 1) +
                 "zip1 z3.h, z0.h, z1.h\nzip1 z1.h, z1.h, z0.h\n")
        for op in ("mlalb", "mlalt", "mlslb", "mlslt"):
            mnemonic = prefix + op
            yield setup + f"{mnemonic} z3.s, z3.h, z1.h"
            yield setup + f"{mnemonic} z3.s, z1.h, z3.h"
            for index in (0, 1, 5, 7):
                yield setup + f"{mnemonic} z3.s, z1.h, z3.h[{index}]"
            for raw in (1, 0x7c03 if prefix == "f" else 0x7f81):
                value = dup_bits("h", raw, 0) + dup_bits("h", high, 1)
                for fpcr in (0, (1 << 24) | (1 << 19), 1 << 25):
                    yield fp_environment(fpcr) + value + f"{mnemonic} z3.s, z0.h, z1.h"
    for fpcr in (0, 1 << 13, (1 << 13) | (1 << 24), (1 << 13) | (1 << 22)):
        for value in (0x3f00bfa0, 0x7f81bfa0, 0x00014080):
            setup = (fp_environment(fpcr) + dup_bits("s", value, 3) +
                     dup_bits("s", 0xbf804020, 1) + "mov x20, #31\nmsr fpsr, x20\n")
            yield setup + "bfdot z3.s, z3.h, z1.h"
            for index in (0, 1, 2, 3):
                yield setup + f"bfdot z3.s, z1.h, z3.h[{index}]"
            yield setup + "bfmmla z3.s, z3.h, z1.h"
    for size in "sd":
        begin = "cmp x21, #32\nb.lo 1f\n" if size == "d" else ""
        end = "\n1: msr nzcv, xzr" if size == "d" else ""
        setup = (f"index z1.{size}, #-3, #2\nscvtf z1.{size}, p0/m, z1.{size}\n"
                 f"index z3.{size}, #6, #-1\nscvtf z3.{size}, p0/m, z3.{size}\n")
        for n, m in ((1, 3), (3, 1), (3, 3)):
            yield begin + setup + f"fmmla z3.{size}, z{n}.{size}, z{m}.{size}" + end
        for a in FP_EDGE[size][-3:]:
            yield begin + setup + dup_bits(size, a, 3) + f"fmmla z3.{size}, z3.{size}, z1.{size}" + end


def indexed_memory_cases():
    for size, gp, widths in (("s", "w", "bhw"), ("d", "x", "bhwd")):
        vector = f"z1.{size}"
        init = f"index {vector}, #0, #1\n"
        for shift, mem in enumerate(widths):
            offsets = [f"{vector}, uxtw", f"{vector}, sxtw"]
            if size == "d":
                offsets.append(vector)
            for offset in offsets:
                yield init + f"ld1{mem} {{z3.{size}}}, p0/z, [x9, {offset}]"
                yield init + f"st1{mem} {{z0.{size}}}, p0, [x10, {offset}]"
                if shift:
                    scaled = f"{offset}{', lsl' if offset == vector else ''} #{shift}"
                    yield init + f"ldff1{mem} {{z3.{size}}}, p0/z, [x9, {scaled}]\nrdffr p3.b"
                    yield init + f"st1{mem} {{z0.{size}}}, p0, [x10, {scaled}]"
            yield f"index {vector}, #-3, #1\nld1{mem} {{z3.{size}}}, p0/z, [x9, {vector}, sxtw]"
            if mem != widths[-1]:
                yield init + f"ld1s{mem} {{z3.{size}}}, p0/z, [x9, {vector}, uxtw]"
                yield init + f"ldnt1s{mem} {{z3.{size}}}, p0/z, [{vector}, x9]"
            stride = 1 << shift
            yield f"index {vector}, {gp}9, #{stride}\nld1{mem} {{z3.{size}}}, p0/z, [{vector}, #{stride}]"
            yield f"index {vector}, {gp}10, #{stride}\nst1{mem} {{z0.{size}}}, p1, [{vector}, #{stride}]"
            yield init + f"ldnt1{mem} {{z3.{size}}}, p0/z, [{vector}, x9]"
            yield init + f"stnt1{mem} {{z0.{size}}}, p1, [{vector}, x10]"
    yield "index z3.d, x9, #8\nld1q {z3.q}, p0/z, [z3.d, xzr]"
    yield "index z1.d, x10, #8\nst1q {z0.q}, p0, [z1.d, xzr]"
    yield "index z3.d, #0, #0\nld1d {z3.d}, p7/z, [x18, z3.d]"
    yield "index z1.d, #0, #0\nst1d {z0.d}, p7, [x18, z1.d]"
    yield "index z3.d, #0, #1\nsub x9, x18, #8\nldff1d {z3.d}, p0/z, [x9, z3.d, lsl #3]\nrdffr p3.b"
    yield "index z1.d, #0, #1\nsub x9, x17, #8\nldff1d {z3.d}, p0/z, [x9, z1.d, lsl #3]\nrdffr p3.b"
    yield "index z1.d, #0, #1\nsub x9, x17, #4\nldff1d {z3.d}, p0/z, [x9, z1.d, lsl #3]\nrdffr p3.b"
    yield "index z1.d, #0, #1\nsub x9, x17, #12\nldff1d {z3.d}, p0/z, [x9, z1.d, lsl #3]\nrdffr p3.b"
    yield ("ptrue p1.d, vl1\nnot p1.b, p0/z, p1.b\nindex z1.d, #0, #-1\n"
           "ldff1d {z3.d}, p1/z, [x18, z1.d, lsl #3]\nrdffr p3.b")


def contiguous_memory_cases():
    for shift, (size, mem) in enumerate(zip("bhsdq", "bhwdq")):
        offset = f"x0, lsl #{shift}" if shift else "x0"
        for nregs in (2, 3, 4):
            group = "{" + ", ".join(f"z{i}.{size}" for i in range(3, 3 + nregs)) + "}"
            yield f"ld{nregs}{mem} {group}, p0/z, [x9, {offset}]"
            yield (f"ld{nregs}{mem} {group}, p0/z, [x9, #-{nregs}, mul vl]\n"
                   f"orr z3.d, z{2 + nregs}.d, z{2 + nregs}.d")
            yield (f"ld{nregs}{mem} {group}, p0/z, [x9]\n"
                   f"st{nregs}{mem} {group}, p1, [x10, {offset}]")
            yield (f"ld{nregs}{mem} {group}, p0/z, [x9]\n"
                   f"mov x20, #{nregs}\nmadd x16, x21, x20, x10\n"
                   f"st{nregs}{mem} {group}, p1, [x16, #-{nregs}, mul vl]")
            yield f"ld{nregs}{mem} {group}, p7/z, [x18]"
        if size != "q":
            stride = 1 << shift
            yield f"ldnt1{mem} {{z3.{size}}}, p0/z, [x9, {offset}]"
            yield f"ldnt1{mem} {{z3.{size}}}, p0/z, [x9, #-1, mul vl]"
            yield f"stnt1{mem} {{z0.{size}}}, p1, [x10, {offset}]"
            yield f"stnt1{mem} {{z0.{size}}}, p1, [x10]"
            yield f"ld1r{mem} {{z3.{size}}}, p1/z, [x9, #{stride}]"
            yield f"ld1r{mem} {{z3.{size}}}, p7/z, [x18]"
            yield f"ld1rq{mem} {{z3.{size}}}, p1/z, [x9, {offset}]"
            yield f"ld1rq{mem} {{z3.{size}}}, p1/z, [x9, #16]"
            yield f"cmp x21, #32\nb.lo 1f\nld1ro{mem} {{z3.{size}}}, p0/z, [x9, #-32]\n1:"
            yield f"cmp x21, #32\nb.lo 1f\nld1ro{mem} {{z3.{size}}}, p0/z, [x9, {offset}]\n1:"
    yield "ld1rsb {z3.h}, p0/z, [x9, #11]"
    yield "ld1rsh {z3.s}, p0/z, [x9, #6]"
    yield "ld1rsw {z3.d}, p0/z, [x9, #4]"
    yield "ld2d {z31.d, z0.d}, p0/z, [x9]\norr z3.d, z0.d, z0.d"
    yield "ld1w {z3.q}, p0/z, [x9, x0, lsl #2]"
    yield "ld1d {z3.q}, p0/z, [x9, #-1, mul vl]"
    yield "st1w {z0.q}, p0, [x10, x0, lsl #2]"
    yield "st1d {z0.q}, p0, [x10]"
    yield "prfb pldl1keep, p0, [x18]"
    yield "prfw pldl1keep, p0, [x18, z1.s, uxtw #2]"
    yield "prfd pldl3strm, p0, [x18, z1.d, lsl #3]"


def counter_memory_cases():
    for esz, (size, mem) in enumerate(zip("bhsd", "bhwd")):
        for regs in (2, 4):
            group = f"{{z{32 - regs}.{size}-z31.{size}}}"
            offset = f"x0, lsl #{esz}" if esz else "x0"
            for raw in (0, 0x8000, 7, 28, 0x8102):
                setup = dup_bits("h", raw, 0) + "pmov p15.b, z0\n"
                yield setup + f"ld1{mem} {group}, pn15/z, [x9, {offset}]\nmov z3.d, z{32 - regs}.d"
                yield setup + f"ld1{mem} {group}, pn15/z, [x9, #-{regs}, mul vl]\nmov z3.d, z31.d"
            yield f"pfalse p15.b\nld1{mem} {group}, pn15/z, [x18]\nmov z3.d, z31.d"
            yield f"pfalse p15.b\nst1{mem} {group}, pn15, [x18]"
            for pred_esz, pred_size in enumerate("bhsd"):
                setup = (f"lsr x11, x21, #{pred_esz}\nadd x11, x11, #1\n"
                         f"whilelo pn9.{pred_size}, xzr, x11, vlx{regs}\n")
                fill = "adr x16, multi_store\ndup z1.b, #0x61\n"
                for r in range(regs):
                    fill += f"str z1, [x16, #{r}, mul vl]\n"
                store_setup = setup + fill + f"ptrue pn8.{size}\nld1{mem} {group}, pn8/z, [x9]\n"
                for r in range(regs):
                    yield (setup + f"ld1{mem} {group}, pn9/z, [x9]\n"
                           f"mov z3.d, z{32 - regs + r}.d")
                    yield (store_setup + f"addvl x20, x16, #{regs}\n"
                           f"st1{mem} {group}, pn9, [x20, #-{regs}, mul vl]\nldr z3, [x16, #{r}, mul vl]")
                yield store_setup + f"st1{mem} {group}, pn9, [x16, {offset}]\nldr z3, [x16]"
    yield ("sub x16, x18, #4\nmov x20, #1\nwhilelo pn8.s, xzr, x20, vlx2\n"
           "ld1w {z2.s-z3.s}, pn8/z, [x16]\nmov z3.d, z2.d")


def permutation_cases():
    yield "mov x20, sp\nmov sp, x1\ndup z3.d, sp\nmov sp, x20"
    yield "mov x20, sp\nmov sp, x1\ncpy z3.d, p0/m, sp\nmov sp, x20"
    yield "dup z3.q, z1.q[1]"
    yield "dup z3.q, z3.q[0]"
    for offset in (0, 13, 31, 127, 255):
        yield f"ext z3.b, z3.b, z1.b, #{offset}"
        yield f"ext z3.b, z3.b, z3.b, #{offset}"
        yield f"ext z3.b, {{z0.b, z1.b}}, #{offset}"
    for offset in (0, 1, 7, 8, 15):
        yield f"extq z3.b, z3.b, z1.b, #{offset}"
    for op in ("and", "orr", "eor"):
        for mask in ("0x80", "0xaaaaaaaaaaaaaaaa", "0xff000000000000ff"):
            yield f"{op} z3.d, z3.d, #{mask}"
    yield "dupm z3.d, #0x8000000000000001"
    for size in "bhsd":
        max_index = (64 >> "bhsd".index(size)) - 1
        gpr = "x1" if size == "d" else "w1"
        for zd in (1, 3):
            copy_result = f"\nmov z3.d, z{zd}.d" if zd == 1 else ""
            yield f"dup z{zd}.{size}, z1.{size}[{max_index}]" + copy_result
            yield f"dupq z{zd}.{size}, z1.{size}[{15 >> 'bhsd'.index(size)}]" + copy_result
            yield f"insr z{zd}.{size}, {gpr}" + copy_result
            yield f"insr z{zd}.{size}, {size}1" + copy_result
        for pg in (0, 2, 7):
            yield f"cpy z3.{size}, p{pg}/m, #{-23 if size == 'b' else -256}"
            yield f"cpy z3.{size}, p{pg}/z, #-23"
            yield f"cpy z3.{size}, p{pg}/m, {gpr}"
            yield f"cpy z3.{size}, p{pg}/m, {size}3"
            if size != "b":
                yield f"fcpy z3.{size}, p{pg}/m, #1.25"
            yield f"compact z3.{size}, p{pg}, z3.{size}"
            yield f"expand z3.{size}, p{pg}, z1.{size}"
            yield f"splice z3.{size}, p{pg}, z3.{size}, z1.{size}"
            yield f"splice z3.{size}, p{pg}, {{z0.{size}, z1.{size}}}"
            for op, unit in (("revb", 0), ("revh", 1), ("revw", 2), ("rbit", -1)):
                if "bhsd".index(size) > unit:
                    for mode in ("m", "z"):
                        yield f"{op} z3.{size}, p{pg}/{mode}, z1.{size}"
        if size != "b":
            src = "bhs"["hsd".index(size)]
            for op in ("sunpklo", "sunpkhi", "uunpklo", "uunpkhi"):
                yield f"{op} z3.{size}, z1.{src}"
                yield f"{op} z3.{size}, z3.{src}"
        for op in ("zipq1", "zipq2", "uzpq1", "uzpq2"):
            yield f"{op} z3.{size}, z3.{size}, z1.{size}"
        for op in ("tbl", "tbx", "tblq", "tbxq"):
            table = f"z1.{size}" if op.startswith("tbx") else f"{{z1.{size}}}"
            yield f"index z3.{size}, #-2, #3\n{op} z3.{size}, {table}, z3.{size}"
        yield f"index z3.{size}, #-2, #3\ntbl z3.{size}, {{z0.{size}, z1.{size}}}, z3.{size}"
    for mode in ("m", "z"):
        yield f"revd z3.q, p2/{mode}, z3.q"
        yield f"revd z3.q, p2/{mode}, z1.q"


def predicate_cases():
    for size in "bhsd":
        for op in ("zip1", "zip2", "uzp1", "uzp2", "trn1", "trn2"):
            yield f"{op} p3.{size}, p1.{size}, p2.{size}"
            yield f"mov p3.b, p2.b\n{op} p3.{size}, p1.{size}, p3.{size}"
        yield f"mov p3.b, p1.b\nrev p3.{size}, p3.{size}"
        for pg in (0, 2, 3, 7):
            yield f"pnext p3.{size}, p{pg}, p3.{size}"
            yield f"pfalse p3.b\npnext p3.{size}, p{pg}, p3.{size}"
    for op in ("punpklo", "punpkhi"):
        yield f"{op} p3.h, p1.b"
        yield f"ptrue p3.b\n{op} p3.h, p3.b"
    for pg in (0, 1, 3, 7):
        yield f"pfirst p3.b, p{pg}, p3.b"
        for op in ("brka", "brkb", "brkas", "brkbs"):
            for pn in (1, 3, 7):
                yield f"{op} p3.b, p{pg}/z, p{pn}.b"
                if not op.endswith("s"):
                    yield f"{op} p3.b, p{pg}/m, p{pn}.b"
        for op in ("brkpa", "brkpb", "brkpas", "brkpbs"):
            for pn in (0, 3, 7):
                yield f"{op} p3.b, p{pg}/z, p{pn}.b, p2.b"
        for op in ("brkn", "brkns"):
            for pn in (0, 3, 7):
                yield f"{op} p3.b, p{pg}/z, p{pn}.b, p3.b"


def integer_count_cases():
    for size, bits in zip("bhsd", (8, 16, 32, 64)):
        count_size = "w" if size == "s" else size
        for op, sub, unsigned in (("sqadd", False, False), ("uqadd", False, True),
                                  ("sqsub", True, False), ("uqsub", True, True)):
            edge = (0 if sub else (1 << bits) - 1) if unsigned else (
                1 << (bits - 1) if sub else (1 << (bits - 1)) - 1
            )
            yield dup_bits(size, edge, 3) + f"\ndup z1.{size}, #1\n{op} z3.{size}, z3.{size}, z1.{size}"
            yield f"{op} z3.{size}, z1.{size}, z0.{size}"
        for q in ("sq", "uq"):
            edge64 = (1 << (63 if q == "sq" else 64)) - 1
            edge32 = (1 << (31 if q == "sq" else 32)) - 1
            # The signed 32-bit form reads Wd and returns a sign-extended Xd.
            scalar32 = "x3, w3" if q == "sq" else "w3"
            for op in ("inc", "dec"):
                yield f"mov x3, #{edge64:#x}\n{q}{op}{count_size} x3, all, mul #16"
                yield f"mov x3, #{edge32:#x}\n{q}{op}{count_size} {scalar32}, all, mul #7"
                for pg in (1, 7):
                    operands = f"x3, p{pg}.{size}, w3" if q == "sq" else f"w3, p{pg}.{size}"
                    yield f"mov x3, #0x80000000\n{q}{op}p {operands}"
                yield f"mov x3, #{edge64:#x}\n{q}{op}p x3, p0.{size}"
                if size != "b":
                    edge = (1 << (bits - (q == "sq"))) - 1 if op == "inc" else (
                        1 << (bits - 1) if q == "sq" else 0
                    )
                    yield dup_bits(size, edge, 3) + f"\n{q}{op}{count_size} z3.{size}, all, mul #16"
                    yield dup_bits(size, edge, 3) + f"\n{q}{op}p z3.{size}, p0.{size}"
        for op in ("whilerw", "whilewr"):
            yield f"mov x0, #23\nmov x1, #7\n{op} p3.{size}, x0, x1"
            yield f"mov x0, #7\nmov x1, #23\n{op} p3.{size}, x0, x1"
            yield f"{op} p3.{size}, x0, x0"
        if size != "d":
            for op in ("cmpeq", "cmpne", "cmpge", "cmpgt", "cmplt", "cmple",
                       "cmphi", "cmphs", "cmplo", "cmpls"):
                for rhs in (-1, 256):
                    yield (f"dup z1.{size}, #-1\nmov x20, #{rhs}\nindex z0.d, x20, #1\n"
                           f"{op} p3.{size}, p1/z, z1.{size}, z0.d")
                yield f"{op} p3.{size}, p7/z, z1.{size}, z0.d"
    for op in ("ctermeq", "ctermne"):
        for lhs, rhs in (("w0", "w1"), ("x0", "x1"), ("x0", "x0")):
            for flags in (0, 3, 7, 15):
                yield f"mov x20, #{flags << 28}\nmsr nzcv, x20\n{op} {lhs}, {rhs}"
    for scale in (0, 1, 3):
        yield f"adr z3.s, [z1.s, z3.s, lsl #{scale}]"
        yield f"adr z3.d, [z1.d, z3.d, lsl #{scale}]"
        for op in ("sxtw", "uxtw"):
            yield f"index z3.d, #-7, #3\nadr z3.d, [z1.d, z3.d, {op} #{scale}]"
    for op in ("zip1", "zip2", "uzp1", "uzp2", "trn1", "trn2"):
        yield f"cmp x21, #32\nb.lo 1f\n{op} z3.q, z3.q, z1.q\n1: msr nzcv, xzr"


def cases():
    yield from (
        "rdvl x3, #1", "rdvl x3, #-7", "addvl x3, x0, #3", "addpl x3, x0, #-7",
        "addvl sp, sp, #1\nmov x3, sp\naddvl sp, sp, #-1\nmov x20, sp\nsub x3, x3, x20",
        "mov x0, #51\nmov x8, #167\nsvc #0\nmov x3, x0",
        "mov x0, #50\nmov x1, #31\nmov x8, #167\nsvc #0\nmov x3, x0",
        "rdffr p3.b", "rdffrs p3.b, p1/z", "wrffr p1.b\nrdffr p3.b", "setffr\nrdffr p3.b",
        "pfalse p3.b", "ptest p0, p1.b", "ptest p7, p1.b",
        "str p1, [x10, #1, mul vl]\nldr p3, [x10, #1, mul vl]",
        "str z1, [x10]\nldr z3, [x10]", "ldr z3, [x9, #-1, mul vl]",
        "ld1b {z3.b}, p7/z, [x19]",
        "ldff1b {z3.b}, p7/z, [x19]\nrdffr p3.b",
        "ldnf1b {z3.b}, p7/z, [x19]\nrdffr p3.b",
        "sub x9, x17, #4\nldff1b {z3.b}, p0/z, [x9]\nrdffr p3.b",
        "sub x9, x18, #4\nldff1b {z3.b}, p0/z, [x9]\nrdffr p3.b",
        "sub x9, x18, #4\nldnf1b {z3.b}, p0/z, [x9]\nrdffr p3.b",
        "ldnf1b {z3.b}, p0/z, [x18]\nrdffr p3.b",
        "sub x9, x17, #3\nptrue p0.d\nldff1d {z3.d}, p0/z, [x9]\nrdffr p3.b",
        "sub x9, x17, #3\nptrue p0.d\nldnf1d {z3.d}, p0/z, [x9]\nrdffr p3.b",
        "sub x9, x18, #4\nldff1sb {z3.s}, p2/z, [x9]\nrdffr p3.b",
        "sub x9, x18, #8\nldnf1b {z3.b}, p0/z, [x9, #1, mul vl]\nrdffr p3.b",
        "mov x22, sp\nmov sp, x9\nld1w {z3.s}, p0/z, [sp]\nmov sp, x22",
        "ld1b {z3.b}, p0/z, [x9, x0]",
        "ld1sw {z3.d}, p2/z, [x9, x0, lsl #2]",
        "st1h {z1.s}, p2, [x10, x0, lsl #1]",
        "st1d {z0.d}, p3, [x10, #1, mul vl]",
        "movprfx z3, z1\nadd z3.s, p2/m, z3.s, z0.s",
        "movprfx z3.s, p2/z, z1.s\nadd z3.s, p2/m, z3.s, z0.s",
        "movprfx z3.s, p2/m, z1.s\nadd z3.s, p2/m, z3.s, z0.s",
        # Check the Z alias after AdvSIMD writes, including a single-lane load.
        "movi v3.16b, #23", "fmov d3, x0", "ins v3.d[1], x0", "ldr q3, [x9]",
        "ld1 {v3.b}[3], [x9]", "ld1 {v3.8b}, [x9]", "ld1r {v3.4s}, [x9]",
        "aese v3.16b, v0.16b",
        "mov x0, #50\nmov x1, #16\nmov x8, #167\nsvc #0\n"
        "mov x0, #50\nmov x1, x21\nmov x8, #167\nsvc #0\nmov x3, x0",
    )
    for size in "bhsd":
        count_size = "w" if size == "s" else size
        for pattern in ("all", "pow2", "vl3", "vl16", "mul3", "mul4"):
            yield f"ptrues p3.{size}, {pattern}\ncntp x3, p0, p3.{size}"
            yield f"cnt{count_size} x3, {pattern}, mul #3"
        yield f"inc{count_size} x3, vl2, mul #4"
        yield f"dec{count_size} x3, all, mul #2"
        yield f"incp x3, p1.{size}"
        yield f"decp x3, p2.{size}"
        if size != "b":
            yield f"incp z3.{size}, p1.{size}"
            yield f"decp z3.{size}, p2.{size}"
        for op in ("whilelt", "whilele", "whilelo", "whilels", "whilegt", "whilege"):
            yield f"{op} p3.{size}, w0, w1"
            yield f"{op} p3.{size}, x1, x0"
        yield f"mov x20, #0x7fffffffffffffff\nwhilele p3.{size}, x20, x20"
        for lhs, rhs in (("#-5", "#3"), ("x0", "#-1"), ("#15", "x1"), ("x0", "x1")):
            r = "x" if size == "d" else "w"
            yield f"index z3.{size}, {lhs.replace('x', r)}, {rhs.replace('x', r)}"
        r = "x" if size == "d" else "w"
        yield f"dup z3.{size}, {r}1"
        yield f"dup z3.{size}, #-31"
        yield f"sel z3.{size}, p1, z0.{size}, z1.{size}"
        yield f"rev z3.{size}, z1.{size}"
        for op in ("lasta", "lastb"):
            for pg in (0, 1, 7):
                yield f"{op} {r}3, p{pg}, z1.{size}"
                yield f"{op} {size}3, p{pg}, z3.{size}"
                yield f"c{op} {r}3, p{pg}, {r}3, z1.{size}"
                yield f"c{op} {size}3, p{pg}, {size}3, z3.{size}"
                yield f"c{op} z3.{size}, p{pg}, z3.{size}, z1.{size}"
        for pg in (0, 1, 7):
            for op in ("andv", "eorv", "orv", "smaxv", "umaxv", "sminv", "uminv"):
                yield f"{op} {size}3, p{pg}, z3.{size}"
            yield f"uaddv d3, p{pg}, z1.{size}"
            if size != "d":
                yield f"saddv d3, p{pg}, z1.{size}"
        for op in ("add", "sub", "zip1", "zip2", "uzp1", "uzp2", "trn1", "trn2"):
            yield f"{op} z3.{size}, z1.{size}, z3.{size}"
        for op in ("add", "sub", "subr", "mul", "smax", "smin", "umax", "umin",
                   "sabd", "uabd", "and", "orr", "eor", "bic"):
            yield f"{op} z3.{size}, p1/m, z3.{size}, z1.{size}"
        for op in ("cmphs", "cmphi", "cmpge", "cmpgt", "cmpeq", "cmpne"):
            yield f"{op} p3.{size}, p1/z, z1.{size}, z0.{size}"
            yield f"{op} p3.{size}, p1/z, z1.{size}, #3"
        for op in ("cmplt", "cmple"):
            yield f"{op} p3.{size}, p1/z, z1.{size}, #-5"
        yield f"cmpne p3.{size}, p3/z, z1.{size}, z0.{size}"
        yield f"ld1{size if size != 's' else 'w'} {{z3.{size}}}, p1/z, [x9, #1, mul vl]"
        yield f"st1{size if size != 's' else 'w'} {{z3.{size}}}, p1, [x10]"
        yield from arithmetic_cases(size)
    yield from indexed_memory_cases()
    yield from contiguous_memory_cases()
    yield from counter_memory_cases()
    yield from conversion_cases()
    yield from fp_precision_cases()
    yield from fp_unary_cases()
    yield from fp_binary_cases()
    yield from fp_mac_cases()
    yield from permutation_cases()
    yield from predicate_cases()
    yield from integer_count_cases()
    for op in ("and", "bic", "eor", "orr", "orn", "nor", "nand"):
        yield f"{op} p3.b, p1/z, p2.b, p0.b"
        yield f"{op}s p3.b, p1/z, p2.b, p0.b"
    yield "sel p3.b, p1, p2.b, p0.b"
    for op in ("and", "bic", "eor", "orr"):
        yield f"{op} z3.d, z3.d, z1.d"
    for size in "hsd":
        setup = f"fdup z3.{size}, #1.25\nfdup z0.{size}, #-1.5\nfdup z1.{size}, #2.0\n"
        for op in ("fadd", "fsub", "fmul"):
            yield setup + f"{op} z3.{size}, z1.{size}, z0.{size}"
        for op in ("fadd", "fsub", "fmul", "fdiv", "fmin", "fmax", "fminnm", "fmaxnm"):
            yield setup + f"{op} z3.{size}, p2/m, z3.{size}, z1.{size}"
        for op in ("fadd", "fsub", "fmul", "fsubr", "fmin", "fmax", "fminnm", "fmaxnm"):
            constants = ("0.5", "2.0") if op == "fmul" else (
                ("0.5", "1.0") if op in ("fadd", "fsub", "fsubr") else ("0.0", "1.0")
            )
            for value in constants:
                yield setup + f"{op} z3.{size}, p1/m, z3.{size}, #{value}"
        for op in ("fmla", "fmls", "fnmla", "fnmls", "fmad", "fmsb", "fnmad", "fnmsb"):
            yield setup + f"{op} z3.{size}, p1/m, z1.{size}, z0.{size}"
            yield setup + f"{op} z3.{size}, p0/m, z3.{size}, z0.{size}"
        for op in ("fmla", "fmls"):
            index = {"h": 7, "s": 3, "d": 1}[size]
            yield setup + f"{op} z3.{size}, z1.{size}, z3.{size}[{index}]"
        for op in ("fcmge", "fcmgt", "fcmeq", "fcmne", "fcmuo", "facge", "facgt"):
            yield setup + f"{op} p3.{size}, p1/z, z3.{size}, z0.{size}"
        for op in ("fcmge", "fcmgt", "fcmeq", "fcmne", "fcmle", "fcmlt"):
            yield setup + f"{op} p3.{size}, p3/z, z0.{size}, #0.0"
        for op in ("faddv", "fmaxv", "fminv", "fmaxnmv", "fminnmv"):
            for pg in (0, 1, 7):
                yield setup + f"{op} {size}3, p{pg}, z3.{size}"
        yield setup + f"fadda {size}3, p1, {size}3, z1.{size}"
        for raw in {"h": (0x7e11, 0x7c11), "s": (0x7fc00011, 0x7f800011),
                    "d": (0x7ff8000000000011, 0x7ff0000000000011)}[size]:
            nan_setup = setup + dup_bits(size, raw, 1)
            for op in ("fcmeq", "fcmuo", "fcmge", "facgt"):
                yield nan_setup + f"{op} p3.{size}, p0/z, z1.{size}, z0.{size}"
                yield nan_setup + f"{op} p3.{size}, p7/z, z1.{size}, z0.{size}"
            yield nan_setup + f"fnmla z3.{size}, p1/m, z1.{size}, z0.{size}"
            yield nan_setup + f"fmaxnmv {size}3, p1, z1.{size}"
    yield "adr x16, sum_input\nld1w {z1.s}, p0/z, [x16]\nfaddv s3, p0, z1.s"
    yield "adr x16, sum_input\nld1w {z1.s}, p0/z, [x16]\nfadda s3, p0, s3, z1.s"
    for size in "bhsd":
        yield from saturating_integer_cases(size)
        yield from integer_high_multiply_cases(size)
        yield from integer_bit_and_multiply_cases(size)
    yield from integer_dot_cases()
    yield from integer_complex_cases()
    yield from lookup_and_histogram_cases()
    yield from polynomial_cases()
    yield from crypto_cases()
    yield from widening_integer_cases()
    yield from narrowing_integer_cases()
    yield from shift_accumulate_cases()
    yield from carry_long_cases()
    yield from quadword_integer_cases()
    yield from predicate_transfer_cases()
    yield from predicate_counter_cases()
    yield from fp_complex_and_math_cases()
    yield from bfloat_arithmetic_cases()
    yield from fp8_conversion_cases()
    yield from fp8_multiply_cases()
    yield from half_dot_cases()


def assembly(tests):
    text = [
        ".arch armv9.2-a+crypto+sve2p2+f32mm+f64mm+faminmax+fp8+sve-b16b16+sve-bfscale"
        "+fp8fma+fp8dot2+fp8dot4+i8mm+sve2-bitperm+lut+sve2-aes+sve-aes2+sve2-sm4+sve2-sha3",
        ".text", ".globl _start", "_start:",
        "ldr x1, [sp, #16]", "ldrb w21, [x1]", "sub w21, w21, #64", "lsl x21, x21, #4",
        "mov x0, #50", "mov x1, x21", "mov x8, #167", "svc #0", "cmp x0, x21", "b.ne fail",
        "adr x17, page_data", "add x17, x17, #4096", "add x18, x17, #4096",
        "mov x0, x18", "mov x1, #4096", "mov x2, #0", "mov x8, #226", "svc #0", "cbnz x0, fail",
        "mov x0, #0xeeeeeeeeeeeeeeee", "stur x0, [x17, #-8]", "str x0, [x17]",
        "stur x0, [x18, #-8]", "ldr x0, [sp]", "cmp x0, #3", "b.eq fault",
        "cmp x0, #4", "b.eq nonfault",
        "cmp x0, #5", "b.eq scatter_fault", "cmp x0, #6", "b.eq gather_fault",
        "cmp x0, #7", "b.eq short_quadword_permute", "cmp x0, #8", "b.eq byte_saturating_count",
        "cmp x0, #9", "b.eq short_fp_matrix", "cmp x0, #10", "b.eq reserved_rounding",
        "cmp x0, #11", "b.eq reserved_predicate_select",
        "cmp x0, #12", "b.eq reserved_narrow_extract",
        "cmp x0, #13", "b.eq short_halfword_lookup",
        "cmp x0, #14", "b.eq counter_store_fault",
    ]
    for case in tests:
        text.extend(("bl init", case, "bl emit"))
    text.extend((
        "mov x0, #0", "b done", "fail:", "mov x0, #1", "done:", "mov x8, #93", "svc #0",
        "fault:", "ptrue p0.d", "sub x9, x18, #4", "ldff1d {z3.d}, p0/z, [x9]", "b fail",
        "nonfault:", "setffr", "ptrue p0.d", "sub x9, x18, #4", "ldnf1d {z3.d}, p0/z, [x9]",
        "rdffr p3.b", "ptrue p0.b", "ptest p0, p3.b", "cset x0, ne", "b done",
        "gather_fault:", "ptrue p0.d", "dup z1.d, #0", "ldff1d {z3.d}, p0/z, [x18, z1.d]", "b fail",
        "short_quadword_permute:", "zip1 z3.q, z0.q, z1.q", "b fail",
        "byte_saturating_count:", ".inst 0x0420c3e3", "b fail",  # Unallocated SQINCB vector.
        "short_fp_matrix:", "fmmla z3.d, z0.d, z1.d", "b fail",
        "reserved_rounding:", ".inst 0x6585a023", "b fail",
        "reserved_predicate_select:", ".inst 0x25424233", "b fail",  # SEL with reserved S bit set.
        "reserved_narrow_extract:", ".inst 0x45294023", "b fail",  # SQXTNB with a nonzero shift.
        "short_halfword_lookup:", "luti4 z3.h, {z0.h}, z1[3]", "b fail",
        "scatter_fault:", "ldr x1, [sp, #40]", "b map_backing",
        "counter_store_fault:", "ldr x1, [sp, #24]",
        "map_backing:", "mov x0, #-100", "mov x2, #2", "mov x3, #0",
        "mov x8, #56", "svc #0", "tbnz x0, #63, fail", "mov x23, x0",
        "mov x0, #0", "mov x1, #8192", "mov x2, #0", "mov x3, #0x22", "mov x4, #-1",
        "mov x5, #0", "mov x8, #222", "svc #0", "tbnz x0, #63, fail", "mov x22, x0",
        "mov x1, #4096", "mov x2, #3", "mov x3, #0x11", "mov x4, x23",
        "mov x8, #222", "svc #0", "cmp x0, x22", "b.ne fail",
        "ldr x0, [sp]", "cmp x0, #14", "b.eq faulting_counter_store",
        "ptrue p0.d", "dup z3.d, #37", "mov x24, #4096", "index z1.d, #0, x24",
        "st1d {z3.d}, p0, [x22, z1.d]", "b fail",
        "faulting_counter_store:", "add x22, x22, #4088", "ptrue pn8.d", "dup z0.d, #37",
        "st1d {z0.d-z1.d}, pn8, [x22]", "b fail",
        "init:", "adr x10, memory", "mov x11, x10", "add x12, x10, #256",
        "1: stp xzr, xzr, [x11], #16", "cmp x11, x12", "b.lo 1b",
        "adr x9, input", "add x9, x9, #1024",
        "mov x0, #1", "mov x1, #9", "mov x3, #99", "mov x19, #0",
        "index z0.b, #5, #3", "index z1.b, #-1, #2", "dup z3.b, #0x42",
        "ptrue p0.b", "ptrue p1.b, vl7", "ptrue p2.s, vl2", "ptrue p3.b, vl1",
        "pfalse p7.b", "setffr", "msr nzcv, xzr", "msr fpcr, xzr", "msr fpsr, xzr", "ret",
        "emit:", "adr x4, result", "str z3, [x4]", "add x5, x4, #256", "str p3, [x5]",
        "str x3, [x4, #288]", "mrs x6, nzcv", "mrs x7, fpsr", "stp x6, x7, [x4, #296]",
        "adr x10, memory", "add x5, x4, #320", "add x12, x10, #256",
        "2: ldp x6, x7, [x10], #16", "stp x6, x7, [x5], #16", "cmp x10, x12", "b.lo 2b",
        "mov x0, #1", "mov x1, x4", f"mov x2, #{RECORD_SIZE}", "mov x8, #64", "svc #0", "ret",
        ".data", ".balign 256", "input:", ".set n, 0", ".rept 128",
        ".quad 0xdeadbeef7fffffff ^ n, 0x0123456789abcdef ^ n",
        ".set n, n + 0x01020304050607", ".endr",
        "predicate_inputs:", ".byte " + ",".join(str(b) for p in PREDICATES for b in p),
        "sum_input:", ".rept 16", ".float 1e20, 1.0, -1e20, 1.0", ".endr",
        ".bss", ".balign 256", "memory: .space 256", f"result: .space {RECORD_SIZE}",
        ".balign 4096", "page_data: .space 12288",
        "multi_store: .space 2048",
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
    quadword = dict(quadword_reduction_cases())
    tests.extend(quadword)
    predicate_uzp = dict(predicate_uzp_cases())
    tests.extend(predicate_uzp)
    with tcg.workspace() as tmp:
        guest = Path(tmp) / "sve"
        tcg.assemble("aarch64", guest, assembly(tests), cc=args.cc)
        emulators = ((args.qemu, "max"), (args.emulator, "max,+sve"))
        for emulator, cpu in emulators:
            backing = Path(tmp) / "scatter.dat"
            backing.write_bytes(bytes(4096))
            for mode, argv in (("contiguous LDFF1", ["fault"]),
                               ("gather LDFF1", ["gather", "first", "lane", "fault"]),
                               ("scatter ST1D", ["scatter", "fault", backing]),
                               ("counter ST1D", [backing, *(["probe"] * 11)])):
                run = subprocess.run([emulator, "-cpu", cpu, guest, "A", *argv],
                                     capture_output=True, timeout=20)
                if run.returncode not in (-signal.SIGSEGV, 128 + signal.SIGSEGV):
                    raise SystemExit(f"{emulator}: {mode} expected SIGSEGV, got {run.returncode}: {run.stderr!r}")
            for mode, argc in (("quadword ZIP at VL=128", 7), ("byte SQINCB vector", 8),
                               ("double FMMLA at VL=128", 9), ("reserved FRINT", 10),
                               ("reserved predicate SEL", 11), ("reserved narrow extract", 12),
                               ("halfword LUTI4 at VL=128", 13)):
                run = subprocess.run([emulator, "-cpu", cpu, guest, "A", *(["probe"] * (argc - 2))],
                                     capture_output=True, timeout=20)
                if run.returncode not in (-signal.SIGILL, 128 + signal.SIGILL):
                    raise SystemExit(f"{emulator}: {mode} expected SIGILL, got {run.returncode}: {run.stderr!r}")
            if backing.read_bytes() != bytes(4096):
                raise SystemExit(f"{emulator}: faulting store updated memory")
        # QEMU can trap on a split first element of LDNF1 with a protected second page.
        subprocess.run([args.emulator, "-cpu", "max,+sve", guest, "A", "split", "nonfault"],
                       check=True, timeout=20)
        for vl in LENGTHS:
            records = tcg.records(guest, args.qemu, args.emulator, len(tests), RECORD_SIZE,
                                  qcpu="max", acpu="max,+sve", args=[chr(64 + vl // 16)], timeout=20)
            for i, case in enumerate(tests):
                start = i * RECORD_SIZE
                reference, actual = (r[start:start + RECORD_SIZE] for r in records)
                segments = vl // 16
                if case in quadword and segments & (segments - 1):
                    # QEMU's recursive helper drops segments on non-power-of-two VLs.
                    expected = expected_quadword_reduction(*quadword[case], segments)
                    reference = expected + reference[16:]
                if case in predicate_uzp and vl % 128 in (80, 96, 112):
                    # QEMU misplaces the final predicate bits in these partial blocks.
                    expected = expected_predicate_uzp(*predicate_uzp[case], vl)
                    reference = reference[:256] + expected + reference[288:]
                if reference != actual:
                    offset = next(j for j, pair in enumerate(zip(reference, actual)) if pair[0] != pair[1])
                    raise SystemExit(f"VL={vl}, {case}, byte {offset}: "
                                     f"QEMU={reference[offset]:02x}, AEMU={actual[offset]:02x}")
    print(f"{len(tests) * len(LENGTHS)} SVE state comparisons passed at {len(LENGTHS)} vector lengths")


if __name__ == "__main__":
    main()
