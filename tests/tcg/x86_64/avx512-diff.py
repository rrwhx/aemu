#!/usr/bin/env python3
"""Compare AVX-512 register instruction forms against a Bochs Skylake-X CPU."""

import argparse
from bisect import bisect_right
from fractions import Fraction
import math
import os
from pathlib import Path
import random
import sys
import re
import shlex
import struct
import subprocess

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]


def assembly_cases():
    moves = "vmovdqa32 vmovdqa64 vmovdqu8 vmovdqu16 vmovdqu32 vmovdqu64"
    binary = """
        vpaddb vpaddw vpaddd vpaddq vpsubb vpsubw vpsubd vpsubq
        vpaddsb vpaddsw vpaddusb vpaddusw vpsubsb vpsubsw vpsubusb vpsubusw
        vpandd vpandq vpandnd vpandnq vpord vporq vpxord vpxorq
        vpavgb vpavgw vpminub vpminsw vpmaxub vpmaxsw vpmullw vpmulhuw vpmulhw
    """
    for width, vector_bytes in (("xmm", 16), ("ymm", 32), ("zmm", 64)):
        for op in ("vpbroadcastmb2q", "vpbroadcastmw2d"):
            yield f"{op} {width}31, k1"
        for mask in ("", "{k1}", "{k1}{z}"):
            dst = f"{width}31{mask}"
            for op in moves.split():
                yield f"{op} {dst}, {width}18"
                yield f"{op} {dst}, [rdi]"
            for op in binary.split():
                yield f"{op} {dst}, {width}18, {width}27"
                yield f"{op} {dst}, {width}18, [rdi]"
                if op[-1] in "dq":
                    lane, size = (4, "dword") if op.endswith("d") else (8, "qword")
                    yield f"{op} {dst}, {width}18, {size} ptr [rdi]{{1to{vector_bytes // lane}}}"
            for op in ("vpconflict", "vplzcnt"):
                for lane, suffix, size in ((4, "d", "dword"), (8, "q", "qword")):
                    yield f"{op}{suffix} {dst}, {width}18"
                    yield f"{op}{suffix} {dst}, [rdi]"
                    yield f"{op}{suffix} {dst}, {size} ptr [rdi]{{1to{vector_bytes // lane}}}"


def mask_cases():
    for width, ptr, bits in zip("bwdq", ("byte", "word", "dword", "qword"), (8, 16, 32, 64)):
        for op in ("kand", "kandn", "kor", "kxor", "kxnor", "kadd"):
            yield f"{op}{width} k3, k1, k2"
        for op in ("kortest", "ktest"):
            yield f"{op}{width} k1, k2"
            yield f"{op}{width} k2, k1"
        yield f"knot{width} k3, k1"
        for op in ("kshiftl", "kshiftr"):
            for count in (0, bits - 1, bits, 255):
                yield f"{op}{width} k3, k1, {count}"
        gpr = "r9" if width == "q" else "r9d"
        yield f"kmov{width} k3, k1"
        yield f"kmov{width} k3, {ptr} ptr [rdi]"
        yield f"kmov{width} {ptr} ptr [rdi], k1"
        yield f"kmov{width} k3, {gpr}"
        yield f"kmov{width} {gpr}, k1"
    for widths in ("bw", "wd", "dq"):
        yield f"kunpck{widths} k3, k1, k2"
    for width, vector_bytes in (("xmm", 16), ("ymm", 32), ("zmm", 64)):
        for kind in "bwdq":
            for reg in (18, 27):
                yield f"vpmov{kind}2m k3, {width}{reg}"
        for mask in ("", "{k1}"):
            for suffix, lane, size in (("b", 1, "byte"), ("w", 2, "word"),
                                       ("d", 4, "dword"), ("q", 8, "qword")):
                operands = [f"{width}27", "[rdi]"]
                if lane >= 4:
                    operands.append(f"{size} ptr [rdi]{{1to{vector_bytes // lane}}}")
                for src in operands:
                    for name in ("vpcmpeq", "vpcmpgt", "vptestm", "vptestnm"):
                        yield f"{name}{suffix} k3{mask}, {width}18, {src}"
                    for name in ("vpcmp", "vpcmpu"):
                        for imm in range(8):
                            yield f"{name}{suffix} k3{mask}, {width}18, {src}, {imm}"
            for suffix, lane, size in (("ps", 4, "dword"), ("pd", 8, "qword")):
                for src in (f"{width}27", "[rdi]", f"{size} ptr [rdi]{{1to{vector_bytes // lane}}}"):
                    for imm in (0, 1, 3, 5, 12, 17, 27, 31):
                        yield f"vcmp{suffix} k3{mask}, {width}18, {src}, {imm}"
    for suffix, width in (("ps", "zmm"), ("pd", "zmm"), ("ss", "xmm"), ("sd", "xmm")):
        for imm in range(32):
            yield f"vcmp{suffix} k3{{k1}}, {width}18, {width}27, {{sae}}, {imm}"
            if width == "xmm":
                yield f"vcmp{suffix} k3{{k1}}, xmm18, xmm27, {imm}"
                yield f"vcmp{suffix} k3{{k1}}, xmm18, [rdi], {imm}"
    for kind in ("ss", "sd"):
        for op in ("vcomi", "vucomi"):
            for src in ("xmm27", "xmm27, {sae}", "xmm18", "[rdi]"):
                yield f"{op}{kind} xmm18, {src}"
    for op, reg in (("vmovd", "r9d"), ("vmovq", "r9")):
        yield f"{op} {reg}, xmm27"
    for op, reg in (("vpextrb", "r9d"), ("vpextrw", "r9d"), ("vpextrd", "r9d"),
                    ("vpextrq", "r9"), ("vextractps", "r9d")):
        for imm in (0, 1, 7, 255):
            yield f"{op} {reg}, xmm18, {imm}"
    # GAS prefers the C5 encoding for the register destination.
    yield ".byte 0x62,0xc3,0x7d,0x08,0x15,0xd1,0x05 # vpextrw r9d, xmm18, 5"
    for kind, size in (("ss", "dword"), ("sd", "qword")):
        for sign in ("si", "usi"):
            for reg in ("r9d", "r9"):
                for op in ("vcvt", "vcvtt"):
                    name = f"{op}{kind}2{sign}"
                    yield f"{name} {reg}, xmm27"
                    yield f"{{evex}} {name} {reg}, {size} ptr [rdi]"
                    rounding = ("sae",) if op == "vcvtt" else ("rn-sae", "rd-sae", "ru-sae", "rz-sae")
                    for rc in rounding:
                        yield f"{name} {reg}, xmm18, {{{rc}}}"


def float_cases():
    operations = ("add", "sub", "mul", "div", "min", "max", "sqrt")
    fused = ("fmadd", "fmsub", "fnmadd", "fnmsub")
    for width, n in (("xmm", 16), ("ymm", 32), ("zmm", 64)):
        for kind, element, size in (("ps", 4, "dword"), ("pd", 8, "qword")):
            for mask in ("", "{k1}", "{k1}{z}"):
                dst = f"{width}31{mask}"
                for move in ("movu", "mova"):
                    yield f"v{move}{kind} {dst}, {width}18"
                    yield f"v{move}{kind} {dst}, [rdi]"
                for op in (*operations, "and", "andn", "or", "xor"):
                    src = "" if op == "sqrt" else f"{width}18, "
                    yield f"v{op}{kind} {dst}, {src}{width}27"
                    yield f"v{op}{kind} {dst}, {src}[rdi]"
                    yield f"v{op}{kind} {dst}, {src}{size} ptr [rdi]{{1to{n // element}}}"
                for op in (*fused, "fmaddsub", "fmsubadd"):
                    for order in (132, 213, 231):
                        yield f"v{op}{order}{kind} {dst}, {width}18, {width}27"
                        yield f"v{op}{order}{kind} {dst}, {width}18, [rdi]"
                        yield f"v{op}{order}{kind} {dst}, {width}18, {size} ptr [rdi]{{1to{n // element}}}"
    for kind, width in (("ps", "zmm"), ("pd", "zmm"), ("ss", "xmm"), ("sd", "xmm")):
        for op in operations:
            src = "" if op == "sqrt" and kind in ("ps", "pd") else f"{width}18, "
            if kind in ("ss", "sd"):
                yield f"v{op}{kind} xmm31{{k1}}, {src}xmm27"
                yield f"v{op}{kind} xmm31{{k1}}{{z}}, {src}[rdi]"
            modes = ("sae",) if op in ("min", "max") else ("rn-sae", "rd-sae", "ru-sae", "rz-sae")
            for rounding in modes:
                yield f"v{op}{kind} {width}31{{k1}}{{z}}, {src}{width}27, {{{rounding}}}"
        for op in (*fused, "fmaddsub", "fmsubadd") if width == "zmm" else fused:
            for order in (132, 213, 231):
                if width == "xmm":
                    yield f"v{op}{order}{kind} xmm31{{k1}}, xmm18, xmm27"
                    yield f"v{op}{order}{kind} xmm31{{k1}}{{z}}, xmm18, [rdi]"
                for rounding in ("rn-sae", "rd-sae", "ru-sae", "rz-sae"):
                    yield f"v{op}{order}{kind} {width}31{{k1}}{{z}}, {width}18, {width}27, {{{rounding}}}"


def encode(cases, work):
    source = [".text", ".intel_syntax noprefix"]
    for i, insn in enumerate(cases):
        symbol = f"test_{i}"
        source.extend((f"{symbol}:", insn, f".size {symbol}, . - {symbol}"))
    subprocess.run(["as", "--64", "-o", "instructions.o", "-"], cwd=work,
                   input="\n".join(source) + "\n", text=True, check=True)
    subprocess.run(["objcopy", "-O", "binary", "-j", ".text", "instructions.o", "text.bin"],
                   cwd=work, check=True)
    symbols = subprocess.check_output(["nm", "--format=posix", "-S", "instructions.o"], cwd=work, text=True)
    text = (work / "text.bin").read_bytes()
    by_index = {}
    for line in symbols.splitlines():
        symbol, _, offset, size = line.split()
        start, length = int(offset, 16), int(size, 16)
        by_index[int(symbol.removeprefix("test_"))] = text[start:start + length]
    return [by_index[i] for i in range(len(cases))]


def store_cases():
    for width in ("xmm", "ymm", "zmm"):
        for mask in ("", "{k1}"):
            for op in "vmovdqa32 vmovdqa64 vmovdqu8 vmovdqu16 vmovdqu32 vmovdqu64 vmovaps vmovapd vmovups vmovupd".split():
                yield f"{op} [rdi]{mask}, {width}27"
        for op in ("vmovntdq", "vmovntpd", "vmovntps"):
            yield f"{op} [rdi], {width}27"
    for op in ("vmovss", "vmovsd"):
        for mask in ("", "{k1}"):
            yield f"{op} [rdi]{mask}, xmm27"
    for op in ("vmovhpd", "vmovhps", "vmovlpd", "vmovlps", "vmovq", "vmovd"):
        yield f"{op} [rdi], xmm27"
    for op in ("vpextrb", "vpextrw", "vpextrd", "vpextrq", "vextractps"):
        for imm in (0, 1, 7, 255):
            yield f"{op} [rdi], xmm18, {imm}"


def scalar_move_cases():
    for op in ("vmovss", "vmovsd"):
        for mask in ("", "{k1}", "{k1}{z}"):
            yield f"{op} xmm31{mask}, xmm18, xmm27"
            yield f"{op} xmm31{mask}, [rdi]"
    for op in ("vmovhpd", "vmovhps", "vmovlpd", "vmovlps"):
        yield f"{op} xmm31, xmm18, [rdi]"
    for op in ("vmovhlps", "vmovlhps"):
        yield f"{op} xmm31, xmm18, xmm27"
    for op, reg in (("vmovd", "r9d"), ("vmovq", "r9")):
        yield f"{op} xmm31, [rdi]"
        yield f"{op} xmm31, {reg}"
    yield "vmovq xmm31, xmm27"
    for width in ("xmm", "ymm", "zmm"):
        yield f"vmovntdqa {width}31, [rdi]"
    for op, reg in (("vpinsrb", "r9d"), ("vpinsrw", "r9d"), ("vpinsrd", "r9d"),
                    ("vpinsrq", "r9"), ("vinsertps", "xmm27")):
        for imm in (0, 1, 7, 0x90, 255):
            yield f"{op} xmm31, xmm18, {reg}, {imm}"
            yield f"{op} xmm31, xmm18, [rdi], {imm}"


def scalar_convert_cases():
    for op in ("vcvtss2sd", "vcvtsd2ss"):
        for mask in ("", "{k1}", "{k1}{z}"):
            for src in ("xmm27", "[rdi]"):
                yield f"{op} xmm31{mask}, xmm18, {src}"
        rounding = ("sae",) if op == "vcvtss2sd" else ("rn-sae", "rd-sae", "ru-sae", "rz-sae")
        for rc in rounding:
            yield f"{op} xmm31{{k1}}{{z}}, xmm18, xmm27, {{{rc}}}"
    for kind in ("ss", "sd"):
        for sign in ("si", "usi"):
            name = f"vcvt{sign}2{kind}"
            for size, reg in (("dword", "r9d"), ("qword", "r9")):
                yield f"{name} xmm31, xmm18, {reg}"
                yield f"{name} xmm31, xmm18, {size} ptr [rdi]"
                for rc in ("rn-sae", "rd-sae", "ru-sae", "rz-sae"):
                    yield f"{name} xmm31, xmm18, r9, {{{rc}}}"


def packed_convert_cases(stores=False):
    operations = (
        (2, 4, "", "vcvtph2ps"),
        (4, 8, "sae", "vcvtps2pd"),
        (4, 8, "", "vcvtdq2pd vcvtudq2pd"),
        (4, 8, "round", "vcvtps2qq vcvtps2uqq"),
        (4, 8, "sae", "vcvttps2qq vcvttps2uqq"),
        (4, 4, "round", "vcvtdq2ps vcvtudq2ps vcvtps2dq vcvtps2udq"),
        (4, 4, "sae", "vcvttps2dq vcvttps2udq"),
        (8, 4, "round", "vcvtpd2ps vcvtpd2dq vcvtpd2udq vcvtqq2ps vcvtuqq2ps"),
        (8, 4, "sae", "vcvttpd2dq vcvttpd2udq"),
        (8, 8, "round", "vcvtqq2pd vcvtuqq2pd vcvtpd2qq vcvtpd2uqq"),
        (8, 8, "sae", "vcvttpd2qq vcvttpd2uqq"),
    )
    vector_name = {16: "xmm", 32: "ymm", 64: "zmm"}
    ptr_name = {8: "qword", 16: "xmmword", 32: "ymmword", 64: "zmmword"}
    masks = ("", "{k1}") if stores else ("", "{k1}", "{k1}{z}")
    for width, size in (("xmm", 16), ("ymm", 32), ("zmm", 64)):
        for mask in masks:
            # VCVTPS2PH has an immediate rounding control and a register or memory destination.
            dst = f"{vector_name[max(16, size // 2)]}31{mask}"
            for imm in (0, 1, 2, 3, 4):
                if stores:
                    yield f"vcvtps2ph [rdi]{mask}, {width}27, {imm}"
                else:
                    yield f"vcvtps2ph {dst}, {width}27, {imm}"
            if stores:
                continue
            for in_lane, out_lane, embedded, names in operations:
                count = size // max(in_lane, out_lane)
                src_bytes, dst_bytes = count * in_lane, count * out_lane
                src = f"{vector_name[max(16, src_bytes)]}27"
                dst = f"{vector_name[max(16, dst_bytes)]}31{mask}"
                for op in names.split():
                    yield f"{op} {dst}, {src}"
                    yield f"{op} {dst}, {ptr_name[src_bytes]} ptr [rdi]"
                    if in_lane > 2:
                        ptr = "dword" if in_lane == 4 else "qword"
                        yield f"{op} {dst}, {ptr} ptr [rdi]{{1to{count}}}"
                    if size == 64 and embedded:
                        modes = ("sae",) if embedded == "sae" else ("rn-sae", "rd-sae", "ru-sae", "rz-sae")
                        for rc in modes:
                            yield f"{op} {dst}, {src}, {{{rc}}}"


def float_special_cases(classify=False):
    controls = (0, 1, 2, 4, 8, 0x10, 0x20, 0x40, 0x80, 0xff) if classify else (
        0, 1, 2, 3, 4, 8, 0x10, 0x29, 0x7a, 0xff,
    )
    masks = ("", "{k1}") if classify else ("", "{k1}", "{k1}{z}")
    for width, bytes in (("xmm", 16), ("ymm", 32), ("zmm", 64)):
        for kind, ptr, lane in (("ps", "dword", 4), ("pd", "qword", 8)):
            wide_ptr = "xmmword" if bytes == 16 else "ymmword" if bytes == 32 else "zmmword"
            sources = (f"{width}27", f"{wide_ptr} ptr [rdi]", f"{ptr} ptr [rdi]{{1to{bytes // lane}}}")
            for mask in masks:
                dst = f"k3{mask}" if classify else f"{width}31{mask}"
                for src in sources:
                    if not classify:
                        yield f"vgetexp{kind} {dst}, {src}"
                    op = "vfpclass" if classify else "vrndscale"
                    for imm in controls:
                        yield f"{op}{kind} {dst}, {src}, {imm}"
                if width == "zmm" and not classify:
                    yield f"vgetexp{kind} {dst}, zmm27, {{sae}}"
                    for imm in (0, 1, 0x29):
                        yield f"vrndscale{kind} {dst}, zmm27, {{sae}}, {imm}"
    for kind, ptr in (("ss", "dword"), ("sd", "qword")):
        for mask in masks:
            for src in ("xmm27", f"{ptr} ptr [rdi]"):
                if classify:
                    for imm in controls:
                        yield f"vfpclass{kind} k3{mask}, {src}, {imm}"
                else:
                    dst = f"xmm31{mask}, xmm18"
                    yield f"vgetexp{kind} {dst}, {src}"
                    yield f"vgetexp{kind} {dst}, xmm27, {{sae}}"
                    for imm in controls:
                        yield f"vrndscale{kind} {dst}, {src}, {imm}"
                    yield f"vrndscale{kind} {dst}, xmm27, {{sae}}, 0x29"


def float_misc_cases():
    for width, bytes in (("xmm", 16), ("ymm", 32), ("zmm", 64)):
        for kind, lane, ptr in (("ps", 4, "dword"), ("pd", 8, "qword"), ("ss", 4, "dword"),
                                ("sd", 8, "qword")):
            scalar = kind in ("ss", "sd")
            if scalar and bytes != 16:
                continue
            sources = [f"{width}27", "[rdi]"]
            if not scalar:
                sources.append(f"{ptr} ptr [rdi]{{1to{bytes // lane}}}")
            for mask in ("", "{k1}", "{k1}{z}"):
                dst = f"{width}31{mask}"
                for op in ("vgetmant", "vreduce", "vfixupimm", "vrange", "vscalef"):
                    left = f"{width}18, " if scalar or op in ("vfixupimm", "vrange", "vscalef") else ""
                    controls = (0, 1, 2, 3, 4, 7, 8, 0xc, 0xff) if op == "vgetmant" else (
                        0, 1, 2, 3, 4, 8, 0x29, 0x7a, 0xff,
                    )
                    if op == "vrange":
                        controls = range(16)
                    for src in sources:
                        base = f"{op}{kind} {dst}, {left}{src}"
                        if op == "vscalef":
                            yield base
                        else:
                            for imm in controls:
                                yield f"{base}, {imm}"
                    if scalar or bytes == 64:
                        base = f"{op}{kind} {dst}, {left}{width}27"
                        if op == "vscalef":
                            for rc in ("rn-sae", "rd-sae", "ru-sae", "rz-sae"):
                                yield f"{base}, {{{rc}}}"
                        else:
                            yield f"{base}, {{sae}}, 0xff"


def float_estimate_cases():
    for width, size in (("xmm", 16), ("ymm", 32), ("zmm", 64)):
        for kind, lane, ptr in (("ps", 4, "dword"), ("pd", 8, "qword"), ("ss", 4, "dword"),
                                ("sd", 8, "qword")):
            scalar = kind in ("ss", "sd")
            if scalar and size != 16:
                continue
            sources = [f"{width}27", "[rdi]"]
            if not scalar:
                sources.append(f"{ptr} ptr [rdi]{{1to{size // lane}}}")
            for mask in ("", "{k1}", "{k1}{z}"):
                for src in sources:
                    left = "xmm18, " if scalar else ""
                    for op in ("vrcp14", "vrsqrt14"):
                        yield f"{op}{kind} {width}31{mask}, {left}{src}"


def estimate_matches(case, ref, actual):
    op, operands = case.split(" ", 1)
    dest, *sources = operands.split(", ")
    source = sources[-1]
    scalar = op.endswith(("ss", "sd"))
    size = {"xmm": 16, "ymm": 32, "zmm": 64}[dest[:3]]
    fmt, lane = ("<d", 8) if op.endswith(("pd", "sd")) else ("<f", 4)
    count = 1 if scalar else size // lane
    # These are the inputs used by seed_registers and the Bochs vectors.
    left = [0x76543210fffffff0 + i % 3 for i in range(8)]
    right = [5, 1, 31, 63, 64, 127, 0xfffffedc87654327, 0xfffffedc87654328]
    data = struct.pack("<8Q", *(left if "[rdi]" in source else right))
    mask = 0x9cf15c7355a955a9 if "{k1}" in dest else (1 << count) - 1
    bochs = bytes.fromhex(ref.decode())
    result = bytes.fromhex(actual.decode())
    if bochs[count * lane:] != result[count * lane:]:
        return False
    for i in range(count):
        pos = i * lane
        x, = struct.unpack_from(fmt, data, 0 if "{1to" in source else pos)
        expected_bits = bochs[pos:pos + lane]
        actual_bits = result[pos:pos + lane]
        if not mask & (1 << i) or x == 0 or not math.isfinite(x) or (op.startswith("vrsqrt") and x < 0):
            if expected_bits != actual_bits:
                return False
            continue
        exact = 1 / (math.sqrt(x) if op.startswith("vrsqrt") else x)
        if not math.isfinite(exact) or (lane == 4 and abs(exact) > float.fromhex("0x1.fffffep127")):
            if expected_bits != actual_bits:
                return False
            continue
        for output in (expected_bits, actual_bits):
            value, = struct.unpack(fmt, output)
            if not math.isfinite(value) or abs((value - exact) / exact) > 2 ** -14:
                return False
    return True


def integer_move_cases(stores=False):
    sizes = {"b": 1, "w": 2, "d": 4, "q": 8}
    masks = ("", "{k1}") if stores else ("", "{k1}", "{k1}{z}")
    for width, vector_bytes in (("xmm", 16), ("ymm", 32), ("zmm", 64)):
        for mask in masks:
            dst = f"{width}31{mask}"
            for small, large in ("bw", "bd", "bq", "wd", "wq", "dq"):
                narrow_bytes = vector_bytes // sizes[large] * sizes[small]
                reg = "ymm" if narrow_bytes > 16 else "xmm"
                for mode in ("", "s", "us"):
                    op = f"vpmov{mode}{large}{small}"
                    if stores:
                        yield f"{op} [rdi]{mask}, {width}27"
                        yield f"{op} [rdi+{narrow_bytes}]{mask}, {width}27"
                    else:
                        yield f"{op} {reg}31{mask}, {width}27"
                if not stores:
                    for mode in ("sx", "zx"):
                        op = f"vpmov{mode}{small}{large}"
                        yield f"{op} {dst}, {reg}18"
                        yield f"{op} {dst}, [rdi]"
                        yield f"{op} {dst}, [rdi+{narrow_bytes}]"
            for kind, lane in (("ps", 4), ("pd", 8), ("d", 4), ("q", 8)):
                prefix = "v" if kind.startswith("p") else "vp"
                compress, expand = f"{prefix}compress{kind}", f"{prefix}expand{kind}"
                if stores:
                    yield f"{compress} [rdi]{mask}, {width}27"
                    if mask:
                        yield f"{compress} [rdi+{lane}]{mask}, {width}27"
                else:
                    yield f"{compress} {dst}, {width}27"
                    yield f"{expand} {dst}, {width}18"
                    yield f"{expand} {dst}, [rdi]"
                    if mask or vector_bytes < 64:
                        yield f"{expand} {dst}, [rdi+{lane}]"


def integer_arithmetic_cases():
    operations = {
        0: """
            vpunpcklbw vpunpcklwd vpunpckhbw vpunpckhwd vpacksswb vpackuswb
            vpackssdw vpmaddwd vpsadbw vpshufb vpmaddubsw vpmulhrsw
            vpabsb vpabsw vpminsb vpmaxsb vpminuw vpmaxuw
        """,
        4: """
            vpunpckldq vpunpckhdq vpabsd vpackusdw vpminsd vpmaxsd
            vpminud vpmaxud vpmulld
        """,
        8: """
            vpunpcklqdq vpunpckhqdq vpabsq vpminsq vpmaxsq vpminuq vpmaxuq
            vpmuldq vpmuludq vpmullq
        """,
    }
    for width, vector_bytes in (("xmm", 16), ("ymm", 32), ("zmm", 64)):
        for lane, names in operations.items():
            for op in names.split():
                masks = ("",) if op == "vpsadbw" else ("", "{k1}", "{k1}{z}")
                for mask in masks:
                    dst = f"{width}31{mask}"
                    left = "" if op.startswith("vpabs") else f"{width}18, "
                    yield f"{op} {dst}, {left}{width}27"
                    yield f"{op} {dst}, {left}[rdi]"
                    if lane:
                        size = "dword" if lane == 4 else "qword"
                        yield f"{op} {dst}, {left}{size} ptr [rdi]{{1to{vector_bytes // lane}}}"


def select_cases():
    for width, vector_bytes in (("xmm", 16), ("ymm", 32), ("zmm", 64)):
        for kind in "bwdq":
            yield f"vpmovm2{kind} {width}31, k1"
        for mask in ("", "{k1}", "{k1}{z}"):
            dst = f"{width}31{mask}"
            for lane, names in ((1, ("vpblendmb", "vpblendmw")),
                                (4, ("vpblendmd", "vblendmps", "vpternlogd")),
                                (8, ("vpblendmq", "vblendmpd", "vpternlogq"))):
                operands = [f"{width}27", "[rdi]"]
                if lane > 1:
                    size = "dword" if lane == 4 else "qword"
                    operands.append(f"{size} ptr [rdi]{{1to{vector_bytes // lane}}}")
                for op in names:
                    for right in operands:
                        if op.startswith("vpternlog"):
                            for imm in (0, 1, 0x55, 0x96, 0xca, 0xe8, 0xff):
                                yield f"{op} {dst}, {width}18, {right}, {imm}"
                        else:
                            yield f"{op} {dst}, {width}18, {right}"


def broadcast_cases():
    operations = (
        ("vpbroadcastb", 1, 16, ("xmm18", "r9d")),
        ("vpbroadcastw", 2, 16, ("xmm18", "r9d")),
        ("vpbroadcastd", 4, 16, ("xmm18", "r9d")),
        ("vpbroadcastq", 8, 16, ("xmm18", "r9")),
        ("vbroadcastss", 4, 16, ("xmm18",)),
        ("vbroadcastsd", 8, 32, ("xmm18",)),
        ("vbroadcastf32x2", 8, 32, ("xmm18",)),
        ("vbroadcasti32x2", 8, 16, ("xmm18",)),
        ("vbroadcastf32x4", 16, 32, ()),
        ("vbroadcasti32x4", 16, 32, ()),
        ("vbroadcastf64x2", 16, 32, ()),
        ("vbroadcasti64x2", 16, 32, ()),
        ("vbroadcastf32x8", 32, 64, ()),
        ("vbroadcasti32x8", 32, 64, ()),
        ("vbroadcastf64x4", 32, 64, ()),
        ("vbroadcasti64x4", 32, 64, ()),
    )
    for width, vector_bytes in (("xmm", 16), ("ymm", 32), ("zmm", 64)):
        for op, tuple_bytes, minimum, registers in operations:
            if vector_bytes < minimum:
                continue
            for mask in ("", "{k1}", "{k1}{z}"):
                for src in (*registers, "[rdi]", f"[rdi+{tuple_bytes}]"):
                    yield f"{op} {width}31{mask}, {src}"


def indexed_cases(scatter=False):
    shape_names = {16: "xmm", 32: "ymm", 64: "zmm"}
    for vector_bytes in (16, 32, 64):
        for idx_lane, lane, integer, floating in ((4, 4, "dd", "dps"), (4, 8, "dq", "dpd"),
                                                  (8, 4, "qd", "qps"), (8, 8, "qq", "qpd")):
            elements = vector_bytes // max(lane, idx_lane)
            width = shape_names[max(16, elements * lane)]
            idx_width = shape_names[max(16, elements * idx_lane)]
            # This Bochs revision rejects VSIB indices above register 15.
            idx = f"{idx_width}{14 if idx_lane == 4 else 13}"
            addr = f"[rdi+{idx}*{lane}+{lane}]"
            if scatter:
                yield f"vpscatter{integer} {addr}{{k1}}, {width}27"
                yield f"vscatter{floating} {addr}{{k1}}, {width}27"
            else:
                yield f"vpgather{integer} {width}31{{k1}}, {addr}"
                yield f"vgather{floating} {width}31{{k1}}, {addr}"


def vector_slice_cases(stores=False):
    masks = ("", "{k1}") if stores else ("", "{k1}", "{k1}{z}")
    for width, vector_bytes in (("ymm", 32), ("zmm", 64)):
        for kind in ("f", "i"):
            for suffix, tuple_bytes in (("32x4", 16), ("64x2", 16), ("32x8", 32), ("64x4", 32)):
                if tuple_bytes >= vector_bytes:
                    continue
                narrow = "xmm" if tuple_bytes == 16 else "ymm"
                for mask in masks:
                    for imm in (0, 1, 3, 255):
                        extract = f"vextract{kind}{suffix}"
                        if stores:
                            yield f"{extract} [rdi]{mask}, {width}27, {imm}"
                            yield f"{extract} [rdi+{tuple_bytes}]{mask}, {width}27, {imm}"
                        else:
                            yield f"{extract} {narrow}31{mask}, {width}27, {imm}"
                            insert = f"vinsert{kind}{suffix}"
                            for src in (f"{narrow}27", "[rdi]", f"[rdi+{tuple_bytes}]"):
                                yield f"{insert} {width}31{mask}, {width}18, {src}, {imm}"


def shuffle_cases(immediate=False):
    if immediate:
        operations = (
            (16, 4, True, "vpshufd vpermilps"),
            (16, 8, True, "vpermilpd"),
            (16, 0, True, "vpshufhw vpshuflw"),
            (32, 8, True, "vpermq vpermpd"),
            (16, 4, False, "vshufps valignd"),
            (16, 8, False, "vshufpd valignq"),
            (16, 0, False, "vpalignr vdbpsadbw"),
            (32, 4, False, "vshuff32x4 vshufi32x4"),
            (32, 8, False, "vshuff64x2 vshufi64x2"),
        )
    else:
        operations = (
            (16, 0, True, "vmovddup vmovshdup vmovsldup"),
            (16, 0, False, "vpermw vpermi2w vpermt2w"),
            (16, 4, False, "vpermilps vunpcklps vunpckhps vpermi2d vpermi2ps vpermt2d vpermt2ps"),
            (16, 8, False, "vpermilpd vunpcklpd vunpckhpd vpermi2q vpermi2pd vpermt2q vpermt2pd"),
            (32, 4, False, "vpermd vpermps"),
            (32, 8, False, "vpermq vpermpd"),
        )
    for width, vector_bytes in (("xmm", 16), ("ymm", 32), ("zmm", 64)):
        for minimum, broadcast_lane, unary, names in operations:
            if vector_bytes < minimum:
                continue
            sources = [f"{width}27", "[rdi]"]
            if broadcast_lane:
                size = "qword" if broadcast_lane == 8 else "dword"
                sources.append(f"{size} ptr [rdi]{{1to{vector_bytes // broadcast_lane}}}")
            for mask in ("", "{k1}", "{k1}{z}"):
                dst = f"{width}31{mask}"
                left = "" if unary else f"{width}18, "
                for name in names.split():
                    for src in sources:
                        insn = f"{name} {dst}, {left}{src}"
                        if immediate:
                            for control in (0, 3, 15, 31, 0x9e, 255):
                                yield f"{insn}, {control}"
                        else:
                            yield insn


def shift_cases():
    for width, vector_bytes in (("xmm", 16), ("ymm", 32), ("zmm", 64)):
        for mask in ("", "{k1}", "{k1}{z}"):
            for suffix, lane, size in (("w", 2, "word"), ("d", 4, "dword"), ("q", 8, "qword")):
                operands = [f"{width}27", "[rdi]"]
                if lane >= 4:
                    operands.append(f"{size} ptr [rdi]{{1to{vector_bytes // lane}}}")
                for op in ("vpsll", "vpsrl", "vpsra"):
                    yield f"{op}{suffix} {width}31{mask}, {width}18, xmm27"
                    yield f"{op}{suffix} {width}31{mask}, {width}18, [rdi]"
                    for src in operands:
                        yield f"{op}v{suffix} {width}31{mask}, {width}18, {src}"
                        for count in (0, 1, 8 * lane - 1, 8 * lane, 255):
                            yield f"{op}{suffix} {width}31{mask}, {src}, {count}"
                if lane >= 4:
                    for op in ("vprol", "vpror"):
                        for src in operands:
                            yield f"{op}v{suffix} {width}31{mask}, {width}18, {src}"
                            for count in (0, 1, 8 * lane - 1, 8 * lane, 255):
                                yield f"{op}{suffix} {width}31{mask}, {src}, {count}"
        for op in ("vpslldq", "vpsrldq"):
            for src in (f"{width}18", "[rdi]"):
                for count in (0, 1, 15, 16, 255):
                    yield f"{op} {width}31, {src}, {count}"


def extension_cases(group):
    affine = ("gf2p8affineqb", "gf2p8affineinvqb")
    aes = ("vaesenc", "vaesenclast", "vaesdec", "vaesdeclast")
    if group == "low-vector":
        yield "vsha512msg1 ymm1, xmm3"
        yield "vsha512msg2 ymm1, ymm3"
        yield "vsha512rnds2 ymm1, ymm2, xmm3"
        for src in ("xmm3", "XMMWORD PTR [rdi]"):
            yield f"gf2p8mulb xmm1, {src}"
            for op in affine:
                yield f"{op} xmm1, {src}, 165"
            for op in ("vsm3msg1", "vsm3msg2"):
                yield f"{op} xmm1, xmm2, {src}"
            for imm in (0, 14, 16, 63, 255):
                yield f"vsm3rnds2 xmm1, xmm2, {src}, {imm}"
        for vec, mem in (("xmm", "XMMWORD"), ("ymm", "YMMWORD")):
            for op in ("vcvtneeph2ps", "vcvtneoph2ps", "vcvtneebf162ps", "vcvtneobf162ps"):
                yield f"{op} {vec}1, {mem} PTR [rdi]"
            for op in ("vbcstnesh2ps", "vbcstnebf162ps"):
                for offset in (0, 2, 8, 12):
                    yield f"{op} {vec}1, WORD PTR [rdi+{offset}]"
            for src in (f"{vec}3", f"{mem} PTR [rdi]"):
                for op in ("vsm4key4", "vsm4rnds4"):
                    yield f"{op} {vec}1, {vec}2, {src}"
                yield f"{{vex}} vcvtneps2bf16 xmm1, {src}"
                for op in ("vpdpbusd", "vpdpbusds", "vpdpwssd", "vpdpwssds",
                           "vpmadd52luq", "vpmadd52huq"):
                    yield f"{{vex}} {op} {vec}1, {vec}2, {src}"
                for op in ("vpdpbssd", "vpdpbssds", "vpdpbsud", "vpdpbsuds", "vpdpbuud", "vpdpbuuds",
                           "vpdpwsud", "vpdpwsuds", "vpdpwusd", "vpdpwusds", "vpdpwuud", "vpdpwuuds"):
                    yield f"{op} {vec}1, {vec}2, {src}"
                yield f"vgf2p8mulb {vec}1, {vec}2, {src}"
                for op in affine:
                    yield f"v{op} {vec}1, {vec}2, {src}, 165"
                if vec == "ymm":
                    for op in aes:
                        yield f"{op} {vec}1, {vec}2, {src}"
                    for imm in (0, 1, 16, 17):
                        yield f"vpclmulqdq {vec}1, {vec}2, {src}, {imm}"
        return
    arithmetic = {
        0: ("vpermb", "vpermi2b", "vpermt2b"),
        4: ("vpdpbusd", "vpdpbusds", "vpdpwssd", "vpdpwssds",
            "vpshldvd", "vpshrdvd", "vpshldd", "vpshrdd"),
        8: ("vpmadd52luq", "vpmadd52huq", "vpmultishiftqb",
            "vpshldvq", "vpshrdvq", "vpshldq", "vpshrdq"),
        2: ("vpshldvw", "vpshrdvw", "vpshldw", "vpshrdw"),
    }
    for vec, memory, count in (("xmm", "XMMWORD", 16), ("ymm", "YMMWORD", 32), ("zmm", "ZMMWORD", 64)):
        dst, lhs, rhs = (f"{vec}{r}" for r in (31, 18, 27))
        mem = f"{memory} PTR [rdi]"
        if group == "mask-pair":
            for mask in ("k2", "k3"):
                for op, broadcast in (("vp2intersectd", "DWORD"), ("vp2intersectq", "QWORD")):
                    lanes = count // (4 if broadcast == "DWORD" else 8)
                    for src in (rhs, mem, f"{broadcast} PTR [rdi+8]{{1to{lanes}}}"):
                        yield f"{op} {mask}, {lhs}, {src}"
            for mask in ("", "{k1}"):
                for src in (rhs, mem):
                    yield f"vpshufbitqmb k3{mask}, {lhs}, {src}"
        elif group == "stores":
            for suffix in ("b", "w"):
                for mask in ("", "{k1}"):
                    yield f"vpcompress{suffix} {mem}{mask}, {lhs}"
        else:
            for src in (rhs, mem):
                for op in aes:
                    yield f"{op} {dst}, {lhs}, {src}"
                for imm in (0, 1, 16, 17):
                    yield f"vpclmulqdq {dst}, {lhs}, {src}, {imm}"
            for mask in ("", "{k1}", "{k1}{z}"):
                half = "ymm31" if vec == "zmm" else "xmm31"
                for src in (rhs, mem, f"DWORD PTR [rdi+8]{{1to{count // 4}}}"):
                    yield f"vdpbf16ps {dst}{mask}, {lhs}, {src}"
                    yield f"vcvtne2ps2bf16 {dst}{mask}, {lhs}, {src}"
                    yield f"{{evex}} vcvtneps2bf16 {half}{mask}, {src}"
                for src in (rhs, mem):
                    yield f"vgf2p8mulb {dst}{mask}, {lhs}, {src}"
                for op in affine:
                    for src in (rhs, mem, f"QWORD PTR [rdi+8]{{1to{count // 8}}}"):
                        yield f"v{op} {dst}{mask}, {lhs}, {src}, 165"
                for op in ("vpopcntb", "vpopcntw", "vpopcntd", "vpopcntq",
                           "vpexpandb", "vpexpandw", "vpcompressb", "vpcompressw"):
                    for src in (lhs, mem) if not op.startswith("vpcompress") else (lhs,):
                        yield f"{op} {dst}{mask}, {src}"
                    if op in ("vpopcntd", "vpopcntq"):
                        lane = 4 if op.endswith("d") else 8
                        mem_type = "DWORD" if lane == 4 else "QWORD"
                        yield f"{op} {dst}{mask}, {mem_type} PTR [rdi+8]{{1to{count // lane}}}"
                for lane, ops in arithmetic.items():
                    sources = [rhs, mem]
                    if lane >= 4:
                        mem_type = "DWORD" if lane == 4 else "QWORD"
                        sources.append(f"{mem_type} PTR [rdi+8]{{1to{count // lane}}}")
                    for op in ops:
                        immediate = op.startswith(("vpshld", "vpshrd")) and op[6] != "v"
                        for src in sources:
                            for imm in (", 0", ", 255") if immediate else ("",):
                                yield f"{op} {dst}{mask}, {lhs}, {src}{imm}"


def avx10_2_cases():
    dot_ops = (
        "vpdpbssd", "vpdpbssds", "vpdpbsud", "vpdpbsuds", "vpdpbuud", "vpdpbuuds",
        "vpdpwsud", "vpdpwsuds", "vpdpwusd", "vpdpwusds", "vpdpwuud", "vpdpwuuds",
        "vdpphps", "vcvt2ps2phx",
    )
    for width, memory, dwords in (("xmm", "XMMWORD", 4), ("ymm", "YMMWORD", 8), ("zmm", "ZMMWORD", 16)):
        dst, lhs, rhs = (f"{width}{reg}" for reg in (31, 18, 27))
        mem = f"{memory} PTR [rdi]"
        for op in dot_ops:
            for mask in ("", "{k1}", "{k1}{z}"):
                for src in (rhs, mem, f"DWORD PTR [rdi+4]{{1to{dwords}}}"):
                    yield f"{op} {dst}{mask}, {lhs}, {src}"
        for mask in ("", "{k1}", "{k1}{z}"):
            for src in (rhs, mem):
                for imm in (0, 4, 7, 8, 21, 63, 255):
                    yield f"{{evex}} vmpsadbw {dst}{mask}, {lhs}, {src}, {imm}"
        for op in ("vsm4key4", "vsm4rnds4"):
            for src in (rhs, mem):
                yield f"{{evex}} {op} {dst}, {lhs}, {src}"
    for rounding in ("rn-sae", "rd-sae", "ru-sae", "rz-sae"):
        yield f"vcvt2ps2phx zmm31{{k1}}, zmm18, zmm27, {{{rounding}}}"


def fp8_cases():
    widths = (
        ("xmm", "XMMWORD", "xmm", "xmm", "QWORD", 8),
        ("ymm", "YMMWORD", "xmm", "xmm", "XMMWORD", 16),
        ("zmm", "ZMMWORD", "ymm", "ymm", "YMMWORD", 32),
    )
    for width, memory, narrow, short, half_memory, words in widths:
        for mask in ("", "{k1}", "{k1}{z}"):
            for kind in ("bf8", "hf8", "bf8s", "hf8s"):
                for src in (f"{width}27", f"{memory} PTR [rdi]", f"WORD PTR [rdi+2]{{1to{words}}}"):
                    yield f"vcvtph2{kind} {narrow}31{mask}, {src}"
                    yield f"vcvt2ph2{kind} {width}31{mask}, {width}18, {src}"
                    yield f"vcvtbiasph2{kind} {narrow}31{mask}, {width}18, {src}"
            for src in (f"{short}27", f"{half_memory} PTR [rdi+{words}]"):
                yield f"vcvthf82ph {width}31{mask}, {src}"


def comx_cases():
    for suffix, memory, fraction_bits, exponent_bits in (
        ("sh", "WORD", 10, 5), ("ss", "DWORD", 23, 8), ("sd", "QWORD", 52, 11),
    ):
        one = ((1 << (exponent_bits - 1)) - 1) << fraction_bits
        negative_one = one | (1 << (fraction_bits + exponent_bits))
        snan = (((1 << exponent_bits) - 1) << fraction_bits) | 1
        qnan = snan | (1 << (fraction_bits - 1))
        cases = [
            f"{op}{suffix} xmm18, {src}"
            for op in ("vcomx", "vucomx")
            for src in ("xmm27", f"{memory} PTR [rdi+8]", "xmm27, {sae}")
        ]
        for name, left, right, mxcsr in (
            ("equal", one, one, 0x1f80),
            ("less", negative_one, one, 0x1f80),
            ("greater", one, negative_one, 0x1f80),
            ("qnan", one, qnan, 0x1f80),
            ("snan", snan, one, 0x1f80),
            ("denormal", 1, 0, 0x1f80),
            ("daz", 1, 0, 0x1fc0),
        ):
            seed = struct.pack("<QQ48xQ56xI", left, right, right, mxcsr)
            yield f"{suffix}-{name}", cases, seed


def movrs_cases():
    for width, memory in (("xmm", "XMMWORD"), ("ymm", "YMMWORD"), ("zmm", "ZMMWORD")):
        for suffix in ("b", "w", "d", "q"):
            for mask in ("", "{k1}", "{k1}{z}"):
                for offset in ("", "+3"):
                    yield f"vmovrs{suffix} {width}31{mask}, {memory} PTR [rdi{offset}]"


def partial_move_cases(stores):
    for op, p0, store_p1, load_op, store_op in (
        ("vmovd", 0x61, 0x7d, 0x7e, 0xd6),
        ("vmovw", 0x65, 0x7e, 0x6e, 0x7e),
    ):
        if not stores:
            for direction in ("load", "store"):
                yield f"{{{direction}}} {op} xmm31, xmm27"
        # GAS chooses the AVX512F or FP16 encoding for these memory operands.
        p1 = store_p1 if stores else 0x7e
        opcode = store_op if stores else load_op
        modrm = 0x1f if stores else 0x3f
        yield f".byte 0x62,{p0:#x},{p1:#x},0x08,{opcode:#x},{modrm:#x} # {op} [rdi]"
        yield f".byte 0x62,{p0:#x},{p1:#x},0x08,{opcode:#x},{modrm | 0x40:#x},1 # {op} disp8"


def bf16_cases(group):
    if group == "comi":
        yield "vcomisbf16 xmm18, xmm27"
        yield "vcomisbf16 xmm18, WORD PTR [rdi+2]"
        return

    binary = ("add", "sub", "mul", "div", "min", "max", "scalef")
    fma = tuple(f"{op}{order}" for op in ("fmadd", "fmsub", "fnmadd", "fnmsub")
                for order in (132, 213, 231))
    for width, ptr, count in (("xmm", "XMMWORD", 8), ("ymm", "YMMWORD", 16), ("zmm", "ZMMWORD", 32)):
        dst, left, right = (f"{width}{reg}" for reg in (31, 18, 27))
        for src in (right, f"{ptr} PTR [rdi]", f"WORD PTR [rdi+2]{{1to{count}}}"):
            if group == "masks":
                for mask in ("", "{k1}"):
                    for imm in range(32):
                        yield f"vcmpbf16 k3{mask}, {left}, {src}, {imm}"
                    for imm in (1, 2, 4, 8, 16, 32, 64, 128, 255):
                        yield f"vfpclassbf16 k3{mask}, {src}, {imm}"
                continue
            for mask in ("", "{k1}", "{k1}{z}"):
                if group == "estimates":
                    for op in ("rcp", "rsqrt"):
                        yield f"v{op}bf16 {dst}{mask}, {src}"
                    continue
                for op in (*binary, *fma):
                    yield f"v{op}bf16 {dst}{mask}, {left}, {src}"
                for op in ("sqrt", "getexp"):
                    yield f"v{op}bf16 {dst}{mask}, {src}"
                for imm in range(16):
                    yield f"vgetmantbf16 {dst}{mask}, {src}, {imm}"
                for op in ("reduce", "rndscale"):
                    for imm in (0, 0x13, 0x40, 0xf5):
                        yield f"v{op}bf16 {dst}{mask}, {src}, {imm}"


def bf16_seeds():
    finite = (
        0x3f80, 0xbfc0, 0x3f00, 0x4000, 0xc000, 0x4040, 0x4080, 0xc080,
        0x3f42, 0x41ad, 0xbf20, 0x3fc0, 0x4008, 0xbf60, 0x3fdf, 0x4015,
    )
    special = (
        0x8000, 0x0000, 0x0001, 0x8002, 0x7fc3, 0xff89, 0xffc5, 0x7f95,
        0x7f80, 0xff80, 0x0080, 0x8080, 0x7f7f, 0xff7f, 0x3f00, 0x3f80,
    )
    for name, values, shift in (("finite", finite, 5), ("special", special, 3),
                                ("boundary", finite[:8] + special[8:], 12)):
        left = [values[i % len(values)] for i in range(32)]
        right = [values[(i + shift) % len(values)] for i in range(32)]
        yield name, struct.pack("<64HI", *left, *right, 0xff85)


def bf16_inputs(case, seed):
    op, operands = case.split(" ", 1)
    dst, *sources = operands.split(", ")
    src = sources[-1]
    size = {"xmm": 16, "ymm": 32, "zmm": 64}[dst[:3]]
    bcast = "{1to" in src
    offset = 2 if bcast else 0 if "PTR" in src else 64
    mask = 0x9cf15c7355a955a9 if "{k1}" in dst else (1 << (size // 2)) - 1
    for i in range(size // 2):
        if mask & (1 << i):
            left, = struct.unpack_from("<H", seed, 2 * i)
            right, = struct.unpack_from("<H", seed, offset + (0 if bcast else 2 * i))
            yield op, i, left, right


def bf16_number(bits):
    """Decode a finite BF16 value with fixed DAZ, preserving integer precision."""
    magnitude = bits & 0x7fff
    if magnitude == 0x7f80:
        return -math.inf if bits & 0x8000 else math.inf
    if magnitude < 0x80:
        return Fraction(0)
    value = Fraction(math.ldexp(0x80 | (magnitude & 0x7f), (magnitude >> 7) - 134))
    return -value if bits & 0x8000 else value


def bf16_round(value, zero_sign=0):
    if math.isnan(value):
        return 0xffc0
    if not value:
        return zero_sign
    sign = 0x8000 if value < 0 else 0
    if math.isinf(value):
        return sign | 0x7f80
    value = abs(Fraction(value))
    exponent = value.numerator.bit_length() - value.denominator.bit_length()
    if value < Fraction(math.ldexp(1, exponent)):
        exponent -= 1
    exponent = max(exponent, -126)
    significand = round(value / Fraction(math.ldexp(1, exponent - 7)))
    if significand < 128:
        return sign
    if significand == 256:
        exponent += 1
        significand = 128
    if exponent > 127:
        return sign | 0x7f80
    return sign | ((exponent + 127) << 7) | (significand - 128)


def bf16_arithmetic_oracle(seed):
    """Resolve the Bochs FMA operand order and MIN/MAX SNaN differences."""
    def fma(op, left, right):
        # The receiving register starts with 0xcc in every byte.
        old = 0xcccc
        a, b, c = {"132": (old, right, left), "213": (left, old, right),
                   "231": (left, right, old)}[op[-7:-4]]
        for operand in (a, b, c):
            if operand & 0x7fff > 0x7f80:
                return operand | 0x40
        product_sign = (a ^ b) & 0x8000
        product = bf16_number(a) * bf16_number(b)
        if op.startswith("vfnm"):
            product = -product
            product_sign ^= 0x8000
        if "sub" in op:
            c ^= 0x8000
        addend = bf16_number(c)
        sign = product_sign & c & 0x8000 if product == addend == 0 else 0
        return bf16_round(product + addend, sign)

    def expected(case):
        op = case.split()[0]
        if not op.startswith(("vfm", "vfnm")) and op not in ("vminbf16", "vmaxbf16"):
            return None
        dst = case.split()[1]
        size = {"xmm": 16, "ymm": 32, "zmm": 64}[dst[:3]]
        merge = "{k1}" in dst and "{z}" not in dst
        result = bytearray(b"\xcc" * size if merge else bytes(size))
        result.extend(bytes(64 - size))
        for _, i, a, b in bf16_inputs(case, seed):
            if op in ("vminbf16", "vmaxbf16"):
                a = a & 0x8000 if a & 0x7fff < 0x80 else a
                b = b & 0x8000 if b & 0x7fff < 0x80 else b
                value = b
                if (a & 0x7fff) <= 0x7f80 and (b & 0x7fff) <= 0x7f80:
                    left, right = bf16_number(a), bf16_number(b)
                    if (left < right if op == "vminbf16" else left > right):
                        value = a
            else:
                value = fma(op, a, b)
            struct.pack_into("<H", result, 2 * i, value)
        return (result + seed[128:]).hex().encode()

    return expected


def bf16_estimate_matches(seed):
    def matches(case, bochs, aemu):
        want, got = bytearray.fromhex(bochs.decode()), bytearray.fromhex(aemu.decode())
        for op, i, _, source in bf16_inputs(case, seed):
            mag = source & 0x7fff
            if mag < 0x80 or mag >= 0x7f80 or (op == "vrsqrtbf16" and source & 0x8000):
                continue
            if not mag & 0x7f and (op == "vrcpbf16" or mag & 0x80):
                # Reciprocal powers of two and reciprocal square roots of
                # even powers of two have exact architectural results.
                continue
            x = bf16_number(source)
            ideal = 1 / math.sqrt(x) if op == "vrsqrtbf16" else 1 / x
            if not bf16_round(ideal) & 0x7fff:
                continue
            for result in (want, got):
                approx, = struct.unpack_from("<H", result, 2 * i)
                if approx & 0x7fff >= 0x7f80:
                    return False
                if abs((bf16_number(approx) - ideal) / ideal) >= 2 ** -8 + 2 ** -14:
                    return False
                struct.pack_into("<H", result, 2 * i, 0)
        return got == want

    return matches


def minmax_cases(precision, lane, scalar):
    ptr = {2: "WORD", 4: "DWORD", 8: "QWORD", 16: "XMMWORD", 32: "YMMWORD", 64: "ZMMWORD"}
    if scalar:
        op = f"vminmaxs{precision[-1]}"
        for control in range(32):
            yield f"{op} xmm31, xmm18, xmm27, {control}"
            yield f"{op} xmm31, xmm18, xmm27, {{sae}}, {control}"
            for mask in ("{k1}", "{k4}", "{k4}{z}"):
                yield f"{op} xmm31{mask}, xmm18, {ptr[lane]} PTR [rdi+{lane}], {control}"
        return

    op = f"vminmax{precision}"
    for width, size in (("xmm", 16), ("ymm", 32), ("zmm", 64)):
        dst, left, right = (f"{width}{reg}" for reg in (31, 18, 27))
        for control in range(32):
            for mask in ("", "{k1}", "{k1}{z}"):
                for src in (right, f"{ptr[size]} PTR [rdi+{lane}]",
                            f"{ptr[lane]} PTR [rdi+{lane}]{{1to{size // lane}}}"):
                    yield f"{op} {dst}{mask}, {left}, {src}, {control}"
            if size == 64 and precision != "bf16":
                yield f"{op} {dst}{{k1}}{{z}}, {left}, {right}, {{sae}}, {control}"


def minmax_seeds(precision, lane, scalar):
    frac, exp = {"bf16": (7, 8), "ph": (10, 5), "ps": (23, 8), "pd": (52, 11)}[precision]
    sign = 1 << (8 * lane - 1)
    inf = ((1 << exp) - 1) << frac
    one = ((1 << (exp - 1)) - 1) << frac
    two = one + (1 << frac)
    qnan = inf | (1 << (frac - 1))
    pairs = (
        (inf | 5 | sign, inf | 2), (inf | 7, qnan | 3 | sign), (inf | 1 | sign, one),
        (qnan | 2, inf | 1 | sign), (qnan | 3 | sign, qnan | 1), (qnan | 3 | sign, two),
        (one | sign, inf | 1), (two, qnan | 7 | sign), (1, qnan | 2 | sign), (qnan | 3, sign | 1),
        (0, sign), (sign, 0), (one, one | sign), (one | sign, one),
        (two | sign, one), (1, sign | 2), (sign | 1, 0), (inf, inf | sign),
    )
    if scalar:
        starts = [*range(len(pairs)), 16]
    else:
        starts = [0, 8, 14, 14]
    for i, start in enumerate(starts):
        data = b"".join(
            pairs[(j + start) % len(pairs)][source].to_bytes(lane, "little")
            for source in range(2) for j in range(64 // lane)
        )
        yield i, data + struct.pack("<I", 0x9fc0 if i == len(starts) - 1 else 0x1f80)


def minmax_oracle(precision, lane, seed, scalar):
    """Evaluate the Chapter 11 selection and sign tables independently of Bochs."""
    frac = {"bf16": 7, "ph": 10, "ps": 23, "pd": 52}[precision]
    sign_bit = 1 << (8 * lane - 1)
    inf = sign_bit - (1 << frac)
    quiet_bit = 1 << (frac - 1)
    initial_mxcsr, = struct.unpack_from("<I", seed, 128)
    daz = precision == "bf16" or (precision != "ph" and initial_mxcsr & 0x40)
    fmt = {"bf16": "<f", "ph": "<e", "ps": "<f", "pd": "<d"}[precision]

    def numeric(bits):
        encoded = bits.to_bytes(lane, "little")
        if precision == "bf16":
            encoded = b"\0\0" + encoded
        return struct.unpack(fmt, encoded)[0]

    def select(a, b, control):
        values = (a, b)
        denorm = tuple(0 < value % sign_bit < 1 << frac for value in values)
        if daz:
            values = tuple(value & sign_bit if tiny else value for value, tiny in zip(values, denorm))
        nan = [value for value in values if value % sign_bit > inf]
        snan = [value for value in nan if not value & quiet_bit]
        if nan:
            flags = int(bool(snan))
            if not control & 16 or len(nan) == 2:
                return (snan or nan)[0] | quiet_bit, flags
            result = next(value for value in values if value % sign_bit <= inf)
        else:
            flags = 2 if any(denorm) and not daz else 0
            order = max if control & 1 else min
            def key(bits):
                value = numeric(bits)
                signed_value = (value, bits < sign_bit)
                return (abs(value), *signed_value) if control & 2 else signed_value
            result = order(values, key=key)
        sign_control = (control >> 2) & 3
        if sign_control == 0 and a % sign_bit <= inf:
            result = (result % sign_bit) | (a & sign_bit)
        elif sign_control == 2:
            result %= sign_bit
        elif sign_control == 3:
            result |= sign_bit
        return result, flags

    def expected(case):
        _, operands = case.split(" ", 1)
        dst, _, src, *sae, imm = operands.split(", ")
        control = int(imm)
        size = {"xmm": 16, "ymm": 32, "zmm": 64}[dst[:3]]
        count = 1 if scalar else size // lane
        mask = 0 if "{k4}" in dst else 0x9cf15c7355a955a9 if "{k1}" in dst else (1 << count) - 1
        right = seed[:64] + bytes(lane) if "PTR" in src else seed[64:128]
        offset = lane if "+" in src else 0
        bcast = "{1to" in src
        result = bytearray(64)
        if scalar:
            result[lane:16] = seed[lane:16]
        mxcsr = initial_mxcsr
        for i in range(count):
            pos = i * lane
            if mask & (1 << i):
                a = int.from_bytes(seed[pos:pos + lane], "little")
                src_pos = offset if bcast else offset + pos
                b = int.from_bytes(right[src_pos:src_pos + lane], "little")
                value, flags = select(a, b, control)
                result[pos:pos + lane] = value.to_bytes(lane, "little")
                if not sae and precision != "bf16":
                    mxcsr |= flags
            elif "{z}" not in dst:
                result[pos:pos + lane] = b"\xcc" * lane
        return (result + struct.pack("<I", mxcsr)).hex().encode()

    return expected


def saturating_cases(precision, lane):
    widths = {8: "xmm", 16: "xmm", 32: "ymm", 64: "zmm"}
    memory = {2: "WORD", 4: "DWORD", 8: "QWORD", 16: "XMMWORD",
              32: "YMMWORD", 64: "ZMMWORD"}
    ops = []
    if precision != "pd":
        ops.extend((f"vcvt{trunc}{precision}2{kind}", lane, bool(trunc))
                   for trunc in ("", "t") for kind in ("ibs", "iubs"))
    if precision in ("ps", "pd"):
        ops.extend((f"vcvtt{precision}2{kind}", size, True)
                   for size, kinds in ((4, ("dqs", "udqs")), (8, ("qqs", "uqqs")))
                   for kind in kinds)
    for op, output, truncate in ops:
        for vl in (16, 32, 64):
            count = vl // max(lane, output)
            source_size = count * lane
            dst, src = f"{widths[count * output]}31", f"{widths[source_size]}27"
            for mask in ("", "{k1}", "{k1}{z}"):
                yield f"{op} {dst}{mask}, {src}"
                yield f"{op} {dst}{mask}, {memory[source_size]} PTR [rdi]"
                yield f"{op} {dst}{mask}, {memory[lane]} PTR [rdi+{lane}]{{1to{count}}}"
            if vl == 64 and precision != "bf16":
                rounding = ("sae",) if truncate else ("rn-sae", "rd-sae", "ru-sae", "rz-sae")
                for mode in rounding:
                    yield f"{op} {dst}{{k1}}{{z}}, {src}, {{{mode}}}"


def saturating_scalar_cases(precision, lane):
    suffix = {"ps": "ss", "pd": "sd"}[precision]
    memory = "DWORD" if lane == 4 else "QWORD"
    for kind in ("sis", "usis"):
        for gpr in ("r9d", "r9"):
            for src in ("xmm27", f"{memory} PTR [rdi+{lane}]", "xmm27, {sae}"):
                yield f"vcvtt{suffix}2{kind} {gpr}, {src}"


def saturating_seeds(precision, lane):
    formats = {"bf16": "f", "ph": "e", "ps": "f", "pd": "d"}
    limits = {
        "bf16": (128.0, 256.0, 2.0 ** 32, -(2.0 ** 63)),
        "ph": (127.5, 255.5, -128.5, -129.0),
        "ps": (127.5, 255.5, -(2.0 ** 31), 2.0 ** 32, -(2.0 ** 63), 2.0 ** 64),
        "pd": (2.0 ** 31 - 0.5, -(2.0 ** 31) - 0.5, 2.0 ** 32, -(2.0 ** 63), 2.0 ** 64),
    }[precision]
    nan = {"bf16": 0x7fc1, "ph": 0x7e01, "ps": 0x7fc00001, "pd": 0x7ff8000000000001}[precision]
    quiet_bit = {"bf16": 6, "ph": 9, "ps": 22, "pd": 51}[precision]
    snan = nan ^ (1 << quiet_bit)

    def fp(value):
        bits = struct.pack("<" + formats[precision], value)
        return bits[2:] if precision == "bf16" else bits

    values = (fp(1.5), fp(-0.75), fp(3.5), nan.to_bytes(lane, "little"),
              fp(float("inf")), fp(float("-inf")), snan.to_bytes(lane, "little"),
              (1).to_bytes(lane, "little"), fp(-0.0), fp(-1.75), *(fp(x) for x in limits))

    def vector(start):
        return b"".join(values[(start + i) % len(values)] for i in range(64 // lane))

    for name, left, right, mxcsr in (
        ("round-nearest", 5, 0, 0x1f80),
        ("round-down", 1, 3, 0x3f80),
        ("round-up-daz", 6, 7, 0x5fc0),
        ("round-zero", 8, 10, 0x7f80),
    ):
        yield name, vector(left) + vector(right) + struct.pack("<I", mxcsr)


def saturating_oracle(precision, lane, seed, scalar=False):
    """Evaluate Chapter 12 with exact integer arithmetic on IEEE encodings."""
    fraction_bits = {"bf16": 7, "ph": 10, "ps": 23, "pd": 52}[precision]
    max_exp = (1 << (8 * lane - 1 - fraction_bits)) - 1
    fraction_mask = (1 << fraction_bits) - 1
    initial_mxcsr, = struct.unpack_from("<I", seed, 128)
    vector_sizes = {"xmm": 16, "ymm": 32, "zmm": 64}
    memory_sizes = {"WORD": 2, "DWORD": 4, "QWORD": 8, "XMMWORD": 16,
                    "YMMWORD": 32, "ZMMWORD": 64}

    def convert(bits, sign, rounding, minimum, maximum):
        exponent = (bits >> fraction_bits) & max_exp
        fraction = bits & fraction_mask
        if exponent == max_exp:
            return (0 if fraction else minimum if sign else maximum), 1
        if exponent == 0 and (precision == "bf16" or
                              precision != "ph" and initial_mxcsr & 0x40):
            return 0, 0
        significand = fraction | ((1 << fraction_bits) if exponent else 0)
        shift = max(exponent, 1) - (max_exp >> 1) - fraction_bits
        value, remainder, denominator = significand << max(shift, 0), 0, 1
        if shift < 0:
            denominator = 1 << -shift
            value, remainder = divmod(significand, denominator)
        if remainder:
            if rounding == 0:
                value += 2 * remainder > denominator or (2 * remainder == denominator and value & 1)
            elif rounding != 3:
                value += sign == (rounding == 1)
        value = -value if sign else value
        if value < minimum or value > maximum:
            return min(maximum, max(minimum, value)), 1
        return value, 0x20 if remainder else 0

    def expected(case):
        op, operands = case.split(" ", 1)
        dst, src, *control = operands.split(", ")
        byte_result = op.endswith(("ibs", "iubs"))
        unsign = op.endswith(("iubs", "udqs", "uqqs", "usis"))
        bcast = "{1to" in src
        memory = "PTR" in src
        offset = int(src.split("+")[1].split("]")[0]) if "+" in src else 0
        if not memory:
            offset = 64
        mxcsr = initial_mxcsr
        rounding = (mxcsr >> 13) & 3
        if control and control[0] != "{sae}":
            rounding = ("{rn-sae}", "{rd-sae}", "{ru-sae}", "{rz-sae}").index(control[0])
        if precision == "bf16":
            rounding = 0
        if op.startswith("vcvtt"):
            rounding = 3

        if scalar:
            output, count = (4 if dst == "r9d" else 8), 1
        else:
            output = lane if byte_result else 8 if op.endswith("qqs") else 4
            if bcast:
                count = int(src.split("{1to")[1].rstrip("}"))
            else:
                source = memory_sizes[src.split()[0]] if memory else vector_sizes[src[:3]]
                count = min(source // lane, vector_sizes[dst[:3]] // output)
        width = 8 if byte_result else 8 * output
        limit = 1 << (width - (not unsign))
        minimum, maximum = (0 if unsign else -limit), limit - 1
        mask = 0x9cf15c7355a955a9 if "{k1}" in dst else (1 << count) - 1
        result = bytearray(64)
        for i in range(count):
            if mask & (1 << i):
                pos = offset + (0 if bcast else i * lane)
                bits = int.from_bytes(seed[pos:pos + lane], "little")
                val, flags = convert(bits, bits >> (8 * lane - 1), rounding, minimum, maximum)
                if not control and precision != "bf16":
                    mxcsr |= flags
                val &= (1 << width) - 1
                result[i * output:(i + 1) * output] = val.to_bytes(output, "little")
            elif "{z}" not in dst:
                result[i * output:(i + 1) * output] = b"\xcc" * output
        if scalar:
            val = int.from_bytes(result[:8], "little")
            result[:32] = struct.pack("<QQQ", 0xffffeeeeeeeeffff, 0x8d5, val) + seed[:8]
        return (result + struct.pack("<I", mxcsr)).hex().encode()

    return expected


def fp8_seed():
    bias = (0x00, 0x01, 0x7f, 0x80, 0xfe, 0xff, 0x40, 0xc0)
    left = [0xae00 | bias[i % len(bias)] for i in range(32)]
    # Keep the bias in each word's low byte while making the memory
    # operand exercise independent FP16 classes and signs.
    for i in range(8):
        left[i] = (0x2300, 0x3c00, 0x0000, 0x8000, 0x7b00, 0xff00, 0x7d00, 0x1300)[i] | bias[i]
    right = [
        0x0000, 0x8000, 0x0080, 0x0100, 0x027f, 0x03ff, 0x0400, 0x13ff,
        0x1400, 0x1401, 0x1d00, 0x223f, 0x23bf, 0x23ff, 0x2400, 0xa3ff,
        0x3c00, 0x3c40, 0x3c80, 0x3d80, 0xbd80, 0x3d7f, 0x5f40, 0x5f41,
        0x5f7f, 0x5f80, 0x7bff, 0x7c00, 0xfc00, 0x7d00, 0xfe7f, 0xffff,
    ]
    return struct.pack("<64HI", *left, *right, 0xffc5)


def magnitude_in_half_units(bits, fraction_bits, bias):
    """Interpret a positive encoding in integer multiples of 2**-24."""
    exponent = bits >> fraction_bits
    fraction = bits & ((1 << fraction_bits) - 1)
    if exponent:
        fraction |= 1 << fraction_bits
    return fraction << (24 + max(exponent, 1) - bias - fraction_bits)


def fp8_oracle(seed):
    left, right = seed[:64], seed[64:128]
    mxcsr = seed[128:]
    grids = {
        hf8: [magnitude_in_half_units(i, 3 if hf8 else 2, 7 if hf8 else 15)
              for i in range((0x7f if hf8 else 0x7c) + 1)]
        for hf8 in (False, True)
    }

    def convert(value, hf8, saturate, bias):
        sign = (value >> 8) & 0x80
        magnitude = value & 0x7fff
        grid = grids[hf8]
        overflow = len(grid) - 1
        if magnitude > 0x7c00:
            return sign | (0x7f if hf8 else (magnitude >> 8) | 2)
        if magnitude == 0x7c00:
            return sign | (overflow - saturate)
        units = magnitude_in_half_units(magnitude, 10, 15)
        index = bisect_right(grid, units) - 1
        if index < overflow:
            distance = units - grid[index]
            interval = grid[index + 1] - grid[index]
            if bias is None:
                index += distance * 2 > interval or (distance * 2 == interval and index & 1)
            else:
                index += distance * 256 >= (256 - bias) * interval
        return sign | (overflow - saturate if index >= overflow else index)

    def expected(case):
        op, operands = case.split(" ", 1)
        dst, *sources = operands.split(", ")
        src = sources[-1]
        widen = op == "vcvthf82ph"
        pair = op.startswith("vcvt2")
        biased = op.startswith("vcvtbias")
        hf8 = "hf8" in op
        saturate = op.endswith("s")
        widths = {"xmm": 16, "ymm": 32, "zmm": 64}
        if widen or pair:
            vl = widths[dst[:3]]
        elif "{1to" in src:
            vl = 2 * int(src.split("{1to")[1].rstrip("}"))
        elif "PTR" in src:
            vl = {"XMMWORD": 16, "YMMWORD": 32, "ZMMWORD": 64}[src.split()[0]]
        else:
            vl = widths[src[:3]]
        lanes = vl if pair else vl // 2
        active = 0x9cf15c7355a955a9 if "{k1}" in dst else (1 << lanes) - 1
        lane_bytes = 2 if widen else 1
        result = bytearray(64)
        offset = int(src.split("+")[1].split("]")[0]) if "+" in src else 0
        for i in range(lanes):
            if not active & (1 << i):
                if "{z}" not in dst:
                    result[i * lane_bytes:(i + 1) * lane_bytes] = b"\xcc" * lane_bytes
                continue
            data = left if "[rdi" in src else right
            if widen:
                value = data[offset + i]
                if value & 0x7f == 0x7f:
                    struct.pack_into("<H", result, 2 * i, 0x7f80 | ((value & 0x80) << 8))
                else:
                    units = grids[True][value & 0x7f]
                    number = units * 2 ** -24
                    struct.pack_into("<e", result, 2 * i, -number if value & 0x80 else number)
            else:
                pos = offset if "{1to" in src else 2 * i
                if pair and i >= vl // 2:
                    data, pos = left, 2 * i - vl
                value, = struct.unpack_from("<H", data, pos)
                result[i] = convert(value, hf8, saturate, left[2 * i] if biased else None)
        return (result + mxcsr).hex().encode()

    return expected


def audit_avx10_2(forms, records, work, require_complete):
    widths = ("128", "256", "512")
    groups = ("AVX512_VNNI_INT8", "AVX512_VNNI_INT16", "AVX512_VNNI_FP16",
              "AVX512_MEDIAX", "AVX512_FP16_CONVERT", "AVX512_FP8_CONVERT",
              "AVX512_SAT_CVT", "AVX512_SAT_CVT_DS", "AVX512_MINMAX", "AVX10_2_BF16", "SM4")
    isa_sets = {f"{name}_{width}" for name in (*groups, "AVX10_MOVRS") for width in widths}
    isa_sets.update(("AVX512_COM_EF_SCALAR", "AVX512_SAT_CVT_DS_SCALAR",
                     "AVX512_MINMAX_SCALAR", "AVX512_MOVZXC_128", "AVX10_2_BF16_SCALAR"))
    audit_isa_sets(forms, records, work, isa_sets, "AVX10.2", require_complete)


def audit_isa_sets(forms, records, work, isa_sets, name, require_complete):
    inventory = subprocess.check_output([forms, "--all"], text=True).splitlines()
    expected = {line for line in inventory[1:] if line.split("\t")[2] in isa_sets}
    verified = {row for path in records
                for row in subprocess.check_output([forms, "--all", path], text=True).splitlines()[1:]}
    remaining = expected - verified
    unexpected = verified - expected
    (work / "verified-forms.tsv").write_text("\n".join([inventory[0], *sorted(expected & verified)]) + "\n")
    (work / "remaining-forms.tsv").write_text("\n".join([inventory[0], *sorted(remaining)]) + "\n")
    print(f"{len(expected & verified)} of {len(expected)} selected {name} Intel XED forms verified")
    if not expected or unexpected or (require_complete and remaining):
        raise SystemExit(f"{name} form audit failed ({len(remaining)} missing, {len(unexpected)} unexpected)")


def bmm_cases(seed):
    left, right, mxcsr = seed[:64], seed[64:128], seed[128:]
    cases = {}
    for length, width in enumerate((16, 32, 64)):
        for loc, p0, modrm, disp, data in (
                ("reg", 0x06, 0xfb, (), right),
                ("mem", 0x66, 0x3f, (), left),
                ("disp8", 0x66, 0x7f, (1,), left[width:].ljust(64, b"\0"))):
            for control, zero in ((0, False), (1, False), (1, True)):
                p2 = (0x80 if zero else 0) | (length << 5) | 8 | control
                raw = (0x62, p0, 0x7c, p2, 0x81, modrm, *disp)
                case = ".byte " + ",".join(hex(b) for b in raw) + f" # VBITREV {width}, {loc}"
                mask = 0x9cf15c7355a955a9 if control else (1 << width) - 1
                outcome = bytes(int(f"{data[i]:08b}"[::-1], 2) if mask & (1 << i) else
                                (0 if zero else 0xcc) for i in range(width))
                cases[case] = (outcome.ljust(64, b"\0") + mxcsr).hex().encode()
            if width == 16:
                continue
            for xor in (False, True):
                p1 = 0xec if xor else 0x6c    # VVVV selects register 18.
                raw = (0x62, p0, p1, length << 5, 0x80, modrm, *disp)
                op = "VBMACXOR" if xor else "VBMACOR"
                case = ".byte " + ",".join(hex(b) for b in raw) + f" # {op} {width}, {loc}"
                outcome = bytearray(64)
                for base in range(0, width, 32):
                    a = struct.unpack_from("<16H", left, base)
                    b = struct.unpack_from("<16H", data, base)
                    for i in range(16):
                        row = 0
                        for j in range(16):
                            count = sum(((a[i] >> n) & 1) * ((b[n] >> j) & 1) for n in range(16))
                            row |= ((count & 1) if xor else bool(count)) << j
                        row = row ^ 0xcccc if xor else row | 0xcccc
                        struct.pack_into("<H", outcome, base + 2*i, row)
                cases[case] = (outcome + mxcsr).hex().encode()
    return cases


def aux2_moves(seed):
    left, right, mxcsr = seed[:64], seed[64:128], seed[128:]
    unpack, narrow, stores = {}, {}, {}
    writemask = 0x9cf15c7355a955a9
    for length, width in enumerate((16, 32, 64)):
        for loc, p0, modrm, disp, data in (
                ("reg", 0x03, 0xfb, (), right),
                ("mem", 0x63, 0x3f, (), left),
                ("disp8", 0x63, 0x7f, (1,), left[width:].ljust(64, b"\0"))):
            for size in range(8):
                for start in range(4):
                    for control, zero in ((0, False), (1, False), (1, True)):
                        immediate = (size << 2) | start | (0xe0 if zero else 0)
                        p2 = (0x80 if zero else 0) | (length << 5) | 8 | control
                        raw = (0x62, p0, 0x7c, p2, 0x3d, modrm, *disp, immediate)
                        case = ".byte " + ",".join(map(hex, raw)) + f" # VUNPACKB {width}, {loc}"
                        bits = max(2, size)
                        block = start if bits == 2 else min(start, 1) if bits <= 4 else 0
                        packed = int.from_bytes(data[:width], "little") >> (block * bits * width)
                        result = bytearray(64)
                        for i in range(width):
                            value = packed & ((1 << bits) - 1)
                            if zero and value & (1 << (bits - 1)):
                                value -= 1 << bits
                            result[i] = value & 255 if not control or writemask & (1 << i) else (
                                0 if zero else 0xcc)
                            packed >>= bits
                        unpack[case] = (result + mxcsr).hex().encode()
        count = width // 4
        for loc, p0, modrm, disp, target, start in (
                ("reg", 0x82, 0xd7, (), narrow, 0),
                ("mem", 0xe2, 0x17, (), stores, 0),
                ("disp8", 0xe2, 0x57, (1,), stores, count)):
            for control, zero in ((0, False), (1, False), (1, True)):
                if zero and loc != "reg":
                    continue
                p2 = (0x80 if zero else 0) | (length << 5) | 8 | control
                raw = (0x62, p0, 0x7e, p2, 0x41, modrm, *disp)
                case = ".byte " + ",".join(map(hex, raw)) + f" # VPMOVSSDB {width}, {loc}"
                result = bytearray(left) if loc != "reg" else bytearray(64)
                for i, value in enumerate(struct.unpack_from(f"<{count}i", left)):
                    if not control or writemask & (1 << i):
                        result[start + i] = max(-127, min(127, value)) & 255
                    elif loc == "reg" and not zero:
                        result[i] = 0xcc
                target[case] = (result + mxcsr).hex().encode()
    return unpack, narrow, stores


def aux2_fp32_to_fp8(seed):
    left, right, mxcsr = seed[:64], seed[64:128], seed[128:]
    results = {}
    writemask = 0x9cf15c7355a955a9

    def units(bits, fraction_bits, exponent_bias):
        exponent, fraction = divmod(bits, 1 << fraction_bits)
        if exponent:
            fraction |= 1 << fraction_bits
        return fraction << (149 + max(exponent, 1) - exponent_bias - fraction_bits)

    grids = {bf8: [units(x, 2 if bf8 else 3, 15 if bf8 else 7)
                   for x in range((0x7c if bf8 else 0x7f) + 1)]
             for bf8 in (False, True)}

    def convert(value, bf8, saturate, rounding, bias):
        sign = (value >> 24) & 0x80
        magnitude = value & 0x7fffffff
        grid = grids[bf8]
        overflow = len(grid) - 1
        if magnitude > 0x7f800000:
            return sign | ((0x7e | ((magnitude >> 21) & 1)) if bf8 else 0x7f)
        if magnitude == 0x7f800000:
            return sign | (overflow - saturate)
        if magnitude < 0x800000:
            return sign
        if rounding == "bias":
            magnitude += bias & (0x1fffff if bf8 else 0xfffff)
        number = units(magnitude, 23, 127)
        index = bisect_right(grid, number) - 1
        if index < overflow:
            remainder = number - grid[index]
            spacing = grid[index+1] - grid[index]
            if rounding == "rne":
                index += 2 * remainder > spacing or (2 * remainder == spacing and index & 1)
            elif rounding == "rto":
                index |= bool(remainder)
        if not bf8 and rounding == "bias" and grid[0x7f] <= number < 2 * grid[0x78]:
            # In the finite shared exponent, biased narrowing preserves the NaN code.
            return sign | 0x7f
        return sign | (overflow - saturate if index >= overflow else index)

    for length, width in enumerate((16, 32, 64)):
        for opcode in range(0x38, 0x3c):
            bf8 = bool(opcode & 1)
            saturate = bool(opcode & 2)
            for rounding, encoding, v in (("rne", 0x7e, 8), ("rto", 0x7d, 8), ("bias", 0x6c, 0)):
                if bf8 and rounding == "rto":
                    continue
                for loc, p0, modrm, displacement, broadcast, data in (
                        ("reg", 0x05, 0xfb, (), False, right),
                        ("mem", 0x65, 0x3f, (), False, left),
                        ("disp8", 0x65, 0x7f, (1,), False, left[width:].ljust(64, b"\0")),
                        ("broadcast", 0x65, 0x7f, (1,), True, left[4:8])):
                    for control, zero in ((0, False), (1, False), (1, True)):
                        p2 = (0x80 if zero else 0) | (length << 5) | (0x10 if broadcast else 0) | v | control
                        raw = (0x62, p0, encoding, p2, opcode, modrm, *displacement)
                        op = f"VCVTPS2{'BF8' if bf8 else 'HF8'}{'S' if saturate else ''}"
                        case = ".byte " + ",".join(map(hex, raw)) + f" # {op} {width}, {rounding}, {loc}"
                        result = bytearray(64)
                        for i in range(width // 4):
                            if control and not writemask & (1 << i):
                                result[i] = 0 if zero else 0xcc
                                continue
                            value, = struct.unpack_from("<I", data, 0 if broadcast else 4 * i)
                            bias, = struct.unpack_from("<I", left, 4 * i)
                            result[i] = convert(value, bf8, saturate, rounding, bias)
                        results[case] = (result + mxcsr).hex().encode()
    return results


def aux2_packed_float(seed):
    left, right, mxcsr = seed[:64], seed[64:128], seed[128:]
    vectors, stores = {}, {}
    writemask = 0x9cf15c7355a955a9

    def units(magnitude, fraction_bits, exponent_bias):
        exponent, fraction = divmod(magnitude, 1 << fraction_bits)
        if exponent:
            fraction |= 1 << fraction_bits
        return fraction << (16 + max(exponent, 1) - exponent_bias - fraction_bits)

    fp4_grid = [units(x, 1, 1) for x in range(8)]
    fp6_grid = {bf8: [units(x, 2 if bf8 else 3, 3 if bf8 else 1) for x in range(32)]
                for bf8 in (True, False)}
    hf8_grid = {units(x, 3, 7): x for x in range(0x7f)}

    def fp8_to_small(value, bf8, bits):
        magnitude = value & 0x7f
        sign = (value >> 7) << (bits - 1)
        grid = fp4_grid if bits == 4 else fp6_grid[bf8]
        if magnitude >= (0x7c if bf8 else 0x7f):
            return sign | (len(grid) - 1)
        number = units(magnitude, 2 if bf8 else 3, 15 if bf8 else 7)
        nearest = min(range(len(grid)), key=lambda i: (abs(number - grid[i]), i & 1))
        return sign | nearest

    def fp8_to_single(value, bf8):
        magnitude = value & 0x7f
        sign = (value >> 7) << 31
        if bf8 and magnitude >= 0x7c:
            payload = ((magnitude & 3) | 2) << 21 if magnitude != 0x7c else 0
            return struct.pack("<I", sign | 0x7f800000 | payload)
        if not bf8 and magnitude == 0x7f:
            return struct.pack("<I", sign | 0x7ff00000)
        number = units(magnitude, 2 if bf8 else 3, 15 if bf8 else 7) / 65536
        return struct.pack("<f", -number if sign else number)

    for length, width in enumerate((16, 32, 64)):
        for bf8 in (False, True):
            for bits in (4, 6):
                opcode = 0x3d if bits == 4 else (0x3e if bf8 else 0x3c)
                vals = [(vectors, 0x85, 0xd7, (), "reg")]
                if bits == 4:
                    vals.extend(((stores, 0xe5, 0x17, (), "mem"),
                                 (stores, 0xe5, 0x57, (1,), "disp8")))
                for cases, p0, modrm, disp, loc in vals:
                    p1 = 0xfe if bf8 else 0x7e
                    raw = (0x62, p0, p1, (length << 5) | 8, opcode, modrm, *disp)
                    case = ".byte " + ",".join(map(hex, raw)) + f" # FP8 to FP{bits} {width}, {loc}"
                    packed = sum(fp8_to_small(value, bf8, bits) << (bits * i)
                                 for i, value in enumerate(left[:width]))
                    data = packed.to_bytes(width * bits // 8, "little")
                    if loc == "reg":
                        result = data.ljust(64, b"\0")
                    else:
                        offset = len(data) if disp else 0
                        result = left[:offset] + data + left[offset + len(data):]
                    cases[case] = (result + mxcsr).hex().encode()

        for kind, p1, opcode, input_size in (
                ("bf8", 0xfc, 0x36, width // 4), ("hf8", 0x7c, 0x36, width // 4),
                ("fp4", 0x7c, 0x37, width // 2),
                ("bf6", 0xfd, 0x37, width), ("hf6", 0x7d, 0x37, width)):
            inputs = [(0x05, 0xfb, (), right, "reg")]
            if kind in ("bf8", "hf8", "fp4"):
                inputs.append((0x65, 0x3f, (), left, "mem"))
                for disp in range(1, 64 // input_size):
                    inputs.append((0x65, 0x7f, (disp,), left[disp * input_size:], "disp8"))
            lane = 4 if kind in ("bf8", "hf8") else 1
            for p0, modrm, disp, source, loc in inputs:
                for control, zero in ((0, False), (1, False), (1, True)):
                    p2 = (length << 5) | (0x80 if zero else 0) | 8 | control
                    raw = (0x62, p0, p1, p2, opcode, modrm, *disp)
                    case = ".byte " + ",".join(map(hex, raw)) + f" # Widen {kind} {width}, {loc}"
                    result = bytearray(64)
                    packed = int.from_bytes(source, "little")
                    for i in range(width // lane):
                        if control and not writemask & (1 << i):
                            data = bytes([0 if zero else 0xcc]) * lane
                        elif lane == 4:
                            data = fp8_to_single(source[i], kind == "bf8")
                        else:
                            bits = 4 if kind == "fp4" else 6
                            value = (packed >> (bits * i)) & ((1 << bits) - 1)
                            magnitude = value & ((1 << (bits - 1)) - 1)
                            number = units(magnitude, 1 if bits == 4 else 2 if kind == "bf6" else 3,
                                           3 if kind == "bf6" else 1)
                            data = bytes((hf8_grid[number] | ((value >> (bits - 1)) << 7),))
                        result[i * lane:(i + 1) * lane] = data
                    vectors[case] = (result + mxcsr).hex().encode()
    return vectors, stores


def fp16_cases(group):
    ptr = {2: "WORD", 4: "DWORD", 8: "QWORD", 16: "XMMWORD", 32: "YMMWORD", 64: "ZMMWORD"}
    vec = {8: "xmm", 16: "xmm", 32: "ymm", 64: "zmm"}
    binary = ("add", "sub", "mul", "div", "min", "max", "scalef")
    fused = ("fmadd", "fmsub", "fnmadd", "fnmsub")
    complex_ops = ("fmulc", "fcmulc", "fmaddc", "fcmaddc")
    conversion_kinds = {8: ("pd", "qq", "uqq"), 4: ("ps", "dq", "udq"), 2: ("w", "uw")}
    if group == "stores":
        yield "vmovw WORD PTR [rdi], xmm18"
        for mask in ("", "{k1}"):
            yield f"vmovsh WORD PTR [rdi]{mask}, xmm18"
        return
    if group == "opmask":
        for op in ("vcomish", "vucomish"):
            for source in ("xmm27", "WORD PTR [rdi]"):
                yield f"{op} xmm18, {source}"
        for op in ("vcvtsh2si", "vcvttsh2si", "vcvtsh2usi", "vcvttsh2usi"):
            for dest in ("r9", "r9d"):
                for source in ("xmm27", "WORD PTR [rdi]"):
                    yield f"{op} {dest}, {source}"
        yield "vmovw r9d, xmm18"
        for width in ("xmm", "ymm", "zmm"):
            for kind in ("ph", "sh") if width == "xmm" else ("ph",):
                for mask in ("", "{k1}"):
                    ptr_type = "WORD" if kind == "sh" else {"xmm": "XMMWORD", "ymm": "YMMWORD",
                                                         "zmm": "ZMMWORD"}[width]
                    for src in (f"{width}27", f"{ptr_type} PTR [rdi]"):
                        for imm in (0, 1, 7, 15, 17, 31):
                            yield f"vcmp{kind} k3{mask}, {width}18, {src}, {imm}"
                        for imm in (1, 2, 4, 32, 64, 128, 255):
                            yield f"vfpclass{kind} k3{mask}, {src}, {imm}"
        return
    widths = (16, 32, 64) if group != "scalar" else (16,)
    for size in widths:
        width = vec[size]
        dst, lhs, rhs = (f"{width}{reg}" for reg in (31, 18, 27))
        mem = f"{ptr[size]} PTR [rdi]"
        if group == "scalar":
            for source in ("xmm27", "WORD PTR [rdi]"):
                for mask in ("", "{k1}", "{k1}{z}"):
                    for op in (*binary, "sqrt", "getexp"):
                        yield f"v{op}sh {dst}{mask}, {lhs}, {source}"
                    for op in ("getmant", "rndscale", "reduce"):
                        for imm in (0, 3, 9, 0xf2):
                            yield f"v{op}sh {dst}{mask}, {lhs}, {source}, {imm}"
                    for kind, original, converted in (("ss", "DWORD PTR [rdi]", "sh"),
                                                       ("sd", "QWORD PTR [rdi]", "sh"),
                                                       ("sh", "WORD PTR [rdi]", "ss"),
                                                       ("sh", "WORD PTR [rdi]", "sd")):
                        yield f"vcvt{kind}2{converted} {dst}{mask}, {lhs}, {rhs if source == rhs else original}"
                    yield f"vmovsh {dst}{mask}, " + (source if source != rhs else f"{lhs}, {source}")
                    for op in fused:
                        for order in (132, 213, 231):
                            yield f"v{op}{order}sh {dst}{mask}, {lhs}, {source}"
                    for op in complex_ops:
                        arg = "[rdi]" if source != rhs else rhs
                        yield f"v{op}sh {dst}{mask}, {lhs}, {arg}"
            for op in ("vcvtsi2sh", "vcvtusi2sh"):
                for source in ("r9", "r9d", "QWORD PTR [rdi]", "DWORD PTR [rdi]"):
                    yield f"{op} {dst}, {lhs}, {source}"
            for source in ("r9d", "WORD PTR [rdi]"):
                yield f"vmovw {dst}, {source}"
            continue
        for mask in ("", "{k1}", "{k1}{z}"):
            sources = (rhs, mem, f"WORD PTR [rdi]{{1to{size // 2}}}")
            if group == "estimates":
                for op in ("vrcp", "vrsqrt"):
                    for source in sources:
                        yield f"{op}ph {dst}{mask}, {source}"
                    if size == 16:
                        for source in (rhs, "WORD PTR [rdi]"):
                            yield f"{op}sh {dst}{mask}, {lhs}, {source}"
                continue
            for source in sources:
                for op in binary:
                    yield f"v{op}ph {dst}{mask}, {lhs}, {source}"
                for op in ("sqrt", "getexp"):
                    yield f"v{op}ph {dst}{mask}, {source}"
                for op in ("getmant", "rndscale", "reduce"):
                    for imm in (0, 3, 9, 0xf2):
                        yield f"v{op}ph {dst}{mask}, {source}, {imm}"
                for op in (*fused, "fmaddsub", "fmsubadd"):
                    for order in (132, 213, 231):
                        yield f"v{op}{order}ph {dst}{mask}, {lhs}, {source}"
            for source in (rhs, mem, f"DWORD PTR [rdi]{{1to{size // 4}}}"):
                for op in complex_ops:
                    yield f"v{op}ph {dst}{mask}, {lhs}, {source}"
            for lane, kinds in conversion_kinds.items():
                count = size // lane
                half_dst = f"{vec[max(8, count * 2)]}31"
                for kind in kinds:
                    op = f"vcvt{kind}2ph" + ("x" if kind == "ps" else "")
                    for source in (rhs, mem, f"{ptr[lane]} PTR [rdi]{{1to{count}}}"):
                        yield f"{op} {half_dst}{mask}, {source}"
            for lane, kinds in conversion_kinds.items():
                count = size // lane
                half_size = count * 2
                half_src = f"{vec[max(8, half_size)]}27"
                for kind in kinds:
                    ops = [f"vcvtph2{kind}" + ("x" if kind == "ps" else "")]
                    if kind not in ("ps", "pd"):
                        ops.append(f"vcvttph2{kind}")
                    for op in ops:
                        for source in (half_src, f"{ptr[half_size]} PTR [rdi]",
                                       f"WORD PTR [rdi]{{1to{count}}}"):
                            yield f"{op} {dst}{mask}, {source}"


def fp16_estimate_matches(case, ref, actual):
    op, operands = case.split(" ", 1)
    dest = operands.split(",", 1)[0]
    count = 1 if op.endswith("sh") else {"xmm": 8, "ymm": 16, "zmm": 32}[dest[:3]]
    expected = bytes.fromhex(ref.decode())
    result = bytes.fromhex(actual.decode())
    if expected[2 * count:] != result[2 * count:]:
        return False
    for i in range(count):
        want, = struct.unpack_from("<H", expected, 2 * i)
        got, = struct.unpack_from("<H", result, 2 * i)
        if want == got:
            continue
        if (want ^ got) & 0x8000 or max(want & 0x7fff, got & 0x7fff) > 0x7c00 or abs(want - got) > 1:
            return False
    return True


def fp16_exact_matches(case, ref, actual):
    if ref == actual or not case.startswith("vgetmant"):
        return ref == actual
    # Intel specifies signed one for zero and infinity. Bochs returns
    # signed infinity for these inputs in its half-precision implementation.
    expected = bytes.fromhex(ref.decode())
    result = bytes.fromhex(actual.decode())
    op, operands = case.split(" ", 1)
    count = 1 if op.endswith("sh") else {"xmm": 8, "ymm": 16, "zmm": 32}[operands[:3]]
    if expected[2 * count:] != result[2 * count:]:
        return False
    for i in range(count):
        want, = struct.unpack_from("<H", expected, 2 * i)
        got, = struct.unpack_from("<H", result, 2 * i)
        if want != got and not (want & 0x7fff == 0x7c00 and got == want - 0x4000):
            return False
    return True


def run_bochs(encoded, bochs, vgarom, work, group, model, features, seed):
    source = []
    indexed = group in ("gather", "scatter")
    apx = group == "apx-opmask"
    group = "opmask" if apx else group
    init = {"opmask": "seed_masks", "mask-pair": "seed_mask_pair", "low-vector": "seed_low_vector"}.get(
        group, "seed_indexed" if indexed else "seed_vectors")
    dump = {"opmask": "print_masks", "vectors": "print_zmm", "stores": "print_store",
            "gather": "print_gather", "scatter": "print_scatter", "mask-pair": "print_mask_pair",
            "low-vector": "print_low_vector"}[group]
    for insn in encoded:
        source.extend((f"call {init}", ".byte " + ",".join(f"{value:#x}" for value in insn), f"call {dump}"))
    (work / "avx512-cases.inc").write_text("\n".join(source) + "\n")
    flags = ["--defsym", "TEST_APX=1"] if apx else []
    if seed:
        flags.extend(("--defsym", "TEST_VECTOR_SEED=1"))
    subprocess.run(["as", "--64", *flags, "-o", "oracle.o", HERE / "avx512-bochs.S"], cwd=work, check=True)
    subprocess.run(["ld", "-m", "elf_x86_64", "-Ttext", "0", "-e", "start", "--oformat", "binary",
                    "-o", "oracle.rom", "oracle.o"], cwd=work, check=True)
    ref = tcg.bochs(work, bochs, vgarom, model, features)
    return re.findall(rb"^[a-f0-9]{152}$" if indexed else rb"^[a-f0-9]{136}$",
                      ref.stdout, re.MULTILINE)


def compare(cases, cores, bochs, vgarom, work, group="vectors", matches=None,
            model="corei7_skylake_x", features=None, seed=None, oracle=None):
    work.mkdir(parents=True, exist_ok=True)
    encoded = encode(cases, work)
    records = work / "instruction-records.bin"
    records.write_bytes(b"".join(bytes((len(code),)) + code for code in encoded))
    seed_path = work / "vector-seed.bin"
    if seed is not None:
        seed_path.write_bytes(seed)
    ref = run_bochs(encoded, bochs, vgarom, work, group, model, features, seed)
    if len(ref) != len(cases):
        next_case = cases[len(ref)] if len(ref) < len(cases) else "shutdown"
        raise SystemExit(f"Bochs returned {len(ref)} results for {len(cases)} cases before {next_case}")
    reference = "Bochs"
    if oracle:
        specified = [oracle(case) for case in cases]
        reference = "Bochs and Intel-derived results" if None in specified else "Intel-derived results"
        expected = [value if value is not None else observed for value, observed in zip(specified, ref)]
        differences = [case for case, observed, specified in zip(cases, ref, expected) if observed != specified]
        (work / "bochs-oracle-differences.txt").write_text("".join(case + "\n" for case in differences))
        print(f"Bochs differs from the Intel-derived reference in {len(differences)} cases in {work.name}")
        ref = expected
    for core in cores:
        actual = subprocess.check_output([core, group, records, *([seed_path] if seed else [])]).splitlines()
        if len(actual) != len(cases):
            raise SystemExit(f"{core.name} returned {len(actual)} results for {len(cases)} cases")
        for name, expected_result, aemu_result in zip(cases, ref, actual):
            agree = matches(name, expected_result, aemu_result) if matches else expected_result == aemu_result
            if not agree:
                raise SystemExit(f"{core.name}: {name}\n{reference}: {expected_result.decode()}\n"
                                 f" AEMU: {aemu_result.decode()}")
    mode = "both modes" if len(cores) == 2 else "Linux-user mode"
    print(f"{len(cases)} AVX-512 {group} cases agree with {reference} in {mode}")
    return records


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--work-dir", type=Path, required=True)
    parser.add_argument("--bochs", type=Path, required=True)
    parser.add_argument("--vgarom", type=Path, required=True)
    parser.add_argument("--forms", type=Path, help="XED-linked avx512-forms executable")
    parser.add_argument("--require-complete", action="store_true",
                        help="fail if any form in the selected XED inventory has no differential case")
    parser.add_argument("--extensions-only", action="store_true",
                        help="test AVX-512 extensions beyond x86-64-v4")
    parser.add_argument("--test-apx", action="store_true",
                        help="include EVEX KMOV when the Bochs build supports APX")
    parser.add_argument("--avx10-2-only", action="store_true",
                        help="test the implemented AVX10.2 instruction forms")
    parser.add_argument("--bmm-only", action="store_true", help="test AVX10 bit matrix multiply")
    parser.add_argument("--aux2-only", action="store_true", help="test the AVX10 V2 AUX instruction forms")
    args = parser.parse_args()
    if args.require_complete and not args.forms:
        parser.error("--require-complete needs --forms")
    work, build = args.work_dir.resolve(), args.build_dir.resolve()
    work.mkdir(parents=True, exist_ok=True)
    cores = []
    cc = shlex.split(os.environ.get("HOST_CC", "cc"))
    for mode, flags in (("user", ["-DCONFIG_USER_ONLY"]), ("system", [])):
        core = work / f"avx512-core-{mode}"
        subprocess.run([*cc, "-std=gnu11", "-Wall", "-Werror", "-DTARGET_X86_64", *flags,
                        "-I.", "-Iinclude", "-Itarget/i386", HERE / "avx512-core.c", "-o", core,
                        f"-L{build}", f"-laemu-{mode}-x86_64", f"-Wl,-rpath,{build}"], cwd=ROOT, check=True)
        subprocess.run([core], check=True)
        cores.append(core)
    bochs, vgarom = args.bochs.resolve(), args.vgarom.resolve()
    if args.aux2_only:
        records = []

        def compare_aux2(cases, path, seed, group="vectors"):
            records.append(compare(list(cases), cores, bochs, vgarom, work / path, group,
                                   model="sapphire_rapids", features="avx10_1,avx10_2,amx_avx512,ace",
                                   seed=seed, oracle=cases.__getitem__))

        boundaries = (
            (0, 0x807fffff, 0x00800000, 0x800000, 0x7f800000, 0xff800000, 0x7fa00001, 0xffc00001,
             0x3a7fffff, 0x3a800000, 0x3a800001, 0x3b000000, 0x3c700000, 0x3b400000, 0x37900000, 0x37000000),
            (0x43e00000, 0x43e80001, 0x43efffff, 0x43f00000, 0x43f00001, 0x44000000, 0x47700000, 0x476fffff,
             0x47700001, 0x3f880000, 0x3f980000, 0xbf900000, 0x385fffff, 0x38600001, 0x3c780000, 0xba807fff),
        )
        for i, data in enumerate(boundaries):
            other = boundaries[1-i]
            seed = struct.pack("<33I", *other, *data, 0x6004)
            compare_aux2(aux2_fp32_to_fp8(seed), f"fp32-to-fp8-{i}", seed)
        seed = struct.pack("<16i", -2147483648, -128, 127, 2147483647, -129, -127, 128, 0,
                           1, -1, -126, 126, -2808, 48231, 127, -120)
        seed += bytes(random.Random(8251).sample(range(256), 64)) + struct.pack("<I", 0x6004)
        unpack, narrow, stores = aux2_moves(seed)
        for name, group, cases in (("unpack", "vectors", unpack), ("narrow", "vectors", narrow),
                                   ("stores", "stores", stores)):
            compare_aux2(cases, name, seed, group)
        for i in range(4):
            data = bytes(range(i * 64, (i + 1) * 64))
            seed = data + data[::-1] + struct.pack("<I", 0x6004)
            vectors, stores = aux2_packed_float(seed)
            compare_aux2(vectors, f"packed-{i}", seed)
            compare_aux2(stores, f"packed-stores-{i}", seed, "stores")
        if args.forms:
            audit_isa_sets(args.forms.resolve(), records, work,
                           {f"AVX10_V2_AUX_{width}" for width in (128, 256, 512)},
                           "AVX10_V2_AUX", args.require_complete)
        return
    if args.bmm_only:
        records = []
        rng = random.Random(6502)
        for name, mask in (("dense", 0xffff), ("sparse", 0x1033)):
            seed = struct.pack("<64HI", *(rng.getrandbits(16) & mask for _ in range(64)), 0x6004)
            cases = bmm_cases(seed)
            records.append(compare(list(cases), cores, bochs, vgarom, work / name,
                                   model="sapphire_rapids", features="avx10_1,avx10_2,avx512bmm",
                                   seed=seed, oracle=cases.__getitem__))
        if args.forms:
            audit_isa_sets(args.forms.resolve(), records, work,
                           {f"AVX10_BMM_{w}" for w in (128, 256, 512)},
                           "AVX10_BMM", args.require_complete)
        return
    if args.avx10_2_only:
        records = compare(list(avx10_2_cases()), cores, bochs, vgarom, work / "avx10-2",
                          model="sapphire_rapids", features="avx10_1,avx10_2,sm4")
        seed = fp8_seed()
        fp8 = compare(list(fp8_cases()), cores, bochs, vgarom, work / "fp8",
                      model="sapphire_rapids", features="avx10_1,avx10_2",
                      seed=seed, oracle=fp8_oracle(seed))
        comx = [
            compare(cases, cores, bochs, vgarom, work / "comx" / name, "opmask",
                    model="sapphire_rapids", features="avx10_1,avx10_2", seed=seed)
            for name, cases, seed in comx_cases()
        ]
        movrs = compare(list(movrs_cases()), cores, bochs, vgarom, work / "movrs",
                        model="sapphire_rapids", features="avx10_1,avx10_2,avx10_2_movrs,movrs")
        saturating = []
        for precision, lane in (("bf16", 2), ("ph", 2), ("ps", 4), ("pd", 8)):
            for name, seed in saturating_seeds(precision, lane):
                folder = work / "saturating" / f"{precision}-{name}"
                saturating.append(compare(list(saturating_cases(precision, lane)),
                                          cores, bochs, vgarom, folder / "vector",
                                          model="sapphire_rapids", features="avx10_1,avx10_2",
                                          seed=seed, oracle=saturating_oracle(precision, lane, seed)))
                if precision in ("ps", "pd"):
                    saturating.append(compare(list(saturating_scalar_cases(precision, lane)),
                                              cores, bochs, vgarom, folder / "scalar", "opmask",
                                              model="sapphire_rapids", features="avx10_1,avx10_2", seed=seed,
                                              oracle=saturating_oracle(precision, lane, seed, scalar=True)))
        minmax = []
        for precision, lane in (("bf16", 2), ("ph", 2), ("ps", 4), ("pd", 8)):
            for scalar in (False,) if precision == "bf16" else (False, True):
                kind = "scalar" if scalar else "packed"
                cases = list(minmax_cases(precision, lane, scalar))
                for i, seed in minmax_seeds(precision, lane, scalar):
                    minmax.append(compare(cases, cores, bochs, vgarom,
                                          work / "minmax" / f"{precision}-{kind}-{i}",
                                          model="sapphire_rapids", features="avx10_1,avx10_2",
                                          seed=seed, oracle=minmax_oracle(precision, lane, seed, scalar)))
        partial_moves = [
            compare(list(partial_move_cases(kind == "stores")), cores, bochs, vgarom,
                    work / f"partial-move-{kind}", kind, model="sapphire_rapids",
                    features="avx10_1,avx10_2")
            for kind in ("vectors", "stores")
        ]
        bf16 = []
        for seed_name, seed in bf16_seeds():
            for kind in ("vectors", "masks", "comi", "estimates"):
                bf16.append(compare(list(bf16_cases(kind)), cores, bochs, vgarom,
                                    work / "bf16" / f"{seed_name}-{kind}",
                                    "opmask" if kind in ("masks", "comi") else "vectors",
                                    model="sapphire_rapids", features="avx10_1,avx10_2", seed=seed,
                                    oracle=bf16_arithmetic_oracle(seed) if kind == "vectors" else None,
                                    matches=bf16_estimate_matches(seed) if kind == "estimates" else None))
        if args.forms:
            audit_avx10_2(args.forms.resolve(),
                          (records, fp8, *comx, movrs, *saturating, *minmax, *partial_moves, *bf16),
                          work, args.require_complete)
        return
    if args.extensions_only:
        for group in ("vectors", "stores", "mask-pair", "low-vector"):
            features = {
                "vectors": "avx512bf16",
                "low-vector": "avx_vnni,avx_vnni_int8,avx_vnni_int16,avx_ifma,avx_ne_convert,sha512,sm3,sm4",
            }.get(group)
            compare(list(extension_cases(group)), cores, bochs, vgarom, work / group,
                    group, model="corei7_icelake_u", features=features)
        for group in ("vectors", "scalar", "opmask", "stores", "estimates"):
            compare(list(fp16_cases(group)), cores, bochs, vgarom, work / f"fp16-{group}",
                    group if group in ("opmask", "stores") else "vectors",
                    matches=fp16_estimate_matches if group == "estimates" else fp16_exact_matches,
                    model="sapphire_rapids")
        scalar = [f"{op} {size} PTR [rdi], {reg}"
                  for op in ("aadd", "aand", "aor", "axor")
                  for size, reg in (("DWORD", "r9d"), ("QWORD", "r9"))]
        scalar += [f"movrs {reg}, [rdi+1]" for reg in ("r9b", "r9w", "r9d", "r9")]
        compare(scalar, cores, bochs, vgarom, work / "scalar", "opmask",
                model="corei7_icelake_u", features="rao_int,movrs")
        if args.test_apx:
            cases = []
            for kind, memory in (("b", "BYTE"), ("w", "WORD"), ("d", "DWORD"), ("q", "QWORD")):
                op = f"{{evex}} kmov{kind}"
                reg = "r9" if kind == "q" else "r9d"
                mem = f"{memory} PTR [rdi]"
                for dst, src in (("k3", "k2"), ("k3", mem), (mem, "k2"), ("k3", reg), (reg, "k2")):
                    cases.append(f"{op} {dst}, {src}")
            compare(cases, cores, bochs, vgarom, work / "apx-opmask", "apx-opmask",
                    model="corei7_icelake_u", features="apx")
        return
    vectors = compare(list(assembly_cases()), cores, bochs, vgarom, work / "vectors")
    masks = compare(list(mask_cases()), cores, bochs, vgarom, work / "opmask", "opmask")
    floats = compare(list(float_cases()), cores, bochs, vgarom, work / "float")
    stores = compare(list(store_cases()), cores, bochs, vgarom, work / "stores", "stores")
    shifts = compare(list(shift_cases()), cores, bochs, vgarom, work / "shifts")
    integer_moves = compare(list(integer_move_cases()), cores, bochs, vgarom, work / "integer-moves")
    integer_stores = compare(list(integer_move_cases(stores=True)), cores, bochs, vgarom,
                             work / "integer-stores", "stores")
    integer_arithmetic = compare(list(integer_arithmetic_cases()), cores, bochs, vgarom,
                                 work / "integer-arithmetic")
    select = compare(list(select_cases()), cores, bochs, vgarom, work / "select")
    broadcasts = compare(list(broadcast_cases()), cores, bochs, vgarom, work / "broadcasts")
    gather = compare(list(indexed_cases()), cores, bochs, vgarom, work / "gather", "gather")
    scatter = compare(list(indexed_cases(scatter=True)), cores, bochs, vgarom,
                      work / "scatter", "scatter")
    slices = compare(list(vector_slice_cases()), cores, bochs, vgarom, work / "slices")
    slice_stores = compare(list(vector_slice_cases(stores=True)), cores, bochs, vgarom,
                           work / "slice-stores", "stores")
    variable_shuffle = compare(list(shuffle_cases()), cores, bochs, vgarom,
                               work / "variable-shuffle")
    immediate_shuffle = compare(list(shuffle_cases(immediate=True)), cores, bochs, vgarom,
                                work / "immediate-shuffle")
    scalar_moves = compare(list(scalar_move_cases()), cores, bochs, vgarom, work / "scalar-moves")
    scalar_convert = compare(list(scalar_convert_cases()), cores, bochs, vgarom, work / "scalar-convert")
    packed_convert = compare(list(packed_convert_cases()), cores, bochs, vgarom, work / "packed-convert")
    packed_convert_stores = compare(list(packed_convert_cases(stores=True)), cores, bochs, vgarom,
                                    work / "packed-convert-stores", "stores")
    float_special = compare(list(float_special_cases()), cores, bochs, vgarom, work / "float-special")
    float_class = compare(list(float_special_cases(classify=True)), cores, bochs, vgarom,
                          work / "float-class", "opmask")
    float_misc = compare(list(float_misc_cases()), cores, bochs, vgarom, work / "float-misc")
    float_estimate = compare(list(float_estimate_cases()), cores, bochs, vgarom, work / "float-estimate",
                             matches=estimate_matches)
    if args.forms:
        forms = args.forms.resolve()
        inventory = subprocess.check_output([forms], text=True).splitlines()
        table = [subprocess.check_output([forms, path], text=True).splitlines()
                 for path in (vectors, masks, floats, stores, shifts, integer_moves, integer_stores,
                              integer_arithmetic, select, broadcasts, gather, scatter,
                              slices, slice_stores, variable_shuffle, immediate_shuffle, scalar_moves,
                              scalar_convert, packed_convert, packed_convert_stores, float_special,
                              float_class, float_misc, float_estimate)]
        unique_forms = {row for result in table for row in result[1:]}
        remaining = set(inventory[1:]) - unique_forms
        (work / "verified-forms.tsv").write_text("\n".join([inventory[0], *sorted(unique_forms)]) + "\n")
        (work / "remaining-forms.tsv").write_text("\n".join([inventory[0], *sorted(remaining)]) + "\n")
        print(f"{len(unique_forms)} of {len(inventory) - 1} distinct Intel XED instruction forms verified")
        if args.require_complete and remaining:
            raise SystemExit(f"{len(remaining)} forms still need cases. See {work / 'remaining-forms.tsv'}")


if __name__ == "__main__":
    main()
