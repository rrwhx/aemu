#!/usr/bin/env python3
"""Assemble independent SM100a probes and compare results to host arithmetic."""
import argparse
import contextlib
import hashlib
import json
from itertools import product
import math
import operator
from pathlib import Path
import struct
import subprocess
import tempfile

from isa_scalar import scalar_probes
from probe_driver import driver_runner


FORMATS = {"f16": "e", "f32": "f", "f64": "d", "s32": "i", "u32": "I", "s64": "q", "u64": "Q"}
ROUND_INT = {"rni": round, "rzi": math.trunc, "rmi": math.floor, "rpi": math.ceil}


def pack(kind, value):
    if kind.endswith("x2"):
        return pack(kind[:-2], value) * 2
    if kind == "bf16":  # Test inputs and sums are exactly representable.
        return struct.pack("<f", value)[2:]
    if kind.startswith("b"):
        return value.to_bytes(int(kind[1:]) // 8, "little")
    return struct.pack("<" + FORMATS[kind], value)


def cases():
    # Each entry specifies the operation, operand widths, result width
    # and pairs of (operand buffers, expected output). Inputs use 16-byte slots.
    for src in FORMATS:
        for dst in FORMATS:
            if src == dst or "f" not in (src[0], dst[0]):
                continue
            if dst[0] != "f":
                rounding = "rzi."
            elif src[0] == "f" and int(src[1:]) < int(dst[1:]):
                rounding = ""
            else:
                rounding = "rn."
            op = f"cvt.{rounding}{dst}.{src}"
            values = [0, 7, 257, 34567] if src[0] != "f" else [0.0, 3.75, 257.25]
            if "u" not in (src[0], dst[0]):
                values.append(-23)
            vectors = []
            for v in values:
                data = pack(src, v)
                rounded, = struct.unpack("<" + FORMATS[src], data)
                vectors.append(([data], pack(dst, rounded if dst[0] == "f" else int(rounded))))
            yield op, [int(src[1:])], int(dst[1:]), vectors

    for mode in ("rm", "rp", "rz"):
        # Halfway between consecutive values. Directed rounding depends
        # on the sign, including conversion of an odd integer to FP32.
        add, convert = [], []
        for sign in (1, -1):
            away = (mode == "rm" and sign < 0) or (mode == "rp" and sign > 0)
            add.append(([pack("f64", sign), pack("f64", sign * 2**-53)],
                        pack("f64", sign * (1 + away * 2**-52))))
            convert.append(([pack("s32", sign * (2**24 + 1))],
                            pack("f32", sign * (2**24 + 2 * away))))
        yield f"add.{mode}.f64", [64, 64], 64, add
        yield f"cvt.{mode}.f32.s32", [32], 32, convert

    for op, src, dst in (("cvt.rn.bf16.f32", "f32", "bf16"), ("cvt.f32.bf16", "bf16", "f32")):
        vectors = [([pack(src, v)], pack(dst, v)) for v in (-3, 0, 17)]
        yield op, [len(pack(src, 0))*8], len(pack(dst, 0))*8, vectors

    # Around 256, adjacent BF16 values are two integers apart.
    for kind in ("s32", "u32", "s64", "u64"):
        bits = int(kind[1:])
        sign = -1 if kind.startswith("s") else 1
        for mode, fn in ROUND_INT.items():
            yield f"cvt.{mode}.{kind}.bf16", [16], bits, [
                ([pack("bf16", v)], pack(kind, fn(v))) for v in (2.5, sign * 3.5)]
            yield f"cvt.{mode[:2]}.bf16.{kind}", [bits], 16, [
                ([pack(kind, v)], pack("bf16", 2 * fn(v / 2))) for v in (257, sign * 259)]

    # Mixed precision uses FP32 accumulation and rounding even for
    # subnormal FP16 inputs. Multiplying (1 + u) (1 - u) requires a
    # single rounding to keep the low term after cancellation.
    for kind, u in (("f16", 2**-10), ("bf16", 2**-7)):
        yield f"add.rn.f32.{kind}", [16, 32], 32, [
            ([pack(kind, 1), pack("f32", 2**-24)], pack("f32", 1)),
            ([pack(kind, -0.5), pack("f32", 0.25)], pack("f32", -0.25))]
        yield f"fma.rn.f32.{kind}", [16, 16, 32], 32, [
            ([pack(kind, 1+u), pack(kind, 1-u), pack("f32", -1)], pack("f32", -u*u)),
            ([pack(kind, -3), pack(kind, 0.5), pack("f32", -0.25)], pack("f32", -1.75))]
        for mode in ("rm", "rp", "rz"):
            yield f"fma.{mode}.sat.f32.{kind}", [16, 16, 32], 32, [
                ([pack(kind, 1), pack(kind, 0.5), pack("f32", 2**-25)],
                 pack("f32", 0.5 + (2**-24 if mode == "rp" else 0))),
                ([pack(kind, 2), pack(kind, 2), pack("f32", 0)], pack("f32", 1)),
                ([pack(kind, -2), pack(kind, 2), pack("f32", 0)], pack("f32", 0))]
    for kind, x, y in (("s32", -2**31, 2**31-1), ("u32", 0, 2**32-1)):
        yield f"sad.{kind}", [32, 32, 32], 32, [
            ([pack(kind, a), pack(kind, b), pack("u32", c)], pack("u32", (abs(a-b)+c) % 2**32))
            for a, b, c in ((x, y, 0), (y, x, 4), (12, 4, 1), (5, 5, 13))]

    # The two halves have independent comparisons, ReLU and OOB handling.
    one = pack("f16x2", 1)
    mixed = pack("f16", 1) + pack("f16", -2)
    yield "fma.rn.relu.f16x2", [32, 32, 32], 32, [
        ([mixed, one, one], pack("u32", 0x4000)),
        ([one, pack("f16x2", math.nan), one], pack("u32", 0x7fff7fff))]
    oob = pack("u32", 0x3c007eff)
    for mode, high in (("oob", -1), ("oob.relu", 0)):
        yield f"fma.rn.{mode}.f16x2", [32, 32, 32], 32, [
            ([oob, one, mixed], pack("f16", 0) + pack("f16", high)),
            ([one, oob, one], pack("u32", 0x40000000)),
            ([one, one, oob], pack("u32", 0x40000000))]

    yield "fma.rn.oob.bf16x2", [32, 32, 32], 32, [
        ([pack("u32", 0x7fc13f80), pack("bf16x2", 1), pack("bf16x2", 1)], pack("u32", 0x4000))]
    yield "min.NaN.f32", [32, 32], 32, [
        ([pack("f32", 1), pack("f32", math.nan)], pack("u32", 0x7fffffff))]

    for kind in ("f16x2", "bf16x2", "f32", "f64"):
        # Scalar setp returns a predicate and its complement. Packed
        # setp compares the low and high halves independently.
        packed = kind.endswith("x2")
        width = 64 if kind == "f64" else 32
        for relation, compare in (("lt", lambda a, b: a < b), ("eq", lambda a, b: a == b),
                                  ("neu", lambda a, b: a != b), ("gt", lambda a, b: a > b),
                                  ("geu", lambda a, b: not a < b)):
            vectors = []
            for x, y in ((1, 2), (3, -1), (math.nan, 1)):
                low = compare(x, y)
                high = compare(1, 1) if packed else not low
                args = [pack(kind[:-2], v) + pack(kind[:-2], 1) if packed else pack(kind, v)
                        for v in (x, y)]
                vectors.append((args, pack("u32", low + 2*high)))
            yield f"setp.{relation}.{kind}", [width, width], 32, vectors

    # Binary fractions chosen to keep the product and sum exact even
    # on Python versions without math.fma.
    for op, fn in (("add.rn", lambda x, y: x+y), ("mul.rn", lambda x, y: x*y),
                   ("fma.rn", lambda x, y, z: x*y+z), ("div.rn", lambda x, y: x/y),
                   ("sqrt.rn", math.sqrt), ("rcp.rn", lambda x: 1/x),
                   ("max", max), ("min", min), ("abs", abs), ("neg", lambda x: -x)):
        n = 1 if op in ("sqrt.rn", "rcp.rn", "abs", "neg") else 3 if op == "fma.rn" else 2
        vectors = []
        for x, y in ((3, 2), (79.125, 53.25), (17.5, -4), (0.25, 0.25)):
            args = (x, y, 1.375)[:n]
            vectors.append(([pack("f64", v) for v in args], pack("f64", fn(*args))))
        yield op+".f64", [64]*n, 64, vectors

    for op in ("brev.b32", "bfe.u32", "bfe.s32", "bfi.b32"):
        vectors = []
        for word, start, length in ((0xd913989c, 2, 7), (0x74eacdef, 9, 11),
                                    (0xffff1234, 26, 4), (0x10191119, 25, 0)):
            args = [word, start, length]
            mask = (1 << length) - 1
            if op.startswith("brev"):
                args = [word]
                result = int(f"{word:032b}"[::-1], 2)
            elif op.startswith("bfi"):
                args.insert(1, 0x12345678)
                result = (word & mask) << start | (args[1] & ~(mask << start))
            else:
                result = word >> start & mask
                if op == "bfe.s32" and result > mask//2:
                    result |= ~mask
            vectors.append(([pack("u32", v) for v in args], pack("u32", result & 0xffffffff)))
        yield op, [32]*len(args), 32, vectors

    for left in ("s32", "u32"):
        for right in ("s32", "u32"):
            a, b = bytes.fromhex("8002fa07"), bytes.fromhex("04ff1187")
            x = struct.unpack("4b" if left == "s32" else "4B", a)
            y = struct.unpack("4b" if right == "s32" else "4B", b)
            result = 23 + sum(i*j for i, j in zip(x, y))
            yield f"dp4a.{left}.{right}", [32]*3, 32, [
                ([a, b, pack("u32", 23)], pack("u32", result & 0xffffffff))
            ]
            halves = struct.unpack("<2h" if left == "s32" else "<2H", a)
            for select, pair in (("lo", y[:2]), ("hi", y[2:])):
                result = 23 + sum(i*j for i, j in zip(halves, pair))
                yield f"dp2a.{select}.{left}.{right}", [32]*3, 32, [
                    ([a, b, pack("u32", 23)], pack("u32", result & 0xffffffff))
                ]

    for signed in (True, False):
        fmt = "<hh" if signed else "<HH"
        kind = "s16x2" if signed else "u16x2"
        a, b = bytes.fromhex("ff7f0180"), bytes.fromhex("00021700")
        for op, function in (("min", min), ("max", max)):
            result = map(function, struct.unpack(fmt, a), struct.unpack(fmt, b))
            yield f"{op}.{kind}", [32, 32], 32, [([a, b], struct.pack(fmt, *result))]

    for mode, expected in (("rn", 0x3f80), ("rp", 0x3f81), ("rm", 0x3f80), ("rz", 0x3f80)):
        yield f"cvt.{mode}.bf16.f64", [64], 16, [
            ([pack("f64", 1 + 2**-10)], pack("b16", expected))
        ]


def scalar_cases():
    def word(value):
        return pack("u32", value & 0xffffffff)

    # Specialized PRMT modes ignore all but the low two control bits.
    data = bytes.fromhex("9081726354453627")
    for mode, index in (("f4e", operator.add), ("b4e", operator.sub),
                        ("ecl", max), ("ecr", min), ("rc8", lambda c, i: c),
                        ("rc16", lambda c, i: (c % 2) * 2 + i % 2)):
        yield f"prmt.b32.{mode}", [32]*3, 32, [
            ([data[:4], data[4:], word(0xfffffffc | c)],
             bytes(data[index(c, i) % 8] for i in range(4))) for c in range(4)]

    low, high = 0xabcdef12, 0x87654321
    both = high << 32 | low
    for direction, mode in product(("l", "r"), ("wrap", "clamp")):
        vectors = []
        for count in (0, 8, 31, 32, 47, 0xffffffff):
            n = count % 32 if mode == "wrap" else min(count, 32)
            result = both >> (32 - n if direction == "l" else n)
            vectors.append(([word(low), word(high), word(count)], word(result)))
        yield f"shf.{direction}.{mode}.b32", [32]*3, 32, vectors

    for kind in ("s32", "u32"):
        signed = kind == "s32"
        vectors = []
        for x in (-1, -2**31, -32769, 0, 257):
            bits = ~x if signed and x < 0 else x & 0xffffffff
            vectors.append(([word(x)], word(32 - bits.bit_length() if bits else -1)))
        yield f"bfind.shiftamt.{kind}", [32], 32, vectors
        yield f"szext.wrap.{kind}", [32, 32], 32, [
            ([word(low), word(count)], word(result)) for count, result in
            ((32, 0), (37, -14 if signed else 18), (40, 18))]
        x = -7 if signed else 2**32-7
        y = 0x40000001
        yield f"mad.hi.{kind}", [32]*3, 32, [
            ([word(x), word(y), word(5)], word((x*y >> 32) + 5))]

    for op, args in (("add", [0.25]), ("mul", [0.5]), ("fma", [0.5, 0.25])):
        yield f"{op}.rn.sat.f32", [32]*(len(args)+1), 32, [
            ([pack("f32", v) for v in [x, *args]], pack("f32", expected))
            for x, expected in ((math.nan, 0), (-1.0, 0), (3.0, 1))]


def conversion_cases():
    # One warp covers both signs, denormals, ties, overflow and NaN.
    # Compare full registers to catch missing sign or zero extension.
    for src, tiny, large in ((16, 2**-24, 65504), (32, 2**-149, 2**32), (64, 2**-1074, 2**32)):
        values = (-math.inf, -large, -32768, -129, -128.5, -127.5, -3.5, -2.5,
                  -1.75, -1, -0.5, -tiny, -0., 0., tiny, 0.5,
                  1.75, 2.5, 3.5, 126.5, 127, 127.5, 128, 253.5,
                  254.5, 255, 255.5, 256, 32768, large, math.inf, math.nan)
        data = [pack(f"f{src}", v) for v in values]
        for sign, bits in product(("s", "u"), (8, 16, 32)):
            midpoint = 1 << (bits - 1)
            low = -midpoint if sign == "s" else 0
            high = low + (1 << bits) - 1
            # PTX cvt maps an FP64 NaN to the top bit of the target type.
            nan = 0
            if src == 64:
                nan = low if sign == "s" else midpoint
            expected = b"".join(pack(sign + "32", nan if math.isnan(v) else fn(min(high, max(low, v))))
                                for v in values for fn in ROUND_INT.values())
            yield f"cvt.sat.{sign}{bits}.f{src}", [src], 128, [(data, expected)]


def packed_cases(wide):
    yield "ld.global.L2::128B.u16", [], 16, [([pack("b16", 0x8935)], pack("b16", 0x8935))]
    for sign, bits in product(("s", "u"), (2, 4, 8, 16)):
        mask = (1 << bits) - 1
        lo = -(1 << (bits - 1)) if sign == "s" else 0
        hi = lo + mask

        def sat(x):
            return min(hi, max(lo, x)) & mask

        suffix = ".b32" if bits < 16 else ""
        pairs = [(lo - 1, hi + 1, 0x1234abcd), (hi, -1, 0xfedc3210), (0, 1, 0)]
        vectors = []
        for a, b, c in pairs:
            inputs = [pack("s32", a), pack("s32", b)]
            if bits < 16:
                inputs.append(pack("u32", c))
            word = (c << (2 * bits)) | (sat(a) << bits) | sat(b)
            vectors.append((inputs, pack("u32", word & 0xffffffff)))
        yield f"cvt.pack.sat.{sign}{bits}.s32{suffix}", [32] * (3 if bits < 16 else 2), 32, vectors

        if bits != 8:
            continue
        # ptxas can fuse these conversions and byte packs into F2IP.
        for mode in ("rni", "rzi"):
            vectors = []
            for values in ((-130., -2.5, 1.5, 280.), (11.5, -11.5, 0.5, -0.5),
                           (127.5, 128.5, 253.5, 254.5)):
                result = bytes(sat(ROUND_INT[mode](v)) for v in values)
                vectors.append(([pack("f32", v) for v in values], result))
            yield f"pack.{mode}.{sign}8", [32]*4, 32, vectors
    # The erff polynomial in GELU selects signed and absolute operands.
    for op, fn in (("abs", abs), ("neg", lambda v: -v)):
        yield f"selp.{op}", [32]*3, 32, [
            ([pack("f32", a), pack("f32", b), pack("s32", flag)],
             pack("f32", fn(a) if flag else b)) for a, b, flag in
            ((-2.25, 1, 1), (2.25, -3, 1), (-3, 0.75, 0))]
    if wide:
        # Touch both halves independently before storing them in reverse order.
        payload = list(range(8))
        result = [27, 5, 6, 7, 17, 1, 2, 3]
        yield "wide", [], 256, [
            ([bytes(32), struct.pack("<8I", *payload)], struct.pack("<8I", *result))
        ]


def half_arithmetic():
    # Operands and the nonzero results are exact binary fractions.
    for kind in ("f16", "f16x2"):
        width = 32 if kind.endswith("x2") else 16
        for op, fn in (("add", operator.add), ("sub", operator.sub), ("mul", operator.mul),
                       ("fma", lambda a, b, c: a*b + c)):
            count = 3 if op == "fma" else 2
            for ftz, sat in product(("", ".ftz"), ("", ".sat")):
                vectors = []
                for values in ((2., 0.75, 0.5), (-2., 0.75, -0.5), (2**-24, 1., 0.)):
                    args = values[:count]
                    result = fn(0. if ftz and args[0] == 2**-24 else args[0], *args[1:])
                    if sat:
                        result = min(1., max(0., result))
                    vectors.append(([pack(kind, v) for v in args], pack(kind, result)))
                yield f"{op}.rn{ftz}{sat}.{kind}", [width]*count, width, vectors

    for half in ("f16", "bf16"):
        pair = half + "x2"
        one = pack(pair, 1)
        mixed = pack(half, 1) + pack(half, -2)
        for dst, yes in (("u32", b"\xff\xff"), (pair, pack(half, 1))):
            yield f"set.eq.{dst}.{pair}", [32, 32], 32, [
                ([mixed, one], yes + bytes(2)), ([mixed, mixed], yes*2)]
        yield f"set.gtu.u32.{pair}", [32, 32], 32, [
            ([one, mixed], pack("u32", 0xffff0000)),
            ([pack(pair, math.nan), mixed], pack("u32", 0xffffffff))]
        for op, fn in (("min", min), ("max", max)):
            for kind, width in ((half, 16), (pair, 32)):
                lhs, rhs = pack(kind, -2), pack(kind, 1)
                nan = pack(kind, math.nan)
                yield f"{op}.{kind}", [width]*2, width, [
                    ([lhs, rhs], pack(kind, fn(-2, 1))), ([nan, rhs], rhs)]
                # A NaN in the high half must not affect the low half.
                high_nan = rhs[:2] + nan[2:] if width == 32 else nan
                result = (pack(half, fn(-2, 1)) if width == 32 else b"") + pack("b16", 0x7fff)
                yield f"{op}.NaN.{kind}", [width]*2, width, [([lhs, high_nan], result)]
                yield f"{op}.xorsign.abs.{kind}", [width]*2, width, [
                    ([lhs, rhs], pack(kind, -fn(2, 1)))]
                if half == "f16":
                    value = -0. if op == "min" else 0.
                    yield f"{op}.ftz.{kind}", [width]*2, width, [
                        ([pack(kind, -2**-24), pack(kind, 2**-24)], pack(kind, value))]


def packed_halves():
    # 3/4 of a destination ULP distinguishes round-towards-zero from
    # nearest-even. Packing places the first source in the high half.
    for kind, one, ulp, inf in (("f16", 0x3c00, 2**-10, 0x7c00),
                                ("bf16", 0x3f80, 2**-7, 0x7f80)):
        for rounding in ("rn", "rz"):
            for flags in ("", "relu.", "satfinite.", "relu.satfinite."):
                val = one + (rounding == "rn")
                limit = inf - ("satfinite" in flags)
                neg = 0 if "relu" in flags else 0x8000
                data = []
                for a, b, x, y in ((1 + 0.75*ulp, -1 - 0.75*ulp, val, val),
                                    (math.inf, -math.inf, limit, limit),
                                    (math.nan, -1, 0x7fff, one)):
                    data.append(([pack("f32", a), pack("f32", b)],
                                 struct.pack("<HH", neg | y if neg else 0, x)))
                yield f"cvt.{rounding}.{flags}{kind}x2.f32", [32, 32], 32, data


def warp_reductions():
    for op in ("min", "max"):
        for flags in ("", "abs.", "NaN.", "abs.NaN."):
            vectors = []
            for values in ([1., -2., 3., -5.] * 8, [3.] * 31 + [math.nan],
                           [math.nan] * 32, [-0., 0.] * 16):
                numbers = [abs(v) if "abs" in flags else v for v in values if not math.isnan(v)]
                if not numbers or ("NaN" in flags and len(numbers) < 32):
                    bits = pack("u32", 0x7fffffff)
                elif all(v == 0 for v in numbers):
                    bits = pack("f32", -0. if op == "min" and "abs" not in flags else 0.)
                else:
                    bits = pack("f32", (min if op == "min" else max)(numbers))
                vectors.append(([struct.pack("<32f", *values)], bits * 32))
            yield f"redux.sync.{op}.{flags}f32", [32], 32, vectors


def warp_cases():
    # One complete warp. Each lane reports all four immediate/register
    # combinations, with bit 31 marking a false SHFL result predicate.
    values = [0x1020304 * (i + 1) for i in range(32)]
    for mode in ("idx", "bfly", "up", "down"):
        vectors = []
        for width in (8, 16):
            control = ((32 - width) << 8) | (0 if mode == "up" else 31)
            inputs, out = [], bytearray()
            for lane, value in enumerate(values):
                offset = (lane * 5 + 1) % 16
                inputs.append(struct.pack("<4I", value, offset, control, 0))
                for delta, size in product((3, offset), (8, width)):
                    base = lane // size * size
                    if mode == "idx":
                        src = base + delta % size
                    elif mode == "bfly":
                        src = lane ^ delta
                    else:
                        src = lane - delta if mode == "up" else lane + delta
                    # BFLY may read an earlier segment. Only UP clamps below.
                    valid = src >= base if mode == "up" else src < base + size
                    out += pack("u32", values[src] if valid else value | 0x80000000)
            vectors.append((inputs, out))
        yield f"shfl.sync.{mode}.b32", [], 128, vectors

    vectors = []
    for mask in (0, 0xffffffff, 0x80004001):
        votes = [(mask >> lane) & 1 for lane in range(32)]
        result = struct.pack("<4I", min(votes) == max(votes), any(votes), all(votes), mask)
        vectors.append(([pack("u32", v) for v in votes], result * 32))
    yield "vote.sync.uni.pred", [], 128, vectors

    # Some lanes agree only in their low word. Compare the 64-bit
    # groups against a 32-bit ballot over the very same keys.
    vectors = []
    for keys in ([(i % 3) << 32 | (i % 2) for i in range(32)], [0x1234567887654321] * 32):
        equal = int(len(set(keys)) == 1)
        out = bytearray()
        for key in keys:
            full = sum(1 << i for i, v in enumerate(keys) if v == key)
            low = sum(1 << i for i, v in enumerate(keys) if (v & 0xffffffff) == (key & 0xffffffff))
            out += struct.pack("<4I", full, 0xffffffff * equal, equal, low)
        vectors.append(([pack("u64", v) for v in keys], out))
    yield "match.any.sync.b64", [], 128, vectors


def warp_kernel(index, op, widths):
    # Each lane consumes one input slot and reports four 32-bit results.
    registers = ".reg .b32 a, b, c; .reg .pred voter, ok;"
    load = "ld.global.v4.b32 {a,b,c,_}, [p];"
    if op.startswith("cvt.sat."):
        registers = f".reg .b{widths[0]} x;"
        load = f"ld.global.b{widths[0]} x, [p];"
        suffix = op.removeprefix("cvt.")
        body = [f"cvt.{rd}.{suffix} r{i}, x;" for i, rd in enumerate(ROUND_INT)]
    elif op.startswith("match."):
        registers += " .reg .b64 key;"
        body = ["mov.b64 key, {a,b};",
                "match.any.sync.b64 r0, key, 0xffffffff;",
                "match.all.sync.b64 r1|ok, key, 0xffffffff;",
                "selp.b32 r2, 1, 0, ok;",
                "match.any.sync.b32 r3, a, 0xffffffff;"]
    elif op.startswith("shfl."):
        limit = "0x1800" if ".up." in op else "0x181f"
        body = []
        for i, (offset, control) in enumerate(product(("3", "b"), (limit, "c"))):
            body.extend([f"{op} r{i}|ok, a, {offset}, {control}, 0xffffffff;",
                         f"@!ok or.b32 r{i}, r{i}, 0x80000000;"])
    else:
        body = ["setp.ne.u32 voter, a, 0;"]
        for i, kind in enumerate(("uni", "any", "all")):
            body.extend([f"vote.sync.{kind}.pred ok, voter, 0xffffffff;",
                         f"selp.u32 r{i}, 1, 0, ok;"])
        body.append("vote.sync.ballot.b32 r3, voter, 0xffffffff;")
    instructions = "\n    ".join(body)
    return f""".visible .entry test_{index}(.param .u64 src, .param .u64 dst) {{
    .reg .u64 p, q;
    .reg .b32 i, r<4>;
    {registers}
    ld.param.u64 p, [src];
    ld.param.u64 q, [dst];
    mov.u32 i, %tid.x;
    mad.wide.u32 p, i, 16, p;
    mad.wide.u32 q, i, 16, q;
    {load}
    {instructions}
    st.global.v4.b32 [q], {{r0,r1,r2,r3}};
    ret;
}}"""


def low_precision():
    # Literal codes for 1.0, the least positive subnormal and max finite.
    # Midpoints exercise both even neighbors without a host FP8 library.
    for fmt, width, one, tiny, maximum, limit, ulp in (
        ("e2m1", 4, 2, 0.5, 7, 6, 0.5),
        ("e2m3", 8, 8, 0.125, 31, 7.5, 0.125),
        ("e3m2", 8, 12, 0.0625, 31, 28, 0.25),
        ("e4m3", 8, 56, 2**-9, 126, 448, 0.125),
        ("e5m2", 8, 60, 2**-16, 123, 57344, 0.25),
    ):
        sign = 1 << maximum.bit_length()

        def pair(high, low):
            return pack(f"b{2 * width}", (high << width) | low)

        values = [(1, -1, one, sign | one), (0.0, -0.0, 0, sign),
                  (tiny, -tiny, 1, sign | 1), (tiny/2, 1.5*tiny, 0, 2),
                  (1 + ulp/2, 1 + 1.5*ulp, one, one + 2),
                  (limit, -limit, maximum, sign | maximum),
                  (math.inf, -math.inf, maximum, sign | maximum)]
        for relu in ("", "relu."):
            vectors = [([pack("f32", a), pack("f32", b)], pair(x, 0 if relu and y & sign else y))
                       for a, b, x, y in values]
            if sign != 128:
                vectors.append(([pack("f32", math.nan), pack("f32", 0)], pair(maximum, 0)))
            yield f"cvt.rn.satfinite.{relu}{fmt}x2.f32", [32, 32], 2*width, vectors
        if sign == 128:
            vectors = [([struct.pack("<ee", b, a)], pair(x, y)) for a, b, x, y in values]
            yield f"cvt.rn.satfinite.{fmt}x2.f16x2", [32], 16, vectors
        # Exercise every finite code, including signed zeros and all
        # subnormals. Each is exactly representable as a binary16.
        fraction = int(fmt[-1])
        bias = one >> fraction
        vectors = []
        for code in range(maximum + 1):
            exponent, mantissa = divmod(code, 1 << fraction)
            significand = int(exponent != 0) + mantissa / (1 << fraction)
            value = math.ldexp(significand, max(1, exponent) - bias)
            vectors.append(([pair(code, sign | code)], struct.pack("<ee", -value, value)))
        yield f"cvt.rn.f16x2.{fmt}x2", [2*width], 32, vectors


def block_scales():
    # UE8M0 has no zero encoding. Code 0 is 2^-127, code 255 is NaN.
    for mode in ("rp", "rz"):
        up = mode == "rp"
        for sat in ("", "satfinite."):
            large = 254 if sat else 255
            values = [(0.0, -0.0, 0, 0), (2**-127, 2**-126, 0, 1),
                      (1.5 * 2**-127, 1.0, int(up), 127),
                      (0.5, -1.5, 126, 127 + up), (math.inf, math.nan, large, 255),
                      (1.5 * 2**127, 2**127, large if up else 254, 254)]
            op = f"cvt.{mode}.{sat}ue8m0x2"
            yield f"{op}.f32", [32, 32], 16, [
                ([pack("f32", a), pack("f32", b)], bytes([low, high]))
                for a, b, high, low in values
            ]
            yield f"{op}.bf16x2", [32], 16, [
                ([pack("bf16", b) + pack("bf16", a)], bytes([low, high]))
                for a, b, high, low in values
            ]
    yield "cvt.rn.bf16x2.ue8m0x2", [16], 32, [
        ([bytes([0, 255])], struct.pack("<HH", 0x0040, 0x7fff)),
        ([bytes([127, 254])], struct.pack("<HH", 0x3f80, 0x7f00)),
    ]


def atomics():
    for kind in ("u32", "s32", "u64", "s64", "b32", "b64", "b128",
                 "f32", "f64", "f16", "bf16", "f16x2", "bf16x2"):
        old = 5
        value = -3 if kind.startswith("s") else 3
        if kind == "b128":
            old |= 1 << 117
            value |= 1 << 93
        if kind.startswith("b") and not kind.startswith("bf"):
            results = {"exch": value, "cas": value}
            if kind != "b128":
                results.update({"and": old & value, "or": old | value, "xor": old ^ value})
        else:
            results = {} if kind == "s64" else {"add": old+value}
            if kind.startswith(("s", "u")):
                results.update({"min": min(old, value), "max": max(old, value)})
            if kind == "u32":
                results.update({"inc": 0, "dec": value})
        initial = pack(kind, old)
        width = len(initial)*8
        for op, new in results.items():
            operands = [initial, pack(kind, value)]
            if op == "cas":
                operands.insert(1, initial)
            vectors = [(operands, initial.ljust(16, b"\0") + pack(kind, new))]
            if op == "cas":
                vectors.append(([initial, pack(kind, value), pack(kind, 0)],
                                initial.ljust(16, b"\0") + initial))
            for space in ("global", "shared"):
                suffix = "noftz." if "f16" in kind else ""
                yield f"atom.{space}.{op}.{suffix}{kind}", [width]*len(operands), width, vectors


def vector_atomics(ptx94):
    # The two halves of each packed word must not share a comparison.
    a = [1, -3, -2, 4, 5, -6, 0, -2]
    b = [-5, 4, 3, -1, -2, 7, -1, -3]
    if ptx94:
        tiny = pack("u32", 1)
        yield "atom.cta.global.add.noftz.f32", [32, 32], 32, [
            ([tiny, tiny], tiny.ljust(16, b"\0") + pack("u32", 2))]
    for kind in ("f16", "bf16", "f32"):
        ops = {"add": operator.add}
        modifiers = ["noftz."]
        if kind == "f32":
            modifiers = ["", "noftz."] if ptx94 else [""]
        else:
            ops.update(min=min, max=max)
        for length in ((2, 4) if kind == "f32" else (2, 4, 8)):
            packed = length > 2 and kind != "f32"
            width = 32 if packed or kind == "f32" else 16
            words = length // 2 if packed else length
            suffix = f"v{words}.{kind}" + ("x2" if packed else "")

            def encode(values):
                return b"".join(pack(kind, x) for x in values[:length])

            inputs = [encode(a), encode(b)]
            for fn, operation in ops.items():
                result = encode(list(map(operation, a, b)))
                for op, scope, mod in product(("atom", "red"), ("cta", "gpu", "sys"), modifiers):
                    old = inputs[0] if op == "atom" else b""
                    name = f"{op}.{scope}.global.{fn}.{mod}{suffix}"
                    yield name, [width] * words, width, [(inputs, old.ljust(16, b"\0") + result)]


def registers(name, count):
    return "{" + ",".join(f"{name}{i}" for i in range(count)) + "}"


def vector_atomic_kernel(index, op, widths):
    count = len(widths)
    kind = f"v{count}.b{widths[0]}"
    values = registers("x", count)
    args, store = "", ""
    if op.startswith("atom."):
        args = values + ", "
        store = f"st.global.{kind} [q], {values};"
    return f""".visible .entry test_{index}(.param .u64 src, .param .u64 dst) {{
    .reg .u64 p, q;
    .reg .b{widths[0]} x<{count}>;
    ld.param.u64 p, [src];
    ld.param.u64 q, [dst];
    ld.global.{kind} {values}, [p];
    st.global.{kind} [q+16], {values};
    bar.sync 0;
    ld.global.{kind} {values}, [p+16];
    {op} {args}[q+16], {values};
    {store}
    ret;
}}"""


def quad_cases():
    # Every valid pair of input types. Use small exact powers of two
    # to distinguish the four byte positions and the two nibble layouts.
    formats = {"e4m3": (7, 3), "e5m2": (15, 2), "e2m3": (1, 3), "e3m2": (3, 2),
               "e2m1": (1, 1), "e2m1p4": (1, 1), "ue8m0": (127, 0)}

    def encode(fmt, values):
        bias, fraction = formats[fmt]
        word = 0
        for i, value in enumerate(values):
            bits = 0
            if value:
                mantissa, exponent = math.frexp(abs(value))
                bits = (exponent - 1 + bias) << fraction
                bits += round((mantissa * 2 - 1) * (1 << fraction))
                if value < 0:
                    bits |= 128
            if fmt == "e2m1p4":
                bits |= 0xf0
            word |= bits << (i * (4 if fmt == "e2m1" else 8))
        return pack("b16" if fmt == "e2m1" else "b32", word)

    results = {"add": [3, 1, 2, 2], "sub": [-1, 3, 6, 0],
               "mul": [2, 4, 4, 4], "fma": [4, 3, 2, 5]}
    for dst, op in product(("e4m3", "e5m2"), results):
        maximum, overflow = (126, 127) if dst == "e4m3" else (123, 124)
        for a, b in product(formats, formats if op in ("mul", "fma") else [None]):
            types = [a] + ([b] if b else []) + ([] if op == "mul" else [dst])
            inputs = [encode(a, [1, 2, 4, 1])]
            if b:
                inputs.append(encode(b, [2, 2, 1, 4]))
            if op != "mul":
                inputs.append(encode(dst, [2, -1, -2, 1]))
            fmt = ".".join(kind + "x4" for kind in [dst, a] + ([b] if b else []))
            for sat in ("", ".satfinite"):
                vectors = [(inputs, encode(dst, results[op]))]
                if op == "mul" and a == b == dst:
                    limit = maximum if sat else overflow
                    vectors.append(([bytes([maximum, maximum | 128])*2, encode(dst, [2]*4)],
                                    bytes([limit, limit | 128])*2))
                if op == "add" and a == dst:
                    # Both rounding midpoints around an odd significand, NaN and a subnormal.
                    one, half_ulp = (56, 24) if dst == "e4m3" else (60, 48)
                    vectors.append(([bytes([one, one + 1, 127, 1]), bytes([half_ulp]*2 + [1, 1])],
                                    bytes([one, one + 2, 127, 2])))
                if op == "fma" and a == b == dst:
                    # A rounded intermediate product would cancel to zero.
                    ulp = 1 / (1 << formats[dst][1])
                    xy = encode(dst, [1 + ulp]*4)
                    vectors.append(([xy, xy, encode(dst, [-1 - 2*ulp]*4)], encode(dst, [ulp*ulp]*4)))
                if op == "mul" and a == b == "ue8m0":
                    vectors.append(([bytes([0, 254, 255, 127]), bytes([254, 254, 127, 0])],
                                    bytes([encode(dst, [1])[0], maximum if sat else overflow, 127, 0])))
                widths = [16 if k == "e2m1" else 32 for k in types]
                yield f"{op}.rn{sat}.{fmt}", widths, 32, vectors


def matrix_cases():
    # PTX 8.7 figures 104, 105 and 107. Distinct row and column
    # patterns expose incorrect fragment order or transposition.
    raw = bytes((i * 37 + i // 16 * 7) & 255 for i in range(512))
    stored = bytearray(512)
    for lane in range(32):
        for reg in range(4):
            for byte in range(4):
                row = 8 * reg + 2 * (lane % 4) + byte % 2
                col = lane // 4 + 8 * (byte // 2)
                stored[row * 16 + col] = raw[lane * 16 + reg * 4 + byte]
    yield "stmatrix.sync.aligned.m16n8.x4.trans.shared.b8", [], 128, [([raw], stored)]
    for bits, fmt in ((8, "b8"), (6, "b8x16.b6x16_p32"), (4, "b8x16.b4x16_p64")):
        rows = []
        for start in range(0, 512, 16):
            word = int.from_bytes(raw[start:start+16], "little")
            rows.append(bytes(((word >> (i * bits)) & ((1 << bits) - 1)) << (2 if bits == 4 else 0)
                              for i in range(16)))
        for trans in (True, False):
            if not trans and bits == 8:
                continue
            shape = "m16n16.x2.trans" if trans else "m8n16.x4"
            out = bytearray()
            for lane in range(32):
                for reg in range(4):
                    r = (reg % 2) * 8 + lane // 4
                    c = lane % 4 * 4
                    if trans:
                        out.extend(rows[reg // 2 * 16 + c + j][r] for j in range(4))
                    else:
                        out.extend(rows[reg * 8 + lane // 4][c:c + 4])
            yield f"ldmatrix.sync.aligned.{shape}.shared.{fmt}", [], 128, [([raw], out)]


def matrix_kernel(index, op):
    regs = "{v0,v1,v2,v3}"
    load = op.startswith("ldmatrix")
    write = f"st.shared.v4.b32 [a], {regs}" if load else f"{op} [a], {regs}"
    read = f"{op} {regs}, [a]" if load else f"ld.shared.v4.b32 {regs}, [a]"
    return f""".visible .entry test_{index}(.param .u64 src, .param .u64 dst) {{
    .shared .align 16 .b8 tile[512];
    .reg .b32 i, a, v<4>;
    .reg .u64 p, q;
    ld.param.u64 p, [src];
    ld.param.u64 q, [dst];
    mov.u32 i, %tid.x;
    mad.wide.u32 p, i, 16, p;
    mad.wide.u32 q, i, 16, q;
    mov.u32 a, tile;
    mad.lo.u32 a, i, 16, a;
    ld.global.v4.b32 {regs}, [p];
    {write};
    bar.sync 0;
    {read};
    st.global.v4.b32 [q], {regs};
    ret;
}}"""


def barrier_cases():
    # All three phases must finish. The first drops two participants
    # and the second expects an additional transfer before completion.
    for op in ("arrive_drop", "arrive_drop.expect_tx"):
        yield op, [32], 32, [([pack("u32", 2)], pack("u32", 7))]


def barrier_kernel(index, op):
    if op == "arrive_drop":
        first = "mbarrier.arrive_drop.shared.b64 state, [a], n;"
    else:
        first = """mbarrier.arrive_drop.expect_tx.shared.b64 state, [a], n;
    mbarrier.complete_tx.shared.b64 [a], n;
    mbarrier.arrive_drop.shared.b64 state, [a];"""
    return f""".visible .entry test_{index}(.param .u64 src, .param .u64 dst) {{
    .shared .align 8 .b64 a;
    .reg .u64 p, q, state;
    .reg .u32 n, r;
    .reg .pred ok;
    ld.param.u64 p, [src];
    ld.param.u64 q, [dst];
    ld.global.u32 n, [p];
    mbarrier.init.shared.b64 [a], 4;
    {first}
    mbarrier.arrive.shared.b64 state, [a], n;
    mbarrier.test_wait.parity.shared.b64 ok, [a], 0;
    selp.u32 r, 1, 0, ok;
    mbarrier.arrive.expect_tx.shared.b64 state, [a], n;
    mbarrier.arrive.shared.b64 state, [a];
    mbarrier.complete_tx.shared.b64 [a], n;
    mbarrier.test_wait.parity.shared.b64 ok, [a], 1;
    @ok or.b32 r, r, 2;
    mbarrier.arrive.shared.b64 state, [a], n;
    mbarrier.test_wait.parity.shared.b64 ok, [a], 0;
    @ok or.b32 r, r, 4;
    st.global.u32 [q], r;
    ret;
}}"""


def async_copy_cases():
    # Each lane writes four 16-byte rows. Exercise every legal partial
    # length, a fixed tail and an ignored source at an invalid address.
    raw = bytes(i % 251 + 1 for i in range(33 * 16))
    expected = bytearray()
    for lane in range(32):
        row = raw[16 * (lane + 1):16 * (lane + 2)]
        for size, used in ((4, lane % 4), (4, 1), (8, lane % 8), (16, lane % 16),
                           (16, 13), (16, 16 if lane < 16 else 0)):
            expected.extend(row[:used].ljust(size, b"\0"))
    yield "cp.async", [], 512, [([raw], bytes(expected))]


def async_copy_kernel(index):
    # Poison the destination to distinguish zero filling from a skipped copy.
    poison = "\n    ".join(f"st.shared.v4.b32 [a+{i}], {{t,t,t,t}};" for i in range(0, 64, 16))
    read = "\n    ".join(f"ld.shared.v4.b32 {{v0,v1,v2,v3}}, [a+{i}];\n    "
                         f"st.global.v4.b32 [q+{i}], {{v0,v1,v2,v3}};" for i in range(0, 64, 16))
    return f""".visible .entry test_{index}(.param .u64 src, .param .u64 dst) {{
    .shared .align 16 .b8 tile[2048];
    .reg .u64 p, q, source, policy;
    .reg .b32 a, i, t, n4, n8, n16, v<4>;
    .reg .pred skip;
    ld.param.u64 p, [src];
    ld.param.u64 q, [dst];
    createpolicy.range.global.L2::evict_last.L2::evict_first.b64 policy, [p], 0x80, 0x100;
    mov.u32 i, %tid.x;
    mad.wide.u32 p, i, 16, p;
    mad.wide.u32 q, i, 64, q;
    mov.u32 a, tile;
    mad.lo.u32 a, i, 64, a;
    mov.b32 t, -1;
    {poison}
    bar.sync 0;
    and.b32 n4, i, 3;
    and.b32 n8, i, 7;
    and.b32 n16, i, 15;
    setp.ge.u32 skip, i, 16;
    selp.u64 source, 0, p, skip;
    cp.async.ca.shared.global.L2::64B [a], [p+16], 4, n4;
    cp.async.ca.shared.global.L2::cache_hint [a+4], [p+16], 4, 1, policy;
    cp.async.ca.shared.global.L2::256B [a+8], [p+16], 8, n8;
    cp.async.cg.shared.global.L2::64B [a+16], [p+16], 16, n16;
    cp.async.ca.shared.global.L2::128B [a+32], [p+16], 16, 13;
    cp.async.cg.shared.global.L2::256B [a+48], [source+16], 16, skip;
    cp.async.commit_group;
    cp.async.wait_group 0;
    {read}
    ret;
}}"""


def scoped_memory():
    # Store the widened value and its original-width representation.
    # Signed loads must preserve their upper bits even after a narrow store.
    for scope, kind in product(("cta", "gpu", "sys"), ("s8", "u8", "s16", "u16")):
        n = int(kind[1:]) // 8
        raw = bytes([0x9b, 0xed][:n])
        ext = int.from_bytes(raw, "little", signed=kind.startswith("s"))
        yield f"ld.relaxed.{scope}.global.{kind}", [], 32, [
            ([raw], struct.pack("<i", ext).ljust(16, b"\0") + raw)]


def scoped_kernel(index, op):
    return f""".visible .entry test_{index}(.param .u64 src, .param .u64 dst) {{
    .reg .u64 p,q;
    .reg .b32 x;
    ld.param.u64 p,[src];
    ld.param.u64 q,[dst];
    {op} x,[p];
    st.global.b32 [q],x;
    st{op[2:]} [q+16],x;
    ret;
}}"""


def warp_products():
    # Each group of four threads supplies a row of A and a column of
    # B. Exercise every lane with a different, exactly representable dot.
    for t in ("f16", "bf16", "e4m3", "e5m2", "s8", "u8"):
        width = 2 if t in ("f16", "bf16") else 4
        depth = 8 * width
        inputs, outputs = bytearray(), bytearray()

        def element(i, j):
            n = ((i + 1) * (j + 3) + j // 3) % 5 - 2
            return abs(n) if t == "u8" else n

        def word(row, start):
            data = bytearray()
            for k in range(start, start + width):
                x = element(row, k)
                if width == 2:
                    data.extend(pack(t, x))
                elif t in ("s8", "u8"):
                    data.append(x & 255)
                else:
                    sign, one, two = (128, 56 if t == "e4m3" else 60, 64)
                    data.append((sign if x < 0 else 0) | (0, one, two)[abs(x)])
            return data

        result = "s32" if t in ("s8", "u8") else "f32"
        for lane in range(32):
            row, group = divmod(lane, 4)
            for col in (group, group + 4):
                inputs += word(row, col * width)
                inputs += word(row + 8, col * width)
            for col in (group, group + 4):
                inputs += word(row + 16, col * width)
            inputs += bytes(8)
            for i in (row, row + 8):
                for j in (2 * group, 2 * group + 1):
                    dot = sum(element(i, k) * element(j + 16, k) for k in range(depth))
                    outputs += pack(result, dot)
        op = f"mma.sync.aligned.m16n8k{depth}.row.col.{result}.{t}.{t}.{result}"
        yield op, [], 128, [([inputs], bytes(outputs))]


def sparse_products():
    # PTX 8.7 figures 117-126. Vary both the metadata lanes and
    # each row's positions so reading a neighboring half cannot pass.
    for kind, out in (("f16", "f16"), ("f16", "f32"), ("bf16", "f32"), ("tf32", "f32")):
        pack_size = 1 if kind == "tf32" else 2
        fmt = "f32" if kind == "tf32" else kind

        def values(row, start):
            return b"".join(pack(fmt, element(row, start + k)) for k in range(pack_size))

        def element(row, k):
            return (row * 3 + k * 5 + row * k // 7) % 9 - 4

        def nibble(row, k):
            options = (4, 14) if kind == "tf32" else (4, 8, 9, 12, 13, 14)
            return options[(row * 3 + k + row // 8 + k // 3) % len(options)]

        def dot(row, col):
            total = 0
            for k in range(depth // 2):
                index = nibble(row, k // pack_size)
                offset = (index >> 1) & 1 if kind == "tf32" else (index >> (2 * (k % 2))) & 3
                pos = k // pack_size * 2 * pack_size + offset
                total += element(row, k) * element(col + 16, pos)
            return pack(out, total)

        for regs in (2, 4):
            depth = regs * 4 * pack_size
            op = (f"mma.sp::ordered_metadata.sync.aligned.m16n8k{depth}"
                  f".row.col.{out}.{kind}.{kind}.{out}")
            for selector in range(8 // regs):
                data, result = bytearray(), bytearray()
                for lane in range(32):
                    row, group = divmod(lane, 4)
                    for j in range(4):
                        data += values(row + 8 * (j % 2), (group + 4 * (j // 2)) * pack_size)
                    for j in range(4):
                        data += values(row + 16, (group + 4 * j) * pack_size)
                    index = group - selector * (regs // 2)
                    bits = 0
                    if 0 <= index < regs // 2:
                        for j in range(8):
                            bits |= nibble(row + 8 * (j // 4), 4 * index + j % 4) << (4 * j)
                    data += pack("u32", bits) + bytes(12)
                    for i in (row, row + 8):
                        for j in (group * 2, group * 2 + 1):
                            result += dot(i, j)
                yield f"{op} {selector}", [32] * regs, 64 if out == "f16" else 128, [
                    ([bytes(data)], bytes(result))]


def mma_kernel(index, op, widths, result):
    # A and B occupy one 16-byte slot each. Sparse MMA adds a
    # metadata slot and selects one lane or lane pair from each quad.
    a, b = 4, 2
    stride, load, extra = 32, "", ""
    if op.startswith("mma.sp"):
        op, selector = op.split()
        a = b = len(widths)
        stride, load, extra = 48, "ld.global.b32 m,[p+32];", f", m, {selector}"
    width = result // 32
    out = registers("c", width)
    return f""".visible .entry test_{index}(.param .u64 src, .param .u64 dst) {{
    .reg .u64 p,q;
    .reg .b32 a<4>, b<4>, c<4>, m, t;
    ld.param.u64 p,[src];
    ld.param.u64 q,[dst];
    mov.u32 t,%tid.x;
    mad.wide.u32 p,t,{stride},p;
    mad.wide.u32 q,t,{result // 8},q;
    ld.global.v{a}.b32 {registers("a", a)},[p];
    ld.global.v{b}.b32 {registers("b", b)},[p+16];
    {load}
    mov.b32 c0,0;
    mov.b32 c1,0;
    mov.b32 c2,0;
    mov.b32 c3,0;
    {op} {out}, {registers("a", a)}, {registers("b", b)}, {out}{extra};
    st.global.v{width}.b32 [q],{out};
    ret;
}}"""


def special_math():
    # Exact points in the domains of the approximate instructions.
    for op, cases in (
        ("ex2", [(-3, 0.125), (0, 1), (8, 256)]),
        ("lg2", [(0.25, -2), (1, 0), (128, 7)]),
        ("rcp", [(-4, -0.25), (2, 0.5)]),
        ("rsqrt", [(16, 0.25), (1, 1)]),
        ("sin", [(0, 0)]), ("cos", [(0, 1)]), ("tanh", [(0, 0), (-0., -0.)]),
    ):
        yield f"{op}.approx.f32", [32], 32, [
            ([pack("f32", a)], pack("f32", b)) for a, b in cases]


def four_results_per_lane(op):
    # Saturated FP conversions try all rounding directions in one kernel.
    # Integer narrowing has a single result and uses the scalar template.
    return op.startswith(("shfl.sync.", "vote.sync.", "match.any.sync.")) or (
        op.startswith("cvt.sat.") and ".f" in op)


def probe_lanes(op):
    warp = ("redux.sync.", "ldmatrix.", "stmatrix.", "mma.", "cp.async")
    return 32 if four_results_per_lane(op) or op.startswith(warp) else 1


def mismatch(op, actual, expected):
    if len(actual) != len(expected):
        return f"got {len(actual)} bytes, expected {len(expected)}"
    offset = next(i for i, (a, b) in enumerate(zip(actual, expected)) if a != b)
    if four_results_per_lane(op):
        lane, slot = divmod(offset // 4, 4)
        if op.startswith("cvt."):
            variant = tuple(ROUND_INT)[slot]
        elif op.startswith("shfl."):
            variant = ("imm/imm", "imm/reg", "reg/imm", "reg/reg")[slot]
        elif op.startswith("match."):
            variant = ("any64", "all64", "predicate", "any32")[slot]
        else:
            variant = ("uni", "any", "all", "ballot")[slot]
        word = offset & ~3
        got, = struct.unpack_from("<I", actual, word)
        want, = struct.unpack_from("<I", expected, word)
        return f"lane {lane} {variant} got {got:#010x}, expected {want:#010x}"
    return f"byte {offset} got {actual[offset]:#04x}, expected {expected[offset]:#04x}"


def kernel(index, op, widths, result):
    if four_results_per_lane(op):
        return warp_kernel(index, op, widths)
    if op.startswith(("atom.", "red.")) and ".v" in op:
        return vector_atomic_kernel(index, op, widths)
    if op.startswith("ld.relaxed."):
        return scoped_kernel(index, op)
    if op == "cp.async":
        return async_copy_kernel(index)
    if op.startswith("mma."):
        return mma_kernel(index, op, widths, result)
    if op.startswith("arrive_drop"):
        return barrier_kernel(index, op)
    if op.startswith(("ldmatrix.", "stmatrix.")):
        return matrix_kernel(index, op)
    if op.startswith("redux.sync."):
        return f""".visible .entry test_{index}(.param .u64 src, .param .u64 dst) {{
    .reg .u64 p, q;
    .reg .b32 i, v;
    ld.param.u64 p, [src];
    ld.param.u64 q, [dst];
    mov.u32 i, %tid.x;
    mad.wide.u32 p, i, 4, p;
    mad.wide.u32 q, i, 4, q;
    ld.global.b32 v, [p];
    {op} v, v, 0xffffffff;
    st.global.b32 [q], v;
    ret;
}}"""
    if op == "wide":
        return f""".visible .entry test_{index}(.param .u64 src, .param .u64 dst) {{
    .reg .u64 p, q;
    .reg .b32 x<8>;
    ld.param.u64 p, [src];
    ld.param.u64 q, [dst];
    ld.global.v8.b32 {{x0,x1,x2,x3,x4,x5,x6,x7}}, [p+32];
    add.u32 x0, x0, 17;
    add.u32 x4, x4, 23;
    st.global.v8.b32 [q], {{x4,x5,x6,x7,x0,x1,x2,x3}};
    ret;
}}"""
    lines = [f".visible .entry test_{index}(.param .u64 src, .param .u64 dst) {{",
             ".reg .u64 p, q;", f".reg .b{result} r;"]
    inputs = [f"x{i}" for i in range(len(widths))]
    lines.extend(f".reg .b{width} {reg};" for reg, width in zip(inputs, widths))
    shared = op.startswith("atom.shared")
    if shared:
        lines.append(f".shared .align 16 .b{result} a;")
    if op.startswith("pack."):
        lines.append(".reg .s32 i<4>;")
    if op.startswith(("setp.", "selp.")):
        lines.append(".reg .pred first, second;")
    lines.extend(["ld.param.u64 p, [src];", "ld.param.u64 q, [dst];"])
    for i, width in enumerate(widths):
        lines.append(f"ld.global.b{width} x{i}, [p+{i*16}];")
    if op.startswith("atom."):
        space, address = ("shared", "[a]") if shared else ("global", "[q+16]")
        lines.append(f"st.{space}.b{result} {address}, x0;")
        lines.append("bar.sync 0;")
        inputs[0] = address
    if op.startswith("pack."):
        _, mode, kind = op.split(".")
        lines.extend(f"cvt.{mode}.s32.f32 i{i}, x{i};" for i in range(4))
        lines.extend([f"cvt.pack.sat.{kind}.s32.b32 r, i3, i2, 0;",
                      f"cvt.pack.sat.{kind}.s32.b32 r, i1, i0, r;"])
    elif op.startswith("ld.global."):
        lines.append(f"{op} r, [p];")
    elif op.startswith("selp."):
        lines.extend(["setp.ne.s32 first, x2, 0;", f"{op[5:]}.f32 r, x0;",
                      "selp.f32 r, r, x1, first;"])
    elif op.startswith("setp."):
        lines.extend([f"{op} first|second, x0, x1;", "selp.b32 r, 1, 0, first;",
                      "@second add.u32 r, r, 2;"])
    else:
        lines.append(f"{op} r, {', '.join(inputs)};")
    lines.append(f"st.global.b{result} [q], r;")
    if shared:
        lines.extend(["bar.sync 0;", f"ld.shared.b{result} r, [a];",
                      f"st.global.b{result} [q+16], r;"])
    return "\n".join(lines + ["ret;", "}"])


def cli_runner(tool, image, directory):
    src, dst = directory / "input", directory / "output"

    def run(entry, lanes, data, size):
        src.write_bytes(data)
        subprocess.run([tool, image, "--run", entry, "--block", str(lanes),
                        "--arg", f"in={src}", "--arg", f"out={size}:{dst}"], timeout=10, check=True)
        return dst.read_bytes()

    return contextlib.nullcontext(run)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    parser.add_argument("--ptxas", default="ptxas")
    parser.add_argument("--ptx9", action="store_true", help="also check CUDA 13 vector loads and stores")
    parser.add_argument("--ptx94", action="store_true", help="include PTX 9.4 packed FP8 arithmetic")
    parser.add_argument("--driver", help="run through this libcuda.so.1 instead of aemu-cuda")
    files = parser.add_mutually_exclusive_group()
    files.add_argument("--record", type=Path, help="save CUBIN and outputs in a new directory")
    files.add_argument("--replay", type=Path, help="reuse a recorded CUBIN and compare all output bytes")
    args = parser.parse_args()
    version = "9.4" if args.ptx94 else "9.0" if args.ptx9 else "8.7"
    if args.replay:
        capture = json.loads((args.replay / "results.json").read_text())
        version = capture["ptx"]
    probes = [*cases(), *special_math(), *scoped_memory(), *warp_products(), *matrix_cases(),
              *barrier_cases(), *half_arithmetic(), *packed_halves(), *warp_reductions(), *warp_cases(),
              *low_precision(), *block_scales(), *atomics(), *packed_cases(version != "8.7")]
    if version == "9.4":
        probes.extend(quad_cases())
    probes.extend(vector_atomics(version == "9.4"))
    probes.extend(sparse_products())
    probes.extend(scalar_cases())
    probes.extend(scalar_probes())
    probes.extend(conversion_cases())
    probes.extend(async_copy_cases())
    header = f".version {version}\n.target sm_100a\n.address_size 64\n"
    source = header + "\n".join(kernel(i, *probe[:3]) for i, probe in enumerate(probes))
    with tempfile.TemporaryDirectory() as work:
        directory = Path(work)
        image = (args.replay or directory) / "isa.cubin"
        if not args.replay:
            ptx = directory / "isa.ptx"
            ptx.write_text(source)
            subprocess.run([args.ptxas, "-arch=sm_100a", ptx, "-o", image], check=True)
        # Include the CUBIN, PTX and ordered input bytes to detect stale traces.
        digest = hashlib.sha256(image.read_bytes())
        digest.update(source.encode())
        jobs = []
        for i, (op, _, _, vectors) in enumerate(probes):
            lanes = probe_lanes(op)
            for inputs, expected in vectors:
                data = b"".join(x.ljust(16, b"\0") for x in inputs)
                digest.update(struct.pack("<III", i, lanes, len(data)))
                digest.update(data)
                jobs.append((f"test_{i}", op, lanes, data, expected.ljust(32, b"\0")))
        if args.replay and (capture["sha256"] != digest.hexdigest() or len(capture["outputs"]) != len(jobs)):
            raise SystemExit("Probe definitions, inputs or CUBIN differ from this record")
        capacity = max(max(len(data), len(out)) for _, _, _, data, out in jobs)
        runner = (driver_runner(args.driver, image, capacity) if args.driver else
                  cli_runner(args.build_dir / "aemu-cuda", image, directory))
        outputs = []
        failures = 0
        with runner as run:
            for index, (entry, op, lanes, data, expected) in enumerate(jobs):
                try:
                    actual = run(entry, lanes, data, len(expected))
                except (RuntimeError, subprocess.SubprocessError) as error:
                    raise SystemExit(f"{entry} {op} case {index} failed: {error}") from error
                outputs.append(actual.hex())
                reference = bytes.fromhex(capture["outputs"][index]) if args.replay else expected
                if actual != reference:
                    print(f"{entry} {op} case {index} {mismatch(op, actual, reference)}")
                    failures += 1
        if args.record:
            args.record.mkdir(parents=True)
            (args.record / image.name).write_bytes(image.read_bytes())
            (args.record / "results.json").write_text(json.dumps({
                "ptx": version, "sha256": digest.hexdigest(), "outputs": outputs}))
        if failures:
            raise SystemExit(f"{failures} of {len(jobs)} comparisons failed")
    kind = "replay" if args.replay else "host"
    print(f"SM100a: {len(probes)} PTX probes, {len(jobs)} {kind} comparisons passed")


if __name__ == "__main__":
    main()
