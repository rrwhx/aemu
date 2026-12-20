#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check AMX matrix and ACE tile/scale moves against Bochs and Intel's rules."""

import argparse
from fractions import Fraction
import math
import os
from pathlib import Path
import sys
import re
import shlex
import struct
import subprocess

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]

# Each stored matrix has two 12-byte rows at a stride of 16.
OUTPUT_SIZE = 1800 + 17 * 64 + 10 * 1024 + 4
ISA_SETS = {"AMX_TILE_BASE", "AMX_TILE", "AMX_INT8", "AMX_BF16",
            "AMX_FP16", "AMX_COMPLEX", "AMX_FP8", "AMX_MOVRS", "AMX_AVX512",
            "APX_F_AMX_BASE", "APX_F_AMX", "APX_F_AMX_MOVRS", "ACE_1"}


def binary_float(bits, width, exponent_bits, fraction_bits, *, daz=False, finite_e4m3=False):
    sign = -1 if bits >> (width - 1) else 1
    mask = (1 << exponent_bits) - 1
    exponent = (bits >> fraction_bits) & mask
    significand = bits & ((1 << fraction_bits) - 1)
    bias = mask >> 1
    if exponent == mask:
        if finite_e4m3:
            if significand == 7:
                return math.nan
        else:
            return math.nan if significand else sign * math.inf
    if exponent:
        significand += 1 << fraction_bits
    elif daz:
        return Fraction(0)
    return sign * significand * Fraction(2) ** (max(1, exponent) - bias - fraction_bits)


def round_fp32(value):
    """Round an exact dyadic number once and flush any subnormal result."""
    if value == 0 or not math.isfinite(value):
        return value
    magnitude = abs(value)
    exponent = magnitude.numerator.bit_length() - magnitude.denominator.bit_length()
    if magnitude < Fraction(2) ** exponent:
        exponent -= 1
    unit = Fraction(2) ** (max(-126, exponent) - 23)
    result = round(magnitude / unit) * unit
    if result < Fraction(2) ** -126:
        result = 0
    elif result >= Fraction(2) ** 128:
        result = math.inf
    return -result if value < 0 else result


def float_output(bochs):
    bf16_left = ((0x4b80, 0x3f80, 0xcb80, 0), (1, 0x0080, 0x3f80, 0x4000))
    bf16_right = ((0x3f80, 0x3f80, 0x4000, 0xc040, 0x7e80, 0),
                  (0x3f80, 0x3f80, 0x3f80, 0x4000, 0, 0))
    fp16_left = ((0x6c00, 0x3c00, 0xec00, 0), (1, 0x4000, 0x8001, 0x4400))
    fp16_right = ((0x6c00, 0x3c00, 0x4000, 0xc200, 0x3c00, 0),
                  (0x6c00, 0x3c00, 0x3c00, 0x4000, 0, 0))
    fp8_left = ((0x7b, 0x7b, 0x7b, 1, 0, 1, 0x81, 0x7b),
                (0x7c, 0x3c, 0x3c, 0x40, 0x3c, 1, 0x81, 0x7b))
    fp8_right = ((0x7b, 0x7b, 0x7b, 1, 0, 0x3c, 1, 0x81, 0x3c, 0x3c, 0, 0x3c),
                 (0, 1, 0x81, 0x7b, 0x3c, 0x3c, 1, 0x3c, 1, 1, 0x7f, 0))
    output = bytearray()
    for kind in ("bf16", "fp16", "real", "imag"):
        bf16 = kind == "bf16"
        left, right = (bf16_left, bf16_right) if bf16 else (fp16_left, fp16_right)
        widths = (8, 7) if bf16 else (5, 10)
        for row in range(2):
            for col in range(3):
                lo = hi = 0
                for k in range(2):
                    a, b = (binary_float(x, 16, *widths, daz=bf16) for x in left[row][2*k:2*k+2])
                    c, d = (binary_float(x, 16, *widths, daz=bf16) for x in right[k][2*col:2*col+2])
                    if kind == "real":
                        b = -b
                    elif kind == "imag":
                        a, b = b, a
                    lo, hi = round_fp32(a*c + lo), round_fp32(b*d + hi)
                initial = ((0, 1, 0), (-1, 1, 0))[row][col]
                result = round_fp32(initial + round_fp32(lo + hi))
                output.extend(struct.pack("<f", float(result)))
            output.extend(bytes(4))
    for left_bf8, right_bf8 in ((True, True), (True, False), (False, True), (False, False)):
        for row in range(2):
            for col in range(3):
                def convert(byte, bf8):
                    return binary_float(byte, 8, 5 if bf8 else 4, 2 if bf8 else 3, finite_e4m3=not bf8)
                products = (convert(fp8_left[row][4*k + lane], left_bf8) *
                            convert(fp8_right[k][4*col + lane], right_bf8)
                            for k in range(2) for lane in range(4))
                initial = ((0, 1, math.nan), (-1, 1, 0))[row][col]
                result = round_fp32(initial + round_fp32(sum(products)))
                output.extend(struct.pack("<I", 0xffc00000) if math.isnan(result) else
                              struct.pack("<f", float(result)))
            output.extend(bytes(4))
    output.extend(struct.pack("<I", 0x6000))
    # The SDM specifies imag(left)*real(right) as the first lane, DAZ in the
    # FP32 additions of TDPFP16PS, and an indefinite NaN for opposite infinities.
    nan_payload = 0x7fc20000 if bochs else 0x7fc40000
    negative_init = 0x80000000 if bochs else 0
    fp8_nan = 0x7f800000 if bochs else 0xffc00000
    output.extend(struct.pack("<3I20x", *([nan_payload] * 3)))
    output.extend(struct.pack("<I28x", negative_init))
    output.extend(struct.pack("<3I20x", *([fp8_nan] * 3)))
    return output


def row_result(value, operation):
    if operation == "copy":
        return value
    if operation == "int":
        integer = value if value < 1 << 31 else value - (1 << 32)
        return struct.unpack("<I", struct.pack("<f", integer))[0]

    kind, half = operation.split("_")
    exponent = (value >> 23) & 255
    fraction = value & 0x7fffff
    sign = (value >> 16) & 0x8000
    if not exponent:
        converted = sign
    elif kind == "bf16":
        if exponent == 255:
            converted = (value >> 16) | (0x40 if fraction else 0)
        else:
            converted = round(Fraction(value, 1 << 16))
    elif exponent == 255:
        converted = sign | 0x7c00
        if fraction:
            converted |= 0x200 | (fraction >> 13)
    else:
        number, = struct.unpack("<f", struct.pack("<I", value))
        try:
            converted, = struct.unpack("<H", struct.pack("<e", number))
        except OverflowError:
            converted = sign | 0x7c00
    return converted << 16 if half == "hi" else converted


def row_output():
    inputs = (
        (0x01000001, 0x01000003, 0xff000003, 0x80000000, 0x7fffffff, 0x7f800000,
         0xffc12345, 0x33800000, 1, 0x3f808000, 0x3f818000),
        (0xfeffffff, 0xfefffffd, 0x7fa12345, 0xff800000, 0x387fc000, 0x387fe000,
         0x80000001, 0x477fe000, 0x477ff000, 0x3f801000, 0x3f803000),
    )
    result = bytearray()
    for operation in ("copy", "int", "bf16_hi", "bf16_lo", "fp16_hi", "fp16_lo"):
        for row in inputs:
            result.extend(struct.pack("<11I20x", *(row_result(value, operation) for value in row)))
    result.extend(bytes(128))  # Two out-of-range row selectors.
    result.extend(struct.pack("<I", 0x6000))
    return result


def ace_state_output(bochs):
    left = [0x12340000 + i for i in range(16)]
    right = [0x56780000 + i for i in range(16)]
    pack = struct.Struct("<16I").pack

    def columns(row, contents):
        contents = contents.copy()
        contents[3], contents[9] = right[row], left[row]
        return pack(*contents)

    a, b = pack(*left), pack(*right)
    initial = bytes([0x7f]) * 64
    # Pinned Bochs reads the low half for both BSRMOVH directions to a destination.
    return b"".join((bytes([2]) + bytes(63), b, a,
                     columns(0, [0] * 16), columns(15, [0] * 16), columns(3, right),
                     initial, b if bochs else a, b, a if bochs else b, a,
                     b if bochs else a, b, a if bochs else b, a, initial, initial))


def int8_outer_inputs():
    left = [(0x807f02fb + i * 0x01020301).to_bytes(4, "little") for i in range(16)]
    right = [(0x76fd807f - i * 0x02010104).to_bytes(4, "little") for i in range(16)]
    return left, right


def outer_product_output(bochs):
    result = bytearray()
    left, right = int8_outer_inputs()
    for signed_left, signed_right in ((True, True), (True, False), (False, True), (False, False)):
        for a in left:
            for b in right:
                product = sum((x - 256 if signed_left and x > 127 else x) *
                              (y - 256 if signed_right and y > 127 else y)
                              for x, y in zip(a, b))
                result.extend(struct.pack("<I", (0x7ffffffe + product) & 0xffffffff))

    left = (0x3f80, 0x4000, 0x3f80, 0xbf80, 0x7f80, 0, 0x7fc2, 0x3f80,
            0x0080, 0, 0x0001, 0, 0x3f80, 0x8000, 0x7f80, 0xff80,
            0xc040, 0x3f00, 0x4000, 0x3f00, 0xbf80, 0xc000, 0x42a0, 0x4180,
            0x4980, 0xc080, 0x8000, 0, 0x4000, 0x3f00, 0x0001, 0x8001)
    right = (0x3f80, 0x3f80, 0, 0x4000, 0x7f80, 0, 0x3f80, 0xc000,
             0x3f80, 0xbf80, 0x7fc3, 0, 0x7f00, 0x3f80, 0x0080, 0xff80,
             0x4000, 0x3f80, 0x4000, 0x4040, 0xbf80, 0x4000, 0xc0a0, 0x4980,
             0x4200, 0x3f80, 0, 0x8000, 0x3f80, 0x3f00, 0x0001, 0x8001)
    for row in range(0, 32, 2):
        for col in range(0, 32, 2):
            a, b = left[row:row+2], right[col:col+2]
            lo, hi = (binary_float(x, 16, 8, 7, daz=not bochs) *
                      binary_float(y, 16, 8, 7, daz=not bochs) for x, y in zip(a, b))
            if bochs:
                sop = round_fp32(round_fp32(lo) + hi)
            else:
                sop = round_fp32(lo + hi)
            value = round_fp32(1 + sop)
            if math.isnan(value):
                bits = 0xffc00000
                if bochs:
                    for operand in (*a, *b):
                        if operand & 0x7fff > 0x7f80:
                            bits = operand << 16
                            break
                result.extend(struct.pack("<I", bits))
            else:
                result.extend(struct.pack("<f", float(value)))
    return result


def round_scaled_product(value):
    if not value or not math.isfinite(value):
        return value
    magnitude = abs(value)
    exponent = magnitude.numerator.bit_length() - magnitude.denominator.bit_length()
    if magnitude < Fraction(2) ** exponent:
        exponent -= 1
    step = Fraction(2) ** (exponent - 23)
    rounded = round(magnitude / step) * step
    if rounded < Fraction(2) ** -126:
        return 0
    if rounded >= Fraction(2) ** 128:
        return -math.inf if value < 0 else math.inf
    return -rounded if value < 0 else rounded


def scaled_outer_output(bochs):
    result = bytearray()
    int_left, int_right = int8_outer_inputs()
    fp_left = (0x3c3801bc, 0x3c3cfc7c, 0x81003c7f, 0x7b7b7b7b,
               0x01010101, 0x3878b8f8, 0x7e80807e, 0x245abab8,
               0x3c380100, 0, 0xbcbc3c3c, 0xfe017f3f, 0x75747574,
               0x0f010a0b, 0x3c3c3c3c, 0x01018181)
    fp_right = (0x3c3c3c3c, 0x3c3c0000, 0x3c3c003c, 0x7b7b7b7b,
                0x01010101, 0xb87a3878, 0x0f017e81, 0x24b85aba,
                0xff380100, 0, 0xbcbc3c3c, 0xfe017f3f, 0x75747574,
                0x0f010a0b, 0x3c3c3c3c, 0x81018101)
    a_groups = [(127+(i & 3), 126+(i & 1), 127-(i & 3), 128+(i & 3)) for i in range(13)]
    b_groups = [(126-(i & 3), 127+(i & 1), 128-(i & 3), 127+(i & 3)) for i in range(13)]
    special_groups = [(value,) * 4 for value in (0, 254, 255)]
    a_groups.extend(special_groups)
    b_groups.extend(special_groups)

    def fp8(byte, bf8):
        if not bochs:
            return binary_float(byte, 8, 5 if bf8 else 4, 2 if bf8 else 3, finite_e4m3=not bf8)
        # The reference converts FP8 special encodings as ordinary signed fixed-point values.
        fraction_bits = 2 if bf8 else 3
        fraction = byte & ((1 << fraction_bits) - 1)
        exponent = (byte & 0x7f) >> fraction_bits
        significand = (1 << fraction_bits) + fraction if exponent else fraction
        bias = 15 if bf8 else 7
        return (-1 if byte & 128 else 1) * significand * Fraction(2) ** (
            max(exponent, 1) - bias - fraction_bits)

    cases = ((None, None, 1, 3), (True, True, 0, 1), (True, False, 2, 2),
             (False, True, 3, 0), (False, False, 1, 3))
    for a_bf8, b_bf8, a_group, b_group in cases:
        for row in range(16):
            for col in range(16):
                scale_a, scale_b = a_groups[row][a_group], b_groups[col][b_group]
                if 255 in (scale_a, scale_b):
                    result.extend(struct.pack("<I", 0x7fc00000))
                    continue
                exponent = scale_a + scale_b - 254
                if a_bf8 is None:
                    a = struct.unpack("<4b", int_left[row])
                    b = struct.unpack("<4b", int_right[col])
                    products = (x * y for x, y in zip(a, b))
                    exponent -= 12
                else:
                    a, b = fp_left[row].to_bytes(4, "little"), fp_right[col].to_bytes(4, "little")
                    products = (fp8(x, a_bf8) * fp8(y, b_bf8) for x, y in zip(a, b))
                product = round_scaled_product(sum(products) * Fraction(2) ** exponent)
                value = round_fp32(1 + product)
                result.extend(struct.pack("<I", 0xffc00000) if math.isnan(value) else
                              struct.pack("<f", float(value)))
    result.extend(struct.pack("<I", 0x6000))
    return result


def expected_output(bochs=False, apx=False):
    left = ((0x80, 0x7f, 0xfd, 0x12, 0xfa, 0x11, 0xd5, 0xf1),
            (0x7b, 0x90, 0xff, 0x01, 0x26, 0x80, 0x44, 0x03))
    right = ((0x01, 0xff, 0x80, 0xf0, 0xd9, 0x04, 0x10, 0x53, 0xea, 0xf2, 0x41, 0xca),
             (0xfe, 0x22, 0x33, 0xdd, 0xd7, 0xf4, 0x02, 0x23, 0x91, 0xf5, 0xbe, 0x47))
    initial = ((0xfffffff0, 0x7ffffffa, 0x80000000), (0, 0x12345678, 0xfedcba98))
    config = struct.pack("<B15x3H26x3B13x", 1, 12, 8, 12, 2, 2, 2)
    output = bytearray(config)

    def extend(value, signed):
        return value - 256 if signed and value >= 128 else value

    for signed_left, signed_right in ((True, True), (True, False), (False, True), (False, False)):
        if bochs:
            signed_left = signed_right = False
        for i in range(2):
            for j in range(3):
                products = (extend(left[i][4 * k + b], signed_left) *
                            extend(right[k][4 * j + b], signed_right)
                            for k in range(2) for b in range(4))
                output.extend(struct.pack("<I", (initial[i][j] + sum(products)) & 0xffffffff))
            output.extend(bytes(4))
    output.extend(bytes(32 + 64))
    output.extend(float_output(bochs))
    matrix = b"".join(struct.pack("<3I4x", *row) for row in initial)
    output.extend(matrix)
    output.extend(matrix[16:] + matrix[:16])
    output.extend(config + matrix * 4 if apx else bytes(192))
    output.extend(row_output())
    output.extend(ace_state_output(bochs))
    output.extend(outer_product_output(bochs))
    output.extend(scaled_outer_output(bochs))
    assert len(output) == OUTPUT_SIZE
    return output.hex().encode()


def form_locations(work):
    symbols = subprocess.check_output(["nm", "--format=posix", "-S", "amx-guest.o"], cwd=work, text=True)
    for line in symbols.splitlines():
        if line.startswith("audit_"):
            name, _, address, size = line.split()
            yield name.removeprefix("audit_"), (int(address, 16), int(size, 16))


def audit_forms(work, forms):
    raw = (work / "amx-guest.bin").read_bytes()
    records = bytearray()
    for _, (offset, size) in form_locations(work):
        records.extend(bytes((size,)) + raw[offset:offset + size])
    path = work / "amx-forms.bin"
    path.write_bytes(records)
    inventory = subprocess.check_output([forms, "--all"], text=True).splitlines()
    expected = {r for r in inventory[1:] if r.split("\t")[2] in ISA_SETS}
    printed = subprocess.check_output([forms, "--all", path], text=True).splitlines()
    if not expected or set(printed[1:]) != expected:
        raise SystemExit(f"AMX form audit failed. Expected {len(expected)} forms, decoded {len(printed) - 1}.")
    (work / "verified-forms.tsv").write_text("\n".join(printed) + "\n")
    print(f"{len(expected)} Intel XED AMX and ACE tile, scale and matrix product forms verified")


def use_bochs_row_encodings(work):
    # Bochs puts all four narrowing immediate forms at 0x77 and uses the
    # register form's pp. Match the same arithmetic using its three differing
    # encodings. The production guest bytes are verified separately with XED.
    remaps = {
        "tcvtrowps2phh_i": (0x07, 0, 0x77, 0),
        "tcvtrowps2bf16h_i": (0x07, 3, 0x77, 3),
        "tcvtrowps2phl_i": (0x77, 3, 0x77, 1),
    }
    guest = bytearray((work / "amx-guest.bin").read_bytes())
    locations = dict(form_locations(work))
    for name, (opcode, prefix, bochs_opcode, bochs_prefix) in remaps.items():
        offset, size = locations[name]
        if size != 7 or guest[offset + 4] != opcode or guest[offset + 2] & 3 != prefix:
            raise SystemExit(f"Unexpected architectural encoding for {name}")
        guest[offset + 2] = (guest[offset + 2] & ~3) | bochs_prefix
        guest[offset + 4] = bochs_opcode
    (work / "amx-guest-bochs.bin").write_bytes(guest)


def run_bochs(work, bochs, vgarom):
    use_bochs_row_encodings(work)
    (work / "avx512-cases.inc").write_text(f"""
    mov $0x9000,%edi
    call amx_guest
    mov ${OUTPUT_SIZE},%ecx
    call print_bytes
    jmp amx_complete
    .balign 64
amx_guest:
    .incbin "amx-guest-bochs.bin"
amx_complete:
""")
    subprocess.run(["as", "--64", "--defsym", "TEST_AMX=1", "--defsym", "TEST_APX=1",
                    "-o", "oracle.o", HERE / "avx512-bochs.S"],
                   cwd=work, check=True)
    subprocess.run(["ld", "-m", "elf_x86_64", "-Ttext", "0", "-e", "start",
                    "--oformat", "binary", "-o", "oracle.rom", "oracle.o"], cwd=work, check=True)
    result = tcg.bochs(work, bochs, vgarom, "sapphire_rapids",
                       "avx10_1,avx10_2,amx_avx512,ace,amx_fp16,amx_complex,amx_fp8,amx_movrs,apx",
                       strict=True)
    return [line for line in result.stdout.splitlines() if re.fullmatch(rb"[a-f0-9]+", line)
            and len(line) == 2 * OUTPUT_SIZE]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--work-dir", type=Path, required=True)
    parser.add_argument("--bochs", type=Path, required=True)
    parser.add_argument("--vgarom", type=Path, required=True)
    parser.add_argument("--forms", type=Path)
    args = parser.parse_args()
    work, build = args.work_dir.resolve(), args.build_dir.resolve()
    work.mkdir(parents=True, exist_ok=True)
    subprocess.run(["as", "--64", "-o", "amx-guest.o", HERE / "amx-guest.S"], cwd=work, check=True)
    subprocess.run(["objcopy", "-O", "binary", "amx-guest.o", "amx-guest.bin"], cwd=work, check=True)
    cc = shlex.split(os.environ.get("HOST_CC", "cc"))
    for mode, flags in (("user", ["-DCONFIG_USER_ONLY"]), ("system", [])):
        path = work / f"amx-core-{mode}"
        subprocess.run([*cc, "-std=gnu11", "-Wall", "-Werror", "-DTARGET_X86_64", *flags,
                        "-I.", "-Iinclude", "-Itarget/i386", HERE / "amx-core.c", "-o", path,
                        f"-L{build}", f"-laemu-{mode}-x86_64", f"-Wl,-rpath,{build}"], cwd=ROOT, check=True)
        actual = subprocess.check_output([path, work / "amx-guest.bin"]).splitlines()
        if actual != [expected_output(apx=True)]:
            raise SystemExit(f"AEMU {mode} AMX data differs from the Intel-derived matrix results")
    actual = run_bochs(work, args.bochs.resolve(), args.vgarom.resolve())
    if actual != [expected_output(apx=True)]:
        if actual != [expected_output(bochs=True, apx=True)]:
            raise SystemExit("Bochs AMX results differ from both known references")
        print("Bochs treats the signed dot-product inputs as unsigned. AEMU matches the Intel-derived oracle.")
        print("AEMU follows Intel pseudocode for complex NaN priority, FP16 DAZ and conflicting FP8 infinities.")
    print("AMX tile moves, row conversions and regular matrix results match their references in both modes")
    print("The Bochs comparison adapts three immediate encodings; XED audits the architectural bytes")
    print("AMX restart, XFD and standard and compact XSAVE checks passed in both modes")
    print("15 ACE palette-2 tile and block-scale move forms checked in both modes and Bochs")
    print("5 ACE unscaled outer-product forms checked over each complete 16x16 result tile")
    print("5 ACE scaled outer-product forms checked with all scale groups and special values")
    if args.forms:
        audit_forms(work, args.forms.resolve())


if __name__ == "__main__":
    main()
