#!/usr/bin/env python3
"""Compare AArch64 Linux-user extensions with QEMU on the same CPU model."""

import argparse

from regdump import MODES, compare


def branch(op, separator=","):
    return f"{op}{separator} 1f\nmov x3, #0\nb 2f\n1: mov x3, #1\n2:"


def scalar_ops():
    for prefix in ("crc32", "crc32c"):
        for size in "bhwx":
            src = "x1" if size == "x" else "w1"
            yield f"{prefix}{size} w3, w0, {src}"
    for reg in "wx":
        for op in ("abs", "cnt", "ctz"):
            yield f"{op} {reg}3, {reg}0"
        for op in ("smax", "smin", "umax", "umin"):
            yield f"{op} {reg}3, {reg}0, {reg}1"
            for value in (-128, 127) if op.startswith("s") else (0, 255):
                yield f"{op} {reg}3, {reg}0, #{value}"
        for op in ("gt", "ge", "hi", "hs", "eq", "ne"):
            yield branch(f"cb{op} {reg}0, {reg}1")
        for op in ("gt", "lt", "hi", "lo", "eq", "ne"):
            yield branch(f"cb{op} {reg}0, #3")
    for size in "bh":
        for op in ("gt", "ge", "hi", "hs", "eq", "ne"):
            yield branch(f"cb{size}{op} w0, w1")
    for op in ("bc.eq", "bc.ne", "bc.vs", "bc.hi"):
        yield branch(op, separator="")
    yield from ("cfinv", "rmif x0, #13, #5", "setf8 w0", "setf16 w0",
                "axflag", "xaflag", "msr dit, #1\nmrs x3, dit\nmsr dit, #0",
                "msr dit, x0\nmrs x3, dit\nmsr dit, #0",
                "msr ssbs, #1\nmrs x3, ssbs\nmsr ssbs, #0",
                "msr ssbs, x0\nmrs x3, ssbs\nmsr ssbs, #0",
                "mrs xzr, rndr", "mrs xzr, rndrrs",
                "mov x9, sp\ndc cvap, x9\ndc cvadp, x9",
                "sb", ".inst 0xd5033e3f", "wfet x0", "wfit x0")


def crypto_ops():
    for op in ("aese", "aesd", "aesmc", "aesimc"):
        yield f"{op} v3.16b, v0.16b"
        yield f"{op} v3.16b, v3.16b"
    yield "pmull v3.1q, v0.1d, v1.1d"
    yield "pmull2 v3.1q, v0.2d, v1.2d"
    for op in ("sha1c", "sha1p", "sha1m"):
        yield f"{op} q3, s0, v1.4s"
    yield "sha1h s3, s0"
    yield "sha1su0 v3.4s, v0.4s, v1.4s"
    yield "sha1su1 v3.4s, v0.4s"
    for op in ("sha256h", "sha256h2"):
        yield f"{op} q3, q0, v1.4s"
    yield "sha256su0 v3.4s, v0.4s"
    yield "sha256su1 v3.4s, v0.4s, v1.4s"
    yield "sha256su1 v3.4s, v3.4s, v3.4s"
    for op in ("sha512h", "sha512h2"):
        yield f"{op} q3, q0, v1.2d"
    yield "sha512su0 v3.2d, v0.2d"
    yield "sha512su1 v3.2d, v0.2d, v1.2d"
    yield "rax1 v3.2d, v0.2d, v1.2d"
    for amount in (0, 1, 31, 63):
        yield f"xar v3.2d, v0.2d, v1.2d, #{amount}"
    for op in ("eor3", "bcax"):
        yield f"{op} v3.16b, v0.16b, v1.16b, v3.16b"
    yield "sm3ss1 v3.4s, v0.4s, v1.4s, v3.4s"
    for op in ("sm3partw1", "sm3partw2", "sm4ekey"):
        yield f"{op} v3.4s, v0.4s, v1.4s"
    for op in ("sm3tt1a", "sm3tt1b", "sm3tt2a", "sm3tt2b"):
        for index in range(4):
            yield f"{op} v3.4s, v0.4s, v1.s[{index}]"
    yield "sm4e v3.4s, v0.4s"
    yield "sm4e v3.4s, v3.4s"


def atomic_ops():
    setup = "add x9, sp, #32\nstp x0, x1, [x9]\n"
    record = "\nldr q3, [sp, #32]"
    for op in ("ldadd", "ldclr", "ldeor", "ldset", "ldsmax", "ldsmin",
               "ldumax", "ldumin", "swp"):
        for suffix, reg in (("b", "w"), ("h", "w"), ("", "w"), ("", "x")):
            for order in ("", "a", "l", "al"):
                yield setup + f"{op}{order}{suffix} {reg}1, {reg}3, [x9]" + record
    for op in ("cas", "casa", "casl", "casal"):
        for suffix, reg in (("b", "w"), ("h", "w"), ("", "w"), ("", "x")):
            for expected in (0, 1):
                yield (setup + f"mov {reg}3, {reg}{expected}\n"
                       f"{op}{suffix} {reg}3, {reg}2, [x9]" + record)
    for op in ("casp", "caspa", "caspl", "caspal"):
        for reg in "wx":
            yield setup + f"{op} {reg}0, {reg}1, {reg}16, {reg}17, [x9]" + record
    for op in ("ldclrp", "ldsetp", "swpp"):
        for order in ("", "a", "l", "al"):
            yield setup + f"{op}{order} x0, x1, [x9]\nmov x3, x0" + record
    for offset in (1, 3, 7):
        address = setup + f"add x9, x9, #{offset}\n"
        yield address + "ldaddal x1, x3, [x9]" + record
        yield address + "ldadd x1, xzr, [x9]\nldapr x3, [x9]" + record
        yield address + "stur x1, [x9, #-1]\nldapur x3, [x9, #-1]" + record
        yield address + "stlur x1, [x9]\nldapur x3, [x9]" + record
        yield address + "ldaxr x3, [x9]\nstlxr w10, x1, [x9]\nadd x3, x3, x10" + record
    for op in ("ldapursb x3", "ldapursb w3", "ldapursh x3", "ldapursh w3",
               "ldapursw x3"):
        yield setup + f"{op}, [x9, #1]"
    yield setup + "stllr x1, [x9]\nldlar x3, [x9]" + record
    yield setup + "ldaxp x3, x10, [x9]\nstlxp w11, x10, x3, [x9]\nadd x3, x3, x11" + record


def simd_int_ops():
    for op in ("sqrdmlah", "sqrdmlsh"):
        for size in "hs":
            yield f"{op} {size}3, {size}0, {size}1"
            yield f"{op} {size}3, {size}0, v1.{size}[1]"
            for count in ((4, 8) if size == "h" else (2, 4)):
                yield f"{op} v3.{count}{size}, v0.{count}{size}, v1.{count}{size}"
                yield f"{op} v3.{count}{size}, v0.{count}{size}, v3.{size}[{count - 1}]"
    for dst, src in (("2s", "8b"), ("4s", "16b")):
        for op in ("sdot", "udot", "usdot"):
            yield f"{op} v3.{dst}, v0.{src}, v1.{src}"
        for op in ("sdot", "udot", "usdot", "sudot"):
            for index in range(4):
                yield f"{op} v3.{dst}, v0.{src}, v1.4b[{index}]"
    for op in ("smmla", "ummla", "usmmla"):
        yield f"{op} v3.4s, v0.16b, v1.16b"
        yield f"{op} v3.4s, v3.16b, v0.16b"


def fp_ops():
    yield "fjcvtzs w3, d0"
    for op in ("frint32x", "frint32z", "frint64x", "frint64z"):
        for shape in ("s", "d", "v.2s", "v.4s", "v.2d"):
            r, _, lanes = shape.partition(".")
            d = f"{r}3.{lanes}" if lanes else f"{r}3"
            n = f"{r}0.{lanes}" if lanes else f"{r}0"
            yield f"{op} {d}, {n}"


def fp16_ops():
    for op in ("fadd", "fsub", "fmul", "fdiv", "fmax", "fmin", "fmaxnm", "fminnm", "fnmul"):
        yield f"{op} h3, h0, h1"
    for op in ("fmadd", "fmsub", "fnmadd", "fnmsub"):
        yield f"{op} h3, h0, h1, h3"
    for op in ("fmov", "fabs", "fneg", "fsqrt", "frintn", "frintp", "frintm", "frintz",
               "frinta", "frintx", "frinti", "frecpe", "frsqrte", "frecpx"):
        yield f"{op} h3, h0"
    for op in ("fccmp h0, h1, #2, hi", "fcmp h0, h1", "fcmpe h0, #0.0",
               "fcsel h3, h0, h1, lt", "fmov w3, h0", "fmov x3, h0",
               "fmov h3, w0", "fmov h3, x0", "fmov h3, #1.5",
               "ucvtf h3, x0", "scvtf h3, w0, #16", "fcvtzs x3, h0, #32",
               "fcvtas w3, h0", "fcvtzu w3, h0", "fcvt h3, s0", "fcvt s3, h0"):
        yield op
    for op in ("faddp", "fmaxp", "fminp", "fmaxnmp", "fminnmp"):
        yield f"{op} h3, v0.2h"
    for op in ("fmulx", "fabd", "fcmeq", "fcmgt", "fcmge", "facge", "facgt", "frecps", "frsqrts"):
        yield f"{op} h3, h0, h1"
    for op in ("fcmeq", "fcmgt", "fcmge", "fcmle", "fcmlt"):
        yield f"{op} h3, h0, #0.0"
    for lanes in ("4h", "8h"):
        for op in ("fadd", "fsub", "fmul", "fdiv", "fmax", "fmin", "fmaxnm",
                   "fminnm", "fmulx", "fabd", "fcmeq", "fcmgt", "fcmge",
                   "facge", "facgt", "frecps", "frsqrts", "fmla", "fmls", "faddp",
                   "fmaxp", "fminp", "fmaxnmp", "fminnmp"):
            yield f"{op} v3.{lanes}, v0.{lanes}, v1.{lanes}"
        for op in ("fabs", "fneg", "fsqrt", "frintn", "frintp", "frintm", "frintz",
                   "frinta", "frintx", "frinti", "frecpe", "frsqrte", "scvtf",
                   "ucvtf", "fcvtns", "fcvtps", "fcvtms", "fcvtzs", "fcvtas"):
            yield f"{op} v3.{lanes}, v0.{lanes}"
        for op in ("fminv", "fmaxv", "fminnmv", "fmaxnmv"):
            yield f"{op} h3, v0.{lanes}"
        for op in ("fmul", "fmulx", "fmla", "fmls"):
            yield f"{op} v3.{lanes}, v0.{lanes}, v1.h[5]"
        for op in ("scvtf", "ucvtf", "fcvtzs", "fcvtzu"):
            yield f"{op} v3.{lanes}, v0.{lanes}, #9"
        yield f"fmov v3.{lanes}, #-1.5"


def advanced_fp_ops():
    for lanes in ("4h", "8h", "2s", "4s", "2d"):
        for angle in (90, 270):
            yield f"fcadd v3.{lanes}, v0.{lanes}, v1.{lanes}, #{angle}"
        for angle in (0, 90, 180, 270):
            yield f"fcmla v3.{lanes}, v0.{lanes}, v1.{lanes}, #{angle}"
            if lanes in ("4h", "8h", "4s"):
                yield f"fcmla v3.{lanes}, v0.{lanes}, v1.{lanes[1]}[1], #{angle}"
    for op in ("fmlal", "fmlsl", "fmlal2", "fmlsl2"):
        for count in (2, 4):
            yield f"{op} v3.{count}s, v0.{count}h, v1.{count}h"
            yield f"{op} v3.{count}s, v0.{count}h, v1.h[5]"
    for op in ("bfmlalb", "bfmlalt"):
        yield f"{op} v3.4s, v0.8h, v1.8h"
        yield f"{op} v3.4s, v0.8h, v1.h[3]"
    yield "bfcvt h3, s0"
    yield "bfcvtn v3.4h, v0.4s"
    yield "bfcvtn2 v3.8h, v0.4s"
    yield "bfdot v3.2s, v0.4h, v1.4h"
    yield "bfdot v3.4s, v0.8h, v1.8h"
    for index in range(4):
        yield f"bfdot v3.4s, v0.8h, v1.2h[{index}]"
    yield "bfmmla v3.4s, v0.8h, v1.8h"


def fp8_ops():
    # These encodings also work with assemblers that predate FP8 mnemonics.
    conversions = (0x2e217803, 0x2e617803, 0x2ea17803, 0x2ee17803,
                   0x0e41f403, 0x0e01f403)
    dot_products = (0x0e01fc03, 0x0e41fc03, 0x0f010003, 0x0f410003)
    widening = (0x0ec1fc03, 0x0e01c403, 0x0fc10003, 0x2f018003)
    matrix = (0x6e81ec03, 0x6e01ec03)
    e4m3 = 1 | (1 << 3) | (1 << 6)
    scaling = (7 << 16) | (5 << 32) | (0xf9 << 24)
    for fpmr in (0, e4m3, e4m3 | (3 << 14), scaling, e4m3 | scaling, 0x1ff):
        prefix = f"ldr x10, ={fpmr}\nmsr S3_3_C4_C4_2, x10\nmrs x3, S3_3_C4_C4_2\n"
        for word in (*conversions, *dot_products, *widening):
            for q in (0, 1):
                yield prefix + f".inst {word | (q << 30):#x}"
        for word in matrix:
            yield prefix + f".inst {word:#x}"
    # Saturating a signed infinity to E5M2 must produce its signed finite limit.
    for half in (0x7c00, 0xfc00):
        yield ("mov x10, #0x8000\nmsr S3_3_C4_C4_2, x10\n"
               f"mov w10, #{half}\ndup v0.8h, w10\n.inst 0x0e41f403")
    for word in (0x2ec13c03, 0x2ea1fc03, 0x6ee1fc03):
        yield f".inst {word:#x}"   # FSCALE h, s and d.
    yield "mrs x3, S3_0_C0_C4_2\nand x3, x3, #0xf00000000"
    yield "mrs x3, S3_0_C0_C4_7\nldr x10, =0xfc000003\nand x3, x3, x10"


def mops_ops():
    setup = """
        adrp x4, mops_buffer
        mov x5, #16384
1:      sub x5, x5, #1
        eor x6, x5, x5, lsr #4
        strb w6, [x4, x5]
        cbnz x5, 1b
        add x9, x4, x10
        add x11, x4, x12
        """
    record = """
        sub x9, x9, x4
        sub x11, x11, x4
        fmov d3, x9
        mov v3.d[1], x11
        mov x3, x13
        mov x5, #16384
        mov x6, #31
2:      sub x5, x5, #8
        ldr x7, [x4, x5]
        madd x3, x3, x6, x7
        cbnz x5, 2b
        """
    for dst, src, size in ((23, 11, 0), (4087, 13, 9281), (4081, 4090, 8113),
                           (8193, 13, 8191), (5, 129, 12113), (310, 110, 31)):
        init = f"mov x10, #{dst}\nmov x12, #{src}\nmov x13, #{size}\n" + setup
        # Assemble each phase independently to observe its intermediate state.
        for encoding, phase_bit in ((0x19c005a9, 14), (0x190b05a9, 22), (0x1d0b05a9, 22)):
            steps = ""
            for stage in range(3):
                steps += f".inst {encoding | stage << phase_bit:#x}\n"
                yield init + steps + record


def cpu_id_ops():
    for reg in ("midr_el1", "mpidr_el1", "revidr_el1", "ctr_el0"):
        yield f"mrs x3, {reg}"
    for crm in range(4, 8):
        for op2 in range(8):
            yield f"mrs x3, S3_0_C0_C{crm}_{op2}"

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("emulator")
    parser.add_argument("--qemu", default="qemu-aarch64")
    parser.add_argument("--cc")
    opts = parser.parse_args()
    for cpu in ("cortex-a53", "cortex-a57", "cortex-a72"):
        count = compare(opts, list(cpu_id_ops()), [0], cpu=cpu)
        print(f"AArch64 {cpu} Linux-user CPU ID matches QEMU in {count} cases")
    count = compare(opts, list(scalar_ops()), [0], cpu="max", arch="armv9.6-a")
    print(f"AArch64 scalar extensions match QEMU in {count} cases")
    count = compare(opts, list(crypto_ops()), [0], cpu="max",
                    arch="armv8.4-a+crypto+sha3+sm4")
    print(f"AArch64 AdvSIMD crypto matches QEMU in {count} cases")
    count = compare(opts, list(atomic_ops()), [0], cpu="max", arch="armv9.6-a+lse128")
    print(f"AArch64 atomic and ordered accesses match QEMU in {count} cases")
    count = compare(opts, list(simd_int_ops()), [0], cpu="max", arch="armv8.6-a")
    print(f"AArch64 AdvSIMD integer extensions match QEMU in {count} cases")
    count = compare(opts, list(fp_ops()), MODES, cpu="max", arch="armv8.6-a")
    print(f"AArch64 JSCVT and FRINTTS match QEMU in {count} cases")
    count = compare(opts, list(fp16_ops()), MODES + [1 << 19], cpu="max",
                    arch="armv8.4-a+fp16")
    print(f"AArch64 scalar and AdvSIMD FP16 match QEMU in {count} cases")
    count = compare(opts, list(advanced_fp_ops()), MODES + [1 << 19, 1 << 13],
                    cpu="max", arch="armv8.6-a+fp16")
    print(f"AArch64 complex, FP16 widening and BF16 match QEMU in {count} cases")
    count = compare(opts, list(fp8_ops()), MODES + [1 << 19], cpu="max")
    print(f"AArch64 AdvSIMD FP8, FSCALE and FPMR match QEMU in {count} cases")
    count = compare(opts, list(mops_ops()), [0], cpu="max", arch="armv9.6-a",
                    extra_asm=".bss\n.balign 4096\nmops_buffer: .skip 16384\n")
    print(f"AArch64 MOPS phase, register and memory results match QEMU in {count} cases")


if __name__ == "__main__":
    main()
