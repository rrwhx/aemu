#!/usr/bin/env python3
"""Compare RV64 optional instruction results and extension gates with QEMU."""

import argparse
import os
from pathlib import Path
import random
import sys
import resource
import signal
import struct
import subprocess

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg


UNARY = ("brev8", "aes64im", "sha256sig0", "sha256sig1", "sha256sum0",
         "sha256sum1", "sha512sig0", "sha512sig1", "sha512sum0", "sha512sum1",
         "sm3p0", "sm3p1")
BINARY = ("pack", "packh", "packw", "clmul", "clmulh", "clmulr", "xperm4",
          "xperm8", "aes64es", "aes64esm", "aes64ds", "aes64dsm", "aes64ks2")
VECTOR = ("vclmul_vv", "vclmul_vx", "vclmulh_vv", "vclmulh_vx")
AMO = tuple(f"amo{op}_{width}" for op in ("swap", "add", "and", "or", "xor", "min",
                                        "max", "minu", "maxu") for width in "bh")
CAS = tuple(f"amocas_{width}" for width in "bhwdq")
ORDERED = tuple(f"{op}{width}_aqrl" for op in "ls" for width in "bhwd")
BF16_SCALAR = ("fcvt_bf16_s", "fcvt_s_bf16")
BF16_VECTOR = ("vfncvtbf16_f_f_w", "vfwcvtbf16_f_f_v", "vfwmaccbf16_vv", "vfwmaccbf16_vf")
GHASH = ("vghsh_vv", "vgmul_vv")
AES = tuple(f"vaes{op}_{form}" for op in ("df", "dm", "ef", "em") for form in ("vv", "vs"))
AES += ("vaesz_vs", "vaeskf1_vi", "vaeskf2_vi")
SM4 = ("vsm4k_vi", "vsm4r_vs", "vsm4r_vv")
SHA2 = ("vsha2ch_vv", "vsha2cl_vv", "vsha2ms_vv")
SM3 = ("vsm3c_vi", "vsm3me_vv")
VABD = tuple(f"{op}_{form}" for op in ("vabd", "vabdu", "vwabda", "vwabdau")
             for form in ("vv", "vx"))
HALF_BINARY = ("fadd_h", "fsub_h", "fmul_h", "fdiv_h", "fmin_h", "fmax_h", "fminm_h", "fmaxm_h",
               "fsgnj_h", "fsgnjn_h", "fsgnjx_h", "feq_h", "flt_h", "fle_h", "fltq_h", "fleq_h")
HALF_FUSED = ("fmadd_h", "fmsub_h", "fnmadd_h", "fnmsub_h")
HALF_UNARY = ("fsqrt_h", "fround_h", "froundnx_h", "fclass_h",
              "fcvt_l_h", "fcvt_lu_h", "fcvt_w_h", "fcvt_wu_h",
              "fcvt_h_l", "fcvt_h_lu", "fcvt_h_w", "fcvt_h_wu")
COMPRESSED = ("cm_push", "cm_pop", "cm_popret", "cm_popretz",
              "cm_mva01s", "cm_mvsa01", "cm_jalt")


def encodings(width, names):
    decode = Path(__file__).resolve().parents[3] / f"target/riscv/insn{width}.decode"
    words = {}
    for line in decode.read_text().splitlines():
        parts = line.split("#", 1)[0].split()
        if parts and parts[0] in names:
            fields = parts[1:-1] if parts[-1].startswith("@") else parts[1:]
            bits = "".join(fields).replace(".", "0")
            assert len(bits) == width
            words[parts[0]] = int(bits, 2)
    return words


def assemble(cc, output, instructions):
    source = ".text\n.option norelax\n.globl _start\n_start:\n" + "\n".join(instructions)
    tcg.assemble("riscv64", output, source, cc=cc, flags=["-march=rv64gcv", "-mabi=lp64d"])


def run(emu, elf, model, guest_args=()):
    return tcg.run(emu, elf, model, guest_args, timeout=15)


def dump_result(size):
    return ["li a0,1", "mv a1,s1", f"li a2,{size}", "li a7,64", "ecall",
            "li a0,0", "li a7,93", "ecall", ".bss", ".balign 8", f"result: .space {size}"]


def compare(args, elf, cases, width, aemu_cpu="max", qemu_cpu="max"):
    tcg.compare(elf, args.qemu, args.aemu, len(cases), width * 8, cases.__getitem__,
                   qcpu=qemu_cpu, acpu=aemu_cpu, timeout=15)


def check_scalar(args, elf, words):
    rng = random.Random(0x52563634)
    operands = [(0, 0), (-1, -1), (1, 1 << 63),
                (0xFEDCBA9876543210, 0x070605FF03020100),
                (0x1111000000008000, 0x5555000000008000)]
    operands += [(rng.getrandbits(64), rng.getrandbits(64)) for _ in range(88)]
    cases = []
    asm = ["la s0, result", "mv s1, s0"]
    opcodes = [(name, 0) for name in (*UNARY, *BINARY)]
    opcodes += [("aes64ks1i", n) for n in range(11)]
    opcodes += [(name, n) for name in ("sm4ed", "sm4ks") for n in range(4)]
    for name, imm in opcodes:
        for lhs, rhs in operands:
            for rd in (7, 5, 6, 0):
                word = words[name] | (5 << 15) | (rd << 7)
                if name in BINARY or name in ("sm4ed", "sm4ks"):
                    word |= 6 << 20
                if name == "aes64ks1i":
                    word |= imm << 20
                elif name in ("sm4ed", "sm4ks"):
                    word |= imm << 30
                cases.append(f"{name} imm={imm} rs1={lhs:#x} rs2={rhs:#x} rd=x{rd}")
                asm += [f"li t0,{lhs:#x}", f"li t1,{rhs:#x}", f".word {word:#x}",
                        f"sd x{rd},0(s0)", "addi s0,s0,8"]
    assemble(args.cc, elf, asm + dump_result(len(cases) * 8))
    compare(args, elf, cases, 1)
    print(f"{len(cases)} register results across {len(UNARY) + len(BINARY) + 3} instructions")


def check_vector(args, elf, words):
    cases = []
    asm = ["la s0,result", "mv s1,s0", "la s2,lhs", "la s3,rhs",
           "la s4,dest", "la s5,mask", "li t0,0xf1234567890abcde"]
    for name in VECTOR:
        rs1 = 5 if name.endswith("_vx") else 8
        for rd in (4, 8, 12):
            for vl, vm, start in ((4, 1, 0), (3, 0, 0), (4, 1, 1), (2, 0, 1), (0, 1, 0)):
                cases.append(f"{name} vd=v{rd} vl={vl} vm={vm} vstart={start}")
                word = words[name] | (4 << 20) | (rs1 << 15) | (rd << 7) | (vm << 25)
                asm += ["vsetivli zero,4,e64,m2,tu,mu", "vle64.v v4,(s2)",
                        "vle64.v v8,(s3)", "vle64.v v12,(s4)", "vlm.v v0,(s5)",
                        f"vsetivli zero,{vl},e64,m2,tu,mu", f"csrwi vstart,{start}",
                        f".word {word:#x}", "csrr t1,vstart", "sd t1,0(s0)", "addi s0,s0,8",
                        "vsetivli zero,4,e64,m2,tu,mu", f"vse64.v v{rd},(s0)", "addi s0,s0,32"]
    data = [".section .rodata", ".balign 8",
            "lhs: .quad 0xf13579b4e2468acd,0x123456789abcdef0,0x8000000000000000,1",
            "rhs: .quad 0xf1234567890abcde,0x88fffff876542900,0x8000000000000000,0",
            "dest: .quad 0xa1,0xa2,0xa3,0xa4", "mask: .byte 5"]
    assemble(args.cc, elf, asm + dump_result(len(cases) * 40) + data)
    compare(args, elf, cases, 5)
    print(f"{len(cases)} vector results across {len(VECTOR)} instructions")


def check_atomic(args, elf, words):
    cases = []
    asm = ["la s0,result", "mv s1,s0", "la s2,data"]
    for name in (*AMO, *ORDERED):
        load = name.startswith("l")
        store = name.startswith("s")
        if load:
            orders, destinations = (2, 3), (6, 7)
        elif store:
            orders, destinations = (1, 3), (0,)
        else:
            orders, destinations = range(4), (6, 7, 0)
        for order in orders:
            for initial, source in ((0x123456789ABCDE80, 0xDCD0), (0x1111, -1),
                                    (0x1080, 0x11000), (-1, -2)):
                for rd in destinations:
                    word = words[name] | (5 << 15) | (order << 25)
                    if not load:
                        word |= 6 << 20
                    if not store:
                        word |= rd << 7
                    cases.append(f"{name} aqrl={order:b} initial={initial:#x} "
                                 f"rs2={source:#x} rd=x{rd}")
                    asm += ["mv t0,s2", f"li t3,{initial:#x}", "sd t3,0(t0)",
                            f"li t1,{source:#x}", f".word {word:#x}"]
                    asm += [f"sd x{6 if store else rd},0(s0)"]
                    asm += ["ld t3,0(s2)", "sd t3,8(s0)", "addi s0,s0,16"]
    asm += dump_result(len(cases) * 16) + [".balign 8", "data: .space 8"]
    assemble(args.cc, elf, asm)
    compare(args, elf, cases, 2)
    print(f"{len(cases)} register and memory pairs across {len(AMO) + len(ORDERED)} instructions")

    # QEMU's Zalasr translator writes to its x0 temporary for these encodings.
    # Check the architectural x0 result independently.
    asm = ["la t0,data"]
    asm += [f".word {words[name] | (5 << 15) | (2 << 25):#x}\nbnez zero,1f"
            for name in ORDERED if name.startswith("l")]
    asm += ["li a0,0", "li a7,93", "ecall", "1: li a0,1", "li a7,93", "ecall",
            ".data", ".balign 8", "data: .quad -1"]
    assemble(args.cc, elf, asm)
    result = run(args.aemu, elf, "max")
    if result.returncode:
        raise SystemExit(f"Zalasr x0 check: status {result.returncode}: {result.stderr!r}")


def check_hwprobe(args, elf):
    asm = ["la a0,pair", "li a1,1", "li a2,0", "li a3,0", "li a4,0", "li a7,258", "ecall",
           "bnez a0,1f", "la a1,pair", "addi a1,a1,8", "li a0,1", "li a2,8",
           "li a7,64", "ecall", "li a0,0", "1: li a7,93", "ecall",
           ".data", ".balign 8", "pair: .quad 4,0"]
    assemble(args.cc, elf, asm)
    default = run(args.aemu, elf, None)
    profile = run(args.aemu, elf, "rva23u64")
    if default.returncode or default.stdout != profile.stdout:
        raise SystemExit("default RISC-V hwprobe differs from rva23u64")
    zawrs = 1 << 48
    cross_emu_bits = ((1 << 58) | (7 << 52) | zawrs | (1 << 34) | (1 << 30) |
                      (1 << 27) | (0x3f << 20) | 0x4ff80)
    for aemu_cpu, qemu_cpu, expected in [
        ("max", "max", cross_emu_bits),
        ("max,-zawrs", "max,zawrs=off", cross_emu_bits & ~zawrs),
        ("rva23u64", "rva23u64", zawrs),
        ("rva23u64,+zvbc", "rva23u64,zvbc=on", zawrs | (1 << 18)),
    ]:
        for emu, cpu in ((args.aemu, aemu_cpu), (args.qemu, qemu_cpu)):
            result = run(emu, elf, cpu)
            if result.returncode or len(result.stdout) != 8:
                raise SystemExit(f"{emu} -cpu {cpu}: hwprobe failed: {result.stderr!r}")
            reported = int.from_bytes(result.stdout, "little") & cross_emu_bits
            if reported != expected:
                raise SystemExit(f"{emu} -cpu {cpu}: hwprobe extension bits {reported:#x}, "
                                 f"wanted {expected:#x}")

    # Integer-register FP keeps the selected scalar integer extensions.
    fp_bits = (1 << 0) | (1 << 2) | (1 << 27) | (1 << 28) | (1 << 30)
    fp_bits |= (1 << 31) | (1 << 32) | (1 << 45) | (7 << 52) | (0x1f << 37)
    for cpu, expected in (("max,+zhinx", 0), ("max,+zhinx,-zfinx", fp_bits)):
        result = run(args.aemu, elf, cpu)
        if result.returncode or len(result.stdout) != 8:
            raise SystemExit(f"{cpu}: hwprobe failed: {result.stderr!r}")
        reported = int.from_bytes(result.stdout, "little") & fp_bits
        if reported != expected:
            raise SystemExit(f"{cpu}: hwprobe FP and vector bits {reported:#x}, wanted {expected:#x}")


def check_zama16b(args, elf):
    names = tuple(f"{base[:-1]}{width}" for base in AMO if base.endswith("_b") for width in "wd")
    opcodes = encodings(32, names)
    asm = ["la s0,result", "mv s1,s0", "la s2,data"]
    cases = []
    for name in names:
        size = 4 if name.endswith("_w") else 8
        for offset in range(1, 17 - size):
            if offset % size == 0:
                continue
            cases.append(f"{name} at byte {offset} in a Zama16b block")
            word = opcodes[name] | (5 << 15) | (6 << 20) | (7 << 7) | (3 << 25)
            asm += ["li t3,0x8877665544332211", "sd t3,0(s2)",
                    "li t3,0xffeeddccbbaa9900", "sd t3,8(s2)", f"addi t0,s2,{offset}",
                    "li t1,-37", f".word {word:#x}", "sd t2,0(s0)",
                    "ld t3,0(s2)", "ld t4,8(s2)", "sd t3,8(s0)",
                    "sd t4,16(s0)", "addi s0,s0,24"]
    assemble(args.cc, elf, asm + dump_result(len(cases) * 24) + [".balign 16", "data: .space 16"])
    compare(args, elf, cases, 3, "max", "max")
    compare(args, elf, cases, 3, "rva23u64,+zama16b", "rva23u64,zama16b=on")
    for emu, cpu in ((args.aemu, "max,-zama16b"), (args.qemu, "max,zama16b=off"),
                     (args.aemu, "rva23u64"), (args.qemu, "rva23u64")):
        result = run(emu, elf, cpu)
        if result.returncode != -signal.SIGBUS:
            raise SystemExit(f"{emu} -cpu {cpu}: unaligned AMO returned {result.returncode}")

    # An AMO crossing the block still faults, even though QEMU TCG's serial
    # memory path currently completes it. LR stays naturally aligned on both.
    for insn, offset, reference in (("amoadd.w t1,t2,(t0)", 13, False),
                                    ("amoadd.d t1,t2,(t0)", 9, False),
                                    ("lr.w t1,(t0)", 1, True),
                                    ("lr.d t1,(t0)", 4, True)):
        assemble(args.cc, elf, ["la t0,data", f"addi t0,t0,{offset}", "li t2,1", insn,
                                "li a0,0", "li a7,93", "ecall", ".bss", ".balign 16",
                                "data: .space 32"])
        emulators = (args.aemu, args.qemu) if reference else (args.aemu,)
        for emu in emulators:
            result = run(emu, elf, "max")
            if result.returncode != -signal.SIGBUS:
                raise SystemExit(f"{emu}: expected SIGBUS for {insn} at byte {offset}")
    print(f"{len(cases) * 2} Zama16b results and alignment checks passed")


def check_tagged_atomic_faults(args, elf):
    # Linux-user reports the effective data address after pointer masking.
    for pmlen in (7, 16):
        for insn, offset in (("lr.w t1,(t0)", 1), ("amoadd.d t1,t2,(t0)", 9)):
            assemble(args.cc, elf, [
                "li a0,55", f"li a1,{(pmlen << 24) | 1}", "li a2,0", "li a3,0", "li a4,0",
                "li a7,167", "ecall", "bnez a0,fail",  # PR_SET_TAGGED_ADDR_CTRL
                "li a0,7", "la a1,action", "li a2,0", "li a3,8", "li a7,134", "ecall",
                "bnez a0,fail",  # rt_sigaction(SIGBUS, ...)
                "la t0,data", f"addi t0,t0,{offset}", f"li t2,{1 << 58}", "or t0,t0,t2",
                "li t2,1", insn, "fail: li a0,1", "j exit",
                "handler: li t0,7", "bne a0,t0,fail", "lw t0,8(a1)", "li t1,1",
                "bne t0,t1,fail",  # BUS_ADRALN
                "ld t0,16(a1)", "la t1,data", f"addi t1,t1,{offset}", "bne t0,t1,fail",
                "li a0,0", "exit: li a7,93", "ecall", ".data", ".balign 16",
                "data: .space 32", "action: .quad handler,4,0",  # SA_SIGINFO
            ])
            result = run(args.aemu, elf, "max")
            if result.returncode:
                raise SystemExit(f"PMLEN={pmlen}, {insn}: incorrect alignment fault signal")
    print("Tagged LR and AMO alignment faults report untagged addresses")


def check_cas(args, elf, words):
    cases = []
    asm = ["la s0,result", "mv s1,s0", "la s2,data"]
    for name in CAS:
        for order in range(4):
            for rd, rs2 in ((6, 28), (6, 0), (6, 6)):
                for memory, expected, source in (
                    ((0x123456789abcde80, 0xdcd0), (0x123456789abcde80, 0xdcd0), (37, 44)),
                    ((0x80, 0xdcd0), (0, 0xdcd0), (37, 44)),
                    ((0x80, 0xdcd0), (0x80, 0), (37, 44)),
                    ((0, 0), (0, 0), (37, 44)),
                ):
                    word = words[name] | (5 << 15) | (order << 25) | (rd << 7) | (rs2 << 20)
                    cases.append(f"{name} aqrl={order} rd=x{rd} rs2=x{rs2} "
                                 f"memory={memory} expected={expected} replacement={source}")
                    asm += ["mv t0,s2", f"li t1,{memory[0]}", f"li t2,{memory[1]}",
                            "sd t1,0(t0)", "sd t2,8(t0)", f"li t1,{expected[0]}",
                            f"li t2,{expected[1]}", f"li t3,{source[0]}", f"li t4,{source[1]}",
                            "li ra,0x2766cf4b", f".word {word:#x}", f"sd x{rd},0(s0)",
                            f"sd x{rd + 1},8(s0)", "ld t1,0(t0)", "ld t2,8(t0)",
                            "sd t1,16(s0)", "sd t2,24(s0)", "addi s0,s0,32"]
    assemble(args.cc, elf, asm + dump_result(len(cases) * 32) + [".balign 16", "data: .space 16"])
    compare(args, elf, cases, 4)
    print(f"{len(cases)} Zacas register and memory results")

    # The QEMU CAS translator writes to its zero temporary for rd=x0.
    # Check the old-value discard and the zero register pair independently.
    asm = ["la t0,data", "li ra,73", "li t3,37", "li t4,44"]
    for name in CAS:
        word = words[name] | (28 << 20) | (5 << 15)
        asm += ["sd zero,0(t0)", "sd zero,8(t0)", f".word {word:#x}",
                "bnez zero,1f", "li t1,73", "bne ra,t1,1f", "ld t1,0(t0)", "bne t1,t3,1f",
                "ld t1,8(t0)", f"bne t1,{'t4' if name == 'amocas_q' else 'zero'},1f"]
    asm += ["li a0,0", "li a7,93", "ecall", "1: li a0,1", "li a7,93", "ecall",
            ".bss", ".balign 16", "data: .space 16"]
    assemble(args.cc, elf, asm)
    result = run(args.aemu, elf, "max")
    if result.returncode:
        raise SystemExit(f"Zacas x0 check: status {result.returncode}: {result.stderr!r}")


def check_shared_cas(args, elf, words):
    count = 20_000
    amo = words["amocas_q"] | (28 << 20) | (16 << 15) | (6 << 7) | (3 << 25)
    for emu in (args.aemu, args.qemu):
        fd = os.memfd_create("aemu-amocas-q")
        guests = []
        try:
            os.ftruncate(fd, 4096)
            asm = ["li a0,0", "li a1,4096", "li a2,3", "li a3,1", f"li a4,{fd}",
                   "li a5,0", "li a7,222", "ecall", "bltz a0,2f", "mv a6,a0", f"li s0,{count}",
                   "1: ld t1,0(a6)", "ld t2,8(a6)", "bne t1,t2,1b", "mv t5,t1",
                   "addi t3,t1,1", "mv t4,t3", f".word {amo:#x}",
                   "bne t1,t5,1b", "bne t2,t5,1b", "addi s0,s0,-1", "bnez s0,1b",
                   "li a0,0", "li a7,93", "ecall", "2: li a0,1", "li a7,93", "ecall"]
            assemble(args.cc, elf, asm)
            for _ in range(2):
                guests.append(subprocess.Popen([emu, "-cpu", "max", elf], pass_fds=(fd,)))
            statuses = [guest.wait(timeout=15) for guest in guests]
            pair = struct.unpack("<QQ", os.pread(fd, 16, 0))
            if any(statuses) or pair != (2 * count, 2 * count):
                raise SystemExit(f"{emu}: shared AMOCAS.Q result {pair}, statuses {statuses}")
        finally:
            for guest in guests:
                if guest.poll() is None:
                    guest.kill()
                    guest.wait()
            os.close(fd)
    print(f"AMOCAS.Q completed {2 * count} updates across two processes in each emulator")


def check_half(args, elf, words):
    cases = []
    asm = ["la s0,result", "mv s1,s0"]
    int_dest = ("fclass_h", "feq_h", "flt_h", "fle_h", "fltq_h", "fleq_h",
                "fcvt_w_h", "fcvt_wu_h", "fcvt_l_h", "fcvt_lu_h")
    needs_rm = (*HALF_FUSED, "fadd_h", "fsub_h", "fmul_h", "fdiv_h", "fsqrt_h",
                "fround_h", "froundnx_h", "fcvt_w_h", "fcvt_wu_h", "fcvt_l_h",
                "fcvt_lu_h", "fcvt_h_l", "fcvt_h_lu", "fcvt_h_w", "fcvt_h_wu")
    patterns = ((0, 0x8000, 1), (0x3c00, 0xbc00, 0x3c01),
                (1, 0x7bff, 0x3800), (0x8001, 0, 0x03ff), (0x7c00, 0, 0x8000),
                (0x7c01, 0x7e00, 0xfc00), (0x3e00, 0x3c01, 0xbc00),
                (0x10000, 0x4000, 0x3900), (0xabcdef807fffffff, 0, 0))
    for name in (*HALF_BINARY, *HALF_FUSED, *HALF_UNARY):
        rounds = (0, 1, 2, 3, 4, 7) if name in needs_rm else (0,)
        for rd in (5, 7):
            for rm in rounds:
                word = words[name] | (5 << 15) | (rd << 7) | (rm << 12)
                if name in (*HALF_BINARY, *HALF_FUSED):
                    word |= 6 << 20
                if name in HALF_FUSED:
                    word |= 7 << 27
                for a, b, c in patterns:
                    cases.append(f"{name} rd={rd} rm={rm} inputs={a:#x},{b:#x},{c:#x}")
                    if a <= 0xffff and not name.startswith("fcvt_h_"):
                        a |= 0xffffffffffff0000
                    asm += [f"li t0,{a:#x}", f"li t1,{b | 0xffffffffffff0000:#x}",
                            f"li t2,{c | 0xffffffffffff0000:#x}", "fmv.d.x f5,t0",
                            "fmv.d.x f6,t1", "fmv.d.x f7,t2", "csrwi frm,3", "csrwi fflags,0",
                            f".word {word:#x}"]
                    if name not in int_dest:
                        asm += [f"fmv.x.d x{rd},f{rd}"]
                    asm += [f"sd x{rd},0(s0)", "csrr t3,fflags", "sd t3,8(s0)", "addi s0,s0,16"]
    for imm in range(32):
        word = words["fli_h"] | (imm << 15)
        cases.append(f"fli.h imm={imm}")
        asm += ["csrwi fflags,0", f".word {word:#x}", "fmv.x.d t0,f0",
                "sd t0,0(s0)", "csrr t3,fflags", "sd t3,8(s0)", "addi s0,s0,16"]
    assemble(args.cc, elf, asm + dump_result(len(cases) * 16))
    compare(args, elf, cases, 2)
    print(f"{len(cases)} FP16 results and FP flags")


def check_bf16_scalar(args, elf, words):
    cases = []
    asm = ["la s0,result", "mv s1,s0"]
    patterns = (
        (0, 0x80000000, 1, 0x800000, 0x3F808000, 0x3F808001, 0x7F800000, 0x7F810000,
         0x7F7FFFFF, 0x7FC00000),
        (0, 0x8000, 1, 0x80, 0x3F80, 0x3F81, 0x7F80, 0x7F81, 0x7F7F, 0x7FC0),
    )
    for name, bits, values in zip(BF16_SCALAR, (32, 16), patterns):
        unboxed = 0x1234
        nanbox = (1 << 64) - (1 << bits)
        for value in [value | nanbox for value in values] + [unboxed]:
            for rd in (0, 1):
                for rounding in (0, 1, 2, 3, 4, 7):
                    word = words[name] | (rd << 7) | (rounding << 12)
                    cases.append(f"{name} input={value:#x} rd=f{rd} rm={rounding}")
                    asm += [f"li t0,{value:#x}", "fmv.d.x f0,t0", "csrwi frm,3", "csrwi fflags,0",
                            f".word {word:#x}", f"fmv.x.d t0,f{rd}", "csrr t1,fflags",
                            "sd t0,0(s0)", "sd t1,8(s0)", "addi s0,s0,16"]
    assemble(args.cc, elf, asm + dump_result(len(cases) * 16))
    compare(args, elf, cases, 2)
    print(f"{len(cases)} scalar BF16 results and FP flags")


def check_vector_half(args, elf):
    cases = []
    asm = ["la s0,result", "mv s1,s0", "la s2,left", "la s3,right", "la s4,wide", "la s5,mask"]
    ops = (
        ("vfadd.vv", ",v4,v8", 16, 16), ("vfsub.vv", ",v4,v8", 16, 16),
        ("vfmul.vv", ",v4,v8", 16, 16), ("vfdiv.vv", ",v4,v8", 16, 16),
        ("vfmin.vv", ",v4,v8", 16, 16), ("vfmax.vv", ",v4,v8", 16, 16),
        ("vfsqrt.v", ",v4", 16, 16), ("vfclass.v", ",v4", 16, 16),
        ("vfsgnj.vv", ",v4,v8", 16, 16), ("vfmacc.vv", ",v4,v8", 16, 16),
        ("vfwmul.vv", ",v4,v8", 16, 32), ("vfwmacc.vv", ",v4,v8", 16, 32),
        ("vfwcvt.f.f.v", ",v4", 16, 32), ("vfncvt.f.f.w", ",v4", 32, 16),
    )
    for name, operands, src_width, dest_width in ops:
        data_reg = "s2" if src_width == 16 else "s4"
        acc_reg = "s3" if dest_width == 16 else "s4"
        for vl, vm, start in ((8, 1, 0), (7, 0, 0), (8, 1, 3), (0, 1, 0)):
            for rm in (0, 3):
                mask = "" if vm else ",v0.t"
                cases.append(f"{name} vl={vl} vm={vm} vstart={start} frm={rm}")
                asm += ["vsetivli zero,8,e16,m1,tu,mu", f"vle{src_width}.v v4,({data_reg})",
                        "vle16.v v8,(s3)", f"vle{dest_width}.v v12,({acc_reg})", "vlm.v v0,(s5)",
                        f"csrwi frm,{rm}", "csrwi fflags,0",
                        f"vsetivli zero,{vl},e16,m1,tu,mu", f"csrwi vstart,{start}",
                        f"{name} v12{operands}{mask}", "csrr t1,fflags", "sd t1,0(s0)",
                        "addi s0,s0,8", "vsetivli zero,8,e16,m1,tu,mu",
                        f"vse{dest_width}.v v12,(s0)", "addi s0,s0,32"]
    data = [".section .rodata", ".balign 8",
            "left: .half 0,1,0x7c01,0x7e00,0x8000,0x7bff,0xbf80,0x4000",
            "right: .half 0x7c00,0x0400,0x3f80,0xfc00,0,0x7c01,0x4080,0x3810",
            "wide: .word 1,0x3f808000,0x7f801234,0x7f800000,0xff800000,0x007f0000,"
            "0x3f800000,0x7fc00000", "mask: .byte 91"]
    assemble(args.cc, elf, asm + dump_result(len(cases) * 40) + data)
    compare(args, elf, cases, 5)
    print(f"{len(cases)} vector FP16 results and FP flags")


def check_seed(args, elf):
    asm = ["la s0,result", "mv s1,s0", "csrrw t0,0x015,zero", "srli t0,t0,30", "sd t0,0(s0)"]
    assemble(args.cc, elf, asm + dump_result(8))
    for emu in (args.aemu, args.qemu):
        result = run(emu, elf, "max")
        if result.returncode or result.stdout != struct.pack("<Q", 2):
            raise SystemExit(f"{emu}: Zkr seed returned {result.stdout.hex()}, status {result.returncode}")


def check_control_and_moves(args, elf):
    asm = ["la s0,result", "mv s1,s0", "la t0,target", "ori t0,t0,1", "jalr t0,t0,0",
           "after: unimp", ".balign 2", "target: la t1,after", "xor t1,t0,t1",
           "sd t1,0(s0)", "vsetivli zero,1,e16,m1,tu,mu", "li t0,0x3c00",
           "vmv.v.x v2,t0", "vfmv.f.s f1,v2", "fmv.x.d t0,f1", "sd t0,8(s0)",
           "li t0,0xaaa", ".word 0xce104073", ".word 0xcdc0c073",
           ".word 0xcdc042f3", ".half 0x6081", ".half 0x6281", ".word 0x12345017",
           "sd t0,16(s0)"]
    assemble(args.cc, elf, asm + dump_result(24))
    compare(args, elf, ("JALR odd target and aliased link", "vfmv.f.s e16 boxing",
                        "inactive CFI instruction hints"), 1)


def check_vector_input_widths(args, elf):
    invalid = (
        "vadd.vv v12,v4,v0,v0.t",
        "vadd.vx v12,v0,t0,v0.t",
        "vmerge.vvm v12,v4,v0,v0",
        "vfadd.vv v12,v4,v0,v0.t",
        "vnclip.wv v12,v4,v4",
        "vwaddu.wv v12,v4,v4",
        "vwmacc.vv v12,v13,v4",
        "vwmacc.vx v12,t0,v13",
        "vrgatherei16.vv v12,v4,v4",
        "vredsum.vs v12,v4,v0,v0.t",
        "vwredsum.vs v12,v4,v4",
        "vloxei16.v v12,(zero),v0,v0.t",
        "vsoxei16.v v4,(zero),v4",
    )
    valid = ("vadd.vv v12,v4,v0", "vadd.vx v12,v0,t0",
             "vmseq.vv v0,v4,v8,v0.t", "vredsum.vs v0,v4,v8,v0.t",
             "vadc.vvm v12,v0,v4,v0", "vsbc.vxm v12,v0,t0,v0",
             "vsoxei32.v v4,(zero),v4")
    for expected, instructions in ((-signal.SIGILL, invalid), (0, valid)):
        for insn in instructions:
            assemble(args.cc, elf, ["vsetivli a0,0,e32,m1,tu,mu", insn,
                                   "li a0,0", "li a7,93", "ecall"])
            for emu in (args.qemu, args.aemu):
                result = run(emu, elf, "max")
                if result.returncode != expected:
                    raise SystemExit(f"{emu}: {insn}: status {result.returncode}, expected {expected}")


def check_vector_sweep(args, elf):
    """Use one guest jump table to compare OP-V encodings and register aliases."""
    decode = Path(__file__).resolve().parents[3] / "target/riscv/insn32.decode"
    ops = []
    for line in decode.read_text().splitlines():
        parts = line.partition("#")[0].split()
        if not parts or not parts[0].startswith("v") or parts[0].startswith("vset"):
            continue
        bits = "".join(parts[1:-1] if parts[-1].startswith("@") else parts[1:])
        if len(bits) == 32 and bits.endswith("1010111"):
            word = int(bits.translate(str.maketrans(".-", "00")), 2)
            free = int("".join("1" if bit == "." else "0" for bit in bits), 2)
            ops.append((parts[0], word, free))

    setup = [
        ".option norvc",
        # argv encodes the table index in three nibbles followed by the SEW field.
        "ld t0,16(sp)", "lbu t1,0(t0)", "lbu t2,1(t0)", "lbu t3,2(t0)", "lbu t4,3(t0)",
        "addi t1,t1,-65", "addi t2,t2,-65", "addi t3,t3,-65", "addi t4,t4,-65",
        "slli t1,t1,8", "slli t2,t2,4", "or t1,t1,t2", "or t1,t1,t3", "slli t1,t1,3",
        "la t3,opcodes", "add t3,t3,t1", "slli t4,t4,3",
        "vsetivli zero,4,e64,m2,tu,mu", "la t0,data",
        "vle64.v v4,(t0)", "addi t0,t0,32", "vle64.v v8,(t0)",
        "addi t0,t0,32", "vle64.v v12,(t0)", "addi t0,t0,32", "vlm.v v0,(t0)",
        "li a2,0x54835f3f", "li s0,0xffffffffffffbfa0", "fmv.d.x f8,s0",
        "li s0,0x1111", "fmv.d.x f12,s0", "li s0,3", "vsetvl zero,s0,t4",
        "csrwi vcsr,0", "jalr zero,t3,0", "opcodes:",
    ]
    epilogue = [
        "done:", "la s1,result", "sd a2,0(s1)", "fmv.x.d t0,f12", "sd t0,8(s1)",
        "csrr t0,fflags", "sd t0,16(s1)", "csrr t0,vcsr", "sd t0,24(s1)",
        "addi t0,s1,32", "vsetivli zero,4,e64,m2,tu,mu", "vse64.v v12,(t0)",
        *dump_result(64),
        ".section .rodata", ".balign 8", "data:",
        ".quad 0x7f8012343f801234,0x800080007f817f81,0x55cf839203a9ca1a,0x0101010101111111",
        ".quad 0x400000007fc00000,0x439830eb6c098100,0xfedcba9876543210,0x0123456789abcdef",
        ".quad 1,0x010101,0xffffa6015512f4f1,0xa9876543ffffffff", ".word 0xa55a6e7f",
    ]
    cases = []
    table = []
    for rd, rs1, rs2 in ((12, 8, 4), (12, 0, 4), (12, 8, 0), (0, 8, 4)):
        for name, word, free in ops:
            for vm in ((0, 1) if free & (1 << 25) else (word >> 25 & 1,)):
                operands = (vm << 25) | (rs2 << 20) | (rs1 << 15) | (rd << 7)
                table += [f".word {word | (free & operands):#x}", "j done"]
                cases.append((name, vm, rd, rs1, rs2))
    assemble(args.cc, elf, setup + table + epilogue)
    for index, (name, vm, rd, rs1, rs2) in enumerate(cases):
        for sew_field in range(4):
            fields = (index >> 8, index >> 4 & 15, index & 15, sew_field)
            guest_arg = "".join(chr(ord("A") + value) for value in fields)
            ref = run(args.qemu, elf, "max", (guest_arg,))
            dut = run(args.aemu, elf, "max", (guest_arg,))
            compare_state = (rd, rs1, rs2) == (12, 8, 4)
            if ref.returncode == -signal.SIGILL and dut.returncode == ref.returncode:
                continue
            if (ref.returncode or dut.returncode or len(ref.stdout) != 64 or len(dut.stdout) != 64 or
                (compare_state and ref.stdout != dut.stdout)):
                raise SystemExit(f"{name} SEW={8 << sew_field} vm={vm} regs={rd},{rs1},{rs2}: "
                                 f"QEMU {ref.returncode}/{ref.stdout.hex()}, "
                                 f"AEMU {dut.returncode}/{dut.stdout.hex()}")
    print(f"{len(ops)} OP-V encodings across {4 * len(cases)} executions per emulator")


def check_bf16_vector(args, elf, words):
    cases = []
    asm = ["la s0,result", "mv s1,s0", "la s2,lhs", "la s3,rhs",
           "la s4,acc", "la s5,mask"]
    for name in BF16_VECTOR:
        narrow = name == "vfncvtbf16_f_f_w"
        wd = 16 if narrow else 32
        rd, rs2 = (4, 12) if narrow else (12, 4)
        rs1 = 8 if name == "vfwmaccbf16_vv" else 5 if name == "vfwmaccbf16_vf" else 0
        for vl, vm, start in ((8, 1, 0), (7, 0, 0), (8, 1, 3), (0, 1, 0)):
            for round_mode in range(5):
                cases.append(f"{name} vl={vl} vm={vm} vstart={start} frm={round_mode}")
                word = words[name] | (rs2 << 20) | (rs1 << 15) | (rd << 7) | (vm << 25)
                asm += ["vsetivli zero,8,e16,m1,tu,mu", "vle16.v v4,(s2)",
                        "vle16.v v8,(s3)", "vle32.v v12,(s4)", "vlm.v v0,(s5)",
                        "li t0,0xffffffffffff3f81", "fmv.d.x f5,t0",
                        f"csrwi frm,{round_mode}", "csrwi fflags,0",
                        f"vsetivli zero,{vl},e16,m1,tu,mu", f"csrwi vstart,{start}",
                        f".word {word:#x}", "csrr t1,fflags", "sd t1,0(s0)",
                        "addi s0,s0,8", "vsetivli zero,8,e16,m1,tu,mu",
                        f"vse{wd}.v v{rd},(s0)", "addi s0,s0,32"]
    data = [".section .rodata", ".balign 8",
            "lhs: .half 1,0x3f81,0x7f81,0x7f80,0x8000,0xbf7f,0x40ee,0x7fc1",
            "rhs: .half 0x7f7f,0x3f81,0x3f81,0,0x7f80,0x4000,0x4048,0x7fc1",
            "acc: .word 1,0x3f808000,0x7f801234,0x7f800000,0xff800000,0x007f0000,"
            "0x3f800000,0x7fc00000", "mask: .byte 91"]
    assemble(args.cc, elf, asm + dump_result(len(cases) * 40) + data)
    compare(args, elf, cases, 5)
    print(f"{len(cases)} vector BF16 results and FP flags")

    # The reference uses the binary16 NaN for this unboxed BF16 scalar.
    word = words["vfwmaccbf16_vf"] | (1 << 25) | (4 << 20) | (5 << 15) | (12 << 7)
    asm = ["vsetivli zero,1,e16,m1,tu,mu", "li t0,0x3f80", "fmv.d.x f5,t0",
           "vmv.v.x v4,t0", "vsetivli zero,1,e32,m2,tu,mu", "vmv.v.i v12,0",
           "vsetivli zero,1,e16,m1,tu,mu", f".word {word:#x}",
           "vsetivli zero,1,e32,m2,tu,mu", "vmv.x.s t0,v12", "li t1,0x7fc00000",
           "xor t0,t0,t1", "snez a0,t0", "li a7,93", "ecall"]
    assemble(args.cc, elf, asm)
    result = run(args.aemu, elf, "max")
    if result.returncode:
        raise SystemExit(f"BF16 NaN-box check: status {result.returncode}: {result.stderr!r}")


def alt_vtype(sew, vl):
    vtype = 0x100 | (0x8 if sew == 16 else 0)
    return [f"li t1,{vtype:#x}", f"li t2,{vl}", "vsetvl zero,t2,t1"]


def check_bf16_alt(args, elf):
    names_16 = (
        *(f"{op}_{form}" for op in ("vfadd", "vfsub", "vfmul", "vfmin", "vfmax",
                                    "vfsgnj", "vfsgnjn", "vfsgnjx", "vfmacc", "vfnmacc",
                                    "vfmsac", "vfnmsac", "vfmadd", "vfnmadd", "vfmsub",
                                    "vfnmsub", "vfwadd", "vfwsub", "vfwmul", "vfwmacc",
                                    "vfwnmacc", "vfwmsac", "vfwnmsac", "vmfeq", "vmfne",
                                    "vmflt", "vmfle") for form in ("vv", "vf")),
        *(f"{op}_{form}" for op in ("vfwadd", "vfwsub") for form in ("wv", "wf")),
        "vfrsub_vf", "vmfgt_vf", "vmfge_vf", "vfclass_v", "vfrsqrt7_v", "vfrec7_v",
        "vfslide1up_vf", "vfslide1down_vf", "vfmerge_vfm",
        "vfwcvt_f_f_v", "vfncvt_f_f_w", "vfncvt_rod_f_f_w", *BF16_VECTOR,
    )
    names_8 = ("vfwcvt_f_xu_v", "vfwcvt_f_x_v", "vfncvt_x_f_w", "vfncvt_xu_f_w",
               "vfncvt_rtz_x_f_w", "vfncvt_rtz_xu_f_w")
    words = encodings(32, (*names_16, *names_8))
    cases = []
    asm = ["la s0,result", "mv s1,s0", "la s2,lhs", "la s3,rhs", "la s4,acc", "la s5,mask"]
    for sew, names in ((16, names_16), (8, names_8)):
        for name in names:
            rs1 = (8 if name.endswith(("_vv", "_wv")) else
                   5 if name.endswith(("_vf", "_wf", "_vfm")) else 0)
            for vl, vm, start in ((8, 1, 0), (7, 0, 0), (8, 1, 3), (0, 1, 0)):
                if name == "vfmerge_vfm" and vm:
                    continue
                for rounding in (0, 3):
                    word = words[name] | (4 << 20) | (rs1 << 15) | (12 << 7) | (vm << 25)
                    cases.append(f"{name} alt e{sew} vl={vl} vm={vm} vstart={start} frm={rounding}")
                    asm += ["vsetivli zero,4,e64,m2,tu,mu", "vle64.v v4,(s2)",
                            "vle64.v v8,(s3)", "vle64.v v12,(s4)", "vlm.v v0,(s5)",
                            "li t0,0xffffffffffff3f81", "fmv.d.x f5,t0",
                            f"csrwi frm,{rounding}", "csrwi fflags,0", *alt_vtype(sew, vl),
                            f"csrwi vstart,{start}", f".word {word:#x}",
                            "csrr t1,fflags", "sd t1,0(s0)", "csrr t1,vstart", "sd t1,8(s0)",
                            "addi s0,s0,16", "vsetivli zero,4,e64,m2,tu,mu",
                            "vse64.v v12,(s0)", "addi s0,s0,32"]
    data = [".section .rodata", ".balign 8",
            "lhs: .half 1,0x3f81,0x7f81,0x7f80,0x8000,0xbf7f,0x40ee,0x7fc1",
            "     .word 0xbf900000,0x3fbc0000,1,0x80140000",
            "rhs: .half 0x7f7f,0x3f81,0x3f81,0,0x7f80,0x4000,0x4048,0x7fc1",
            "     .quad 0,0",
            "acc: .word 1,0x3f808000,0x7f801234,0x7f800000,0xff800000,0x007f0000,"
            "0x3f800000,0x7fc00000", "mask: .byte 91"]
    assemble(args.cc, elf, asm + dump_result(len(cases) * 48) + data)
    compare(args, elf, cases, 6)
    print(f"{len(cases)} alternate BF16 vector results and FP flags")

    asm = ["la s0,result", "mv s1,s0", *alt_vtype(16, 1), "csrr t0,vtype", "sd t0,0(s0)",
           "li t0,0x3f80", "fmv.d.x f5,t0", "vfmv.v.f v12,f5", "vmv.x.s t0,v12",
           "sd t0,8(s0)", "vfmv.f.s f6,v12", "fmv.x.d t0,f6", "sd t0,16(s0)",
           "li t0,0xffffffffffff3f81", "fmv.d.x f5,t0", "vfmv.s.f v12,f5",
           "vadd.vi v12,v12,1", "vmv.x.s t0,v12", "sd t0,24(s0)",
           "li t1,0x110", "vsetvl t0,t2,t1", "csrr t0,vtype", "sd t0,32(s0)"]
    assemble(args.cc, elf, asm + dump_result(40))
    compare(args, elf, ("vtype.ALTFMT", "vfmv.v.f unboxed BF16", "vfmv.f.s BF16",
                        "vfmv.s.f and integer ALU", "reserved alternate e32 vtype"), 1)

    for sew, insn in ((8, "vfadd.vv v12,v4,v8"), (16, "vfdiv.vv v12,v4,v8"),
                      (16, "vfsqrt.v v12,v4"), (16, "vfredosum.vs v12,v4,v8"),
                      (16, "vfcvt.x.f.v v12,v4"), (16, "vfwmacc.vv v12,v8,v0,v0.t"),
                      (16, "vfwnmsac.vf v12,f5,v0,v0.t")):
        assemble(args.cc, elf, [*alt_vtype(sew, 1), insn, "li a0,0", "li a7,93", "ecall"])
        for emu in (args.qemu, args.aemu):
            result = run(emu, elf, "max")
            if result.returncode != -signal.SIGILL:
                raise SystemExit(f"{emu}: {insn} with alternate e{sew}: {result.returncode}")

    assemble(args.cc, elf, [*alt_vtype(16, 1), "vfadd.vv v12,v4,v8", "li a0,0",
                           "li a7,93", "ecall"])
    for emu in (args.qemu, args.aemu):
        if run(emu, elf, "rva23u64").returncode != -signal.SIGILL:
            raise SystemExit(f"{emu}: alternate format accepted without Zvfbfa")


def check_fp_inx(args, elf):
    binary = tuple(f"{op}_{fmt}" for fmt in "sdh"
                   for op in ("fadd", "fsub", "fmul", "fdiv", "fmin", "fmax", "feq", "flt",
                              "fle", "fsgnj", "fsgnjn", "fsgnjx"))
    fused = tuple(f"{op}_{fmt}" for fmt in "sdh"
                  for op in ("fmadd", "fmsub", "fnmadd", "fnmsub"))
    unary = tuple(f"{op}_{fmt}" for fmt in "sdh"
                  for op in ("fsqrt", "fclass", "fcvt_w", "fcvt_wu", "fcvt_l", "fcvt_lu"))
    convert = tuple(f"fcvt_{dst}_{src}" for dst in "sdh" for src in "sdh" if dst != src)
    from_int = tuple(f"fcvt_{fmt}_{src}" for fmt in "sdh" for src in ("w", "wu", "l", "lu"))
    names = (*binary, *fused, *unary, *convert, *from_int)
    words = encodings(32, names)
    operands = {
        "h": (0x3800, 0xbc00, 0x7c00, 0x7c01, 0x7e00, 0x8000, 1, 0),
        "s": (0x3f000000, 0xbf800000, 0x7f800000, 0x7f800001, 0x7fc00000, 0x80000000, 1, 0),
        "d": (0x3fe0000000000000, 0xbff0000000000000, 0x7ff0000000000000,
              0x7ff0000000000001, 0x7ff8000000000000, 0x8000000000000000, 1, 0),
    }
    cases = []
    asm = [".option norvc", "la s0,result", "mv s1,s0"]
    for name in names:
        fmt = name.split("_", 1)[1].split("_")[-1]
        if name in from_int:
            fmt = name.split("_")[1]
        values = operands[fmt]
        junk = 0xb987654300000000 if fmt != "d" else 0
        for i, lhs in enumerate(values):
            rhs, acc = values[(i + 3) % len(values)], values[(i + 5) % len(values)]
            for rd in (7, 5, 0):
                word = words[name] | (5 << 15) | (rd << 7)
                if name in binary or name in fused:
                    word |= 6 << 20
                if name in fused:
                    word |= 28 << 27
                cases.append(f"{name} {lhs:#x}/{rhs:#x}/{acc:#x} rd=x{rd}")
                asm += [f"li t0,{lhs | junk:#x}", f"li t1,{rhs:#x}", f"li t3,{acc:#x}",
                        "li t2,-1", "csrwi fflags,0", f".word {word:#x}",
                        f"sd x{rd},0(s0)", "csrr t0,fflags", "sd t0,8(s0)", "addi s0,s0,16"]
    assemble(args.cc, elf, asm + dump_result(len(cases) * 16))
    compare(args, elf, cases, 2, "max,+zdinx,+zhinx", "rv64i,zdinx=on,zhinx=on")
    print(f"{len(cases)} floating-point results and flags with integer registers")

    probes = (
        ("fcvt.h.s f7,f5", "zhinxmin", 0),
        ("fadd.h f7,f5,f6", "zhinxmin", -signal.SIGILL),
        ("fadd.h f7,f5,f6", "zfinx", -signal.SIGILL),
        ("fadd.d f7,f5,f6", "zfinx", -signal.SIGILL),
        ("fadd.s f7,f5,f6", "zfinx", 0),
        ("fmv.x.w t2,f5", "zdinx", -signal.SIGILL),
        ("fld f7,0(zero)", "zdinx", -signal.SIGILL),
        ("flh f7,0(zero)", "zhinx", -signal.SIGILL),
        ("fli.h f7,1.0", "zhinx", -signal.SIGILL),
        ("vsetvli t0,zero,e8,m1,tu,mu", "zfinx", -signal.SIGILL),
        ("csrr t0,vlenb", "zfinx", -signal.SIGILL),
    )
    for insn, ext, expected in probes:
        assemble(args.cc, elf, [".option arch,+zfh,+zfa", ".option norvc", insn,
                               "li a0,0", "li a7,93", "ecall"])
        for emu, cpu in ((args.aemu, f"max,+{ext}"), (args.qemu, f"rv64i,{ext}=on")):
            result = run(emu, elf, cpu)
            if result.returncode != expected:
                raise SystemExit(f"{emu}: {ext} {insn}: {result.returncode}, expected {expected}")


def check_crypto_groups(args, elf, words):
    cases = []
    asm = ["la s0,result", "mv s1,s0", "la s2,values", "addi s3,s2,32", "addi s4,s3,32"]
    for name in (*GHASH, *AES, *SM4):
        destinations = (8, 12) if name.endswith("_vs") else (4, 8, 12)
        immediates = range(32) if name.endswith("_vi") else (8 if name == "vghsh_vv" else 0,)
        for rd in destinations:
            for imm in immediates:
                word = words[name] | (4 << 20) | (imm << 15) | (rd << 7)
                for vl, lmul, start in ((8, 2, 0), (8, 2, 4), (4, 2, 0), (4, 1, 0), (0, 1, 0)):
                    cases.append(f"{name} vd=v{rd} vl={vl} lmul={lmul} vstart={start} imm={imm}")
                    asm += ["vsetivli zero,8,e32,m2,tu,mu", "vle32.v v4,(s2)",
                            "vle32.v v8,(s3)", "vle32.v v12,(s4)",
                            f"vsetivli zero,{vl},e32,m{lmul},tu,mu", f"csrwi vstart,{start}",
                            f".word {word:#x}", "csrr t0,vstart", "sd t0,0(s0)", "addi s0,s0,8",
                            "vsetivli zero,8,e32,m2,tu,mu", f"vse32.v v{rd},(s0)", "addi s0,s0,32"]
    rng = random.Random(0x5A564B47)
    data = [".section .rodata", ".balign 8", "values:"]
    data += [f".word {rng.getrandbits(32):#x}" for _ in range(24)]
    assemble(args.cc, elf, asm + dump_result(len(cases) * 40) + data)
    compare(args, elf, cases, 5)
    print(f"{len(cases)} AES, GHASH and SM4 group results")


def check_hash_groups(args, elf, words):
    cases = []
    asm = ["la s0,result", "mv s1,s0", "la s2,values", "addi s3,s2,64", "addi s4,s3,64"]
    for name in (*SHA2, *SM3):
        for sew in (32, 64) if name in SHA2 else (32,):
            egs = 4 if name in SHA2 else 8
            small_lmul = egs * sew // 128
            large_lmul = small_lmul * 2
            destinations = (8, 12) if name in SM3 else (12,)
            immediates = range(32) if name == "vsm3c_vi" else (8,)
            full_vtype = f"{2 * egs},e{sew},m{large_lmul},tu,mu"
            for rd in destinations:
                for imm in immediates:
                    word = words[name] | (4 << 20) | (imm << 15) | (rd << 7)
                    for vl, lmul, start in ((2 * egs, large_lmul, 0), (2 * egs, large_lmul, egs),
                                            (egs, large_lmul, 0), (egs, small_lmul, 0),
                                            (0, small_lmul, 0)):
                        cases.append(f"{name} vd=v{rd} sew={sew} vl={vl} lmul={lmul} "
                                     f"vstart={start} imm={imm}")
                        asm += [f"vsetivli zero,{full_vtype}", f"vle{sew}.v v4,(s2)",
                                f"vle{sew}.v v8,(s3)", f"vle{sew}.v v12,(s4)",
                                f"vsetivli zero,{vl},e{sew},m{lmul},tu,mu",
                                f"csrwi vstart,{start}", f".word {word:#x}", "csrr t0,vstart",
                                "sd t0,0(s0)", "addi s0,s0,8", f"vsetivli zero,{full_vtype}",
                                f"vse{sew}.v v{rd},(s0)", "addi s0,s0,64"]
    rng = random.Random(0x5A564B48)
    data = [".section .rodata", ".balign 8", "values:"]
    data += [f".quad {rng.getrandbits(64):#x}" for _ in range(24)]
    assemble(args.cc, elf, asm + dump_result(len(cases) * 72) + data)
    compare(args, elf, cases, 9)
    print(f"{len(cases)} SHA-2 and SM3 group results")


def check_compressed(args, elf):
    words = encodings(16, COMPRESSED)
    models = ("max,+zcmp,+zcmt", "max,c=off,zca=on,zcd=off,zcmp=on,zcmt=on")
    cases = []
    regs = (1, 8, 9, *range(18, 28))
    asm = ["la t4,result", "mv t5,t4", "la sp,stack_top", "mv t6,sp"]
    for rlist in range(4, 16):
        count = 13 if rlist == 15 else rlist - 3
        for spimm in range(4):
            param = (rlist << 4) | (spimm << 2)
            asm += [f"li x{reg},{0x1200000000 + reg}" for reg in regs]
            asm += [f".half {words['cm_push'] | param:#x}",
                    "sub t0,t6,sp", "sd t0,0(t4)", "addi t4,t4,8"]
            cases.append(f"cm.push list={rlist} spimm={spimm} adjustment")
            for i in range(1, count + 1):
                asm += [f"ld t0,{-8 * i}(t6)", "sd t0,0(t4)", "addi t4,t4,8"]
                cases.append(f"cm.push list={rlist} spimm={spimm} stack word {-8 * i}")
            asm += [f"li x{reg},0" for reg in regs]
            asm += [f".half {words['cm_pop'] | param:#x}",
                    "sub t0,t6,sp", "sd t0,0(t4)", "addi t4,t4,8"]
            cases.append(f"cm.pop list={rlist} spimm={spimm} adjustment")
            for reg in regs:
                asm += [f"sd x{reg},0(t4)", "addi t4,t4,8"]
                cases.append(f"cm.pop list={rlist} spimm={spimm} x{reg}")
    for name in ("cm_popret", "cm_popretz"):
        param = 4 << 4
        asm += [f"la ra,{name}_returned", "li a0,73",
                f".half {words['cm_push'] | param:#x}", "li ra,0",
                f".half {words[name] | param:#x}", "unimp",
                f"{name}_returned:", "sd a0,0(t4)", "sub t0,t6,sp", "sd t0,8(t4)",
                "addi t4,t4,16"]
        cases += [f"{name} a0", f"{name} stack adjustment"]
    moves = (2 << 7) | (7 << 2)
    asm += ["li s2,18", "li s7,23", f".half {words['cm_mva01s'] | moves:#x}",
            "sd a0,0(t4)", "sd a1,8(t4)", "li a0,10", "li a1,11",
            f".half {words['cm_mvsa01'] | moves:#x}", "sd s2,16(t4)", "sd s7,24(t4)",
            "la t0,jvt", "ori t0,t0,63", "csrw 0x17,t0", f".half {words['cm_jalt']:#x}", "unimp",
            "jump_target:", f".half {words['cm_jalt'] | (32 << 2):#x}",
            "link_return:", "sd t0,32(t4)", "mv s1,t5"]
    cases += ["cm.mva01s a0", "cm.mva01s a1", "cm.mvsa01 s2", "cm.mvsa01 s7", "cm.jalt"]
    data = [".balign 16", ".space 256", "stack_top:", ".text",
            "link_target: la t0,link_return", "xor t0,t0,ra", "ret",
            ".balign 64", "jvt: .quad jump_target+1", ".space 248", ".quad link_target+1"]
    assemble(args.cc, elf, asm + dump_result(len(cases) * 8) + data)
    compare(args, elf, cases, 1, *models)
    print(f"{len(cases)} Zcmp and Zcmt register, stack and control-flow results")

    for inst, setup, expected in (
        (words["cm_push"], [], -signal.SIGILL),
        (words["cm_mvsa01"], [], -signal.SIGILL),
        (words["cm_jalt"], ["csrwi 0x17,1"], -signal.SIGSEGV),
    ):
        assemble(args.cc, elf, [*setup, f".half {inst:#x}", "li a0,0", "li a7,93", "ecall"])
        for emu, model in zip((args.aemu, args.qemu), models):
            result = run(emu, elf, model)
            if result.returncode != expected:
                raise SystemExit(f"{emu} Zcmp/Zcmt {inst:#06x}: status {result.returncode}, "
                                 f"wanted {expected}: {result.stderr!r}")


def check_abs_difference(args, elf, words):
    cases = []
    asm = ["la s0,result", "mv s1,s0"]
    data = [".section .rodata", ".balign 8", "mask: .byte 5"]
    for sew in (8, 16, 32, 64):
        sign = 1 << (sew - 1)
        mask = (1 << sew) - 1
        lanes = min(4, 128 // sew)
        directive = {8: "byte", 16: "half", 32: "word", 64: "quad"}[sew]
        for reg, values in ((4, (sign, sign - 1, 0, mask)), (8, (sign - 1, sign, mask, 0))):
            values = ", ".join(hex(value) for value in values)
            data += [f"src{reg}_{sew}: .{directive} {values}"]
        for name in VABD:
            widen = name.startswith("vw")
            if widen and sew > 16:
                continue
            dest_width = sew * 2 if widen else sew
            rs1 = 5 if name.endswith("_vx") else 8
            for vm, start in ((1, 0), (0, 0), (1, 1)):
                word = words[name] | (4 << 20) | (rs1 << 15) | (12 << 7) | (vm << 25)
                cases.append(f"{name} sew={sew} vm={vm} vstart={start}")
                asm += [f"vsetivli zero,{lanes},e{dest_width},m1,tu,mu", "vmv.v.i v12,-1",
                        f"vsetivli zero,{lanes},e{sew},m1,tu,mu", f"la s2,src4_{sew}",
                        f"vle{sew}.v v4,(s2)", f"la s2,src8_{sew}", f"vle{sew}.v v8,(s2)",
                        "la s2,mask", "vlm.v v0,(s2)", f"li t0,{sign - 1}",
                        f"csrwi vstart,{start}", f".word {word:#x}",
                        "csrr t0,vstart", "sd t0,0(s0)", "addi s0,s0,8",
                        f"vse{dest_width}.v v12,(s0)", "addi s0,s0,16"]
    assemble(args.cc, elf, asm + dump_result(len(cases) * 24) + data)
    compare(args, elf, cases, 3, "max,+zvabd", "max,x-zvabd=on")
    print(f"{len(cases)} Zvabd results")


def check_removed_vendor_extensions(args, elf):
    probes = (
        ("xtheadba", 0x0200100b),        # th.addsl
        ("xventanacondops", 0x0000607b),  # vt.maskc
        ("xlrbr", 0x61001013),           # crc32.b
        ("xmipscbop", 0x1ff0000b),       # mips.pref
        ("xsfvqmaccdod", 0xb244285b),    # sf.vqmaccu.2x8x2
    )
    for feature, word in probes:
        assemble(args.cc, elf, ["vsetivli zero,0,e8,m2,tu,mu", f".word {word:#x}",
                               "li a0,0", "li a7,93", "ecall"])
        for emu in (args.aemu, args.qemu):
            result = run(emu, elf, "max")
            if result.returncode != -signal.SIGILL:
                raise SystemExit(f"{emu}: {feature} encoding {word:#x}: "
                                 f"status {result.returncode}, expected SIGILL")
        result = run(args.aemu, elf, f"max,+{feature}")
        if result.returncode != 2 or b"unknown RISC-V CPU feature" not in result.stderr:
            raise SystemExit(f"{feature}: expected an unknown CPU feature error, "
                             f"got {result.returncode}: {result.stderr!r}")
    print(f"{len(probes)} removed vendor extension probes passed")


def check_memory_alignment(args, elf):
    probes = (
        ("ld a2,0(a1)", True), ("sd a2,0(a1)", True),
        ("c.lh a2,0(a1)", True), ("c.sh a2,0(a1)", True),
        ("flh fa0,0(a1)", True), ("fsh fa0,0(a1)", True),
        ("fld fa0,0(a1)", True), ("fsd fa0,0(a1)", True),
        ("vle32.v v8,(a1)", True), ("vlseg2e32ff.v v8,(a1)", True),
        ("vse32.v v8,(a1)", True), ("vl1re32.v v8,(a1)", True),
        ("lb a2,0(a1)", False), ("vl1re8.v v8,(a1)", False),
        ("vmclr.m v0; vle32.v v8,(a1),v0.t", False),
        ("vsetivli zero,0,e32,m1,tu,mu; vse32.v v8,(a1)", False),
    )
    for insn, strict in probes:
        for offset in (0, 1):
            assemble(args.cc, elf, [".option arch,+zcb,+zfh", "la a1,data", f"addi a1,a1,{offset}",
                                    "vsetivli zero,2,e32,m1,tu,mu", insn,
                                    "li a0,0", "li a7,93", "ecall", ".bss", ".balign 64",
                                    "data: .space 64"])
            expected = -signal.SIGBUS if strict and offset else 0
            for emu, disabled in ((args.qemu, "max,zicclsm=off"), (args.aemu, "max,-zicclsm")):
                for cpu, status in (("max", 0), (disabled, expected)):
                    result = run(emu, elf, cpu)
                    if result.returncode != status:
                        raise SystemExit(f"{emu} {cpu} offset={offset} {insn}: status "
                                         f"{result.returncode}, wanted {status}: {result.stderr!r}")
    print(f"{len(probes)} scalar, compressed, FP and vector alignment probes passed")


def check_vector_length_policy(args, elf):
    cases, asm = [], ["la s0,result", "mv s1,s0"]
    for avl in (0, 3, 4, 5, 6, 7, 8, 9, 31):
        for setup in (f"vsetivli t0,{avl},e32,m1,tu,mu",
                      f"li a0,{avl}; vsetvli t0,a0,e32,m1,tu,mu",
                      f"li a0,{avl}; li a1,16; vsetvl t0,a0,a1"):
            cases.append(setup)
            asm += ["csrwi vstart,3", setup, "call record_vl"]
    for setup in ("vsetvli zero,zero,e64,m1,tu,mu", "vsetvli zero,zero,e64,m2,tu,mu",
                  "li a1,24; vsetvl zero,zero,a1", "vsetivli zero,0,e64,m1,tu,mu"):
        cases.append(setup)
        asm += ["vsetivli t0,4,e32,m1,tu,mu", "csrwi vstart,3", setup, "call record_vl"]
    asm += ["li a0,1", "mv a1,s1", f"li a2,{len(cases) * 32}", "li a7,64", "ecall",
            "li a0,0", "li a7,93", "ecall", "record_vl:", "sd t0,0(s0)",
            "csrr t1,vl", "sd t1,8(s0)", "csrr t1,vtype", "sd t1,16(s0)",
            "csrr t1,vstart", "sd t1,24(s0)", "addi s0,s0,32", "ret",
            ".bss", ".balign 8", f"result: .space {len(cases) * 32}"]
    assemble(args.cc, elf, asm)
    for half in ("off", "on"):
        for vill in ("off", "on"):
            cpu = f"max,rvv_vl_half_avl={half},rvv_vsetvl_x0_vill={vill}"
            compare(args, elf, cases, 4, cpu, cpu)
    print(f"{len(cases) * 4} AVL, VL and vtype policy cases passed")


def check_gates(args, elf, words):
    vec = words["vclmul_vv"] | (1 << 25)
    lh = words["lh_aqrl"] | (5 << 15) | (6 << 7)
    sh = words["sh_aqrl"] | (5 << 15) | (6 << 20)
    amoh = words["amoadd_h"] | (5 << 15) | (6 << 20) | (7 << 7)
    vg = words["vgmul_vv"] | (4 << 20) | (8 << 7)
    aes = words["vaesz_vs"] | (4 << 20) | (4 << 7)
    aes_lmul = words["vaesz_vs"] | (5 << 20) | (4 << 7)
    bf16_overlap = words["vfwmaccbf16_vv"] | (1 << 25) | (5 << 20) | (8 << 15) | (4 << 7)
    casq = words["amocas_q"] | (5 << 15) | (6 << 7) | (28 << 20)
    sha = words["vsha2ch_vv"] | (4 << 20) | (8 << 15) | (12 << 7)
    aligned = ["andi t0,sp,-8"]
    misaligned = ["ori t0,sp,1"]
    probes = [
        (words["brev8"], "rva23u64", "rva23u64", -signal.SIGILL),
        (words["brev8"], "rva23u64,+zbkb", "rva23u64,zbkb=on", 0),
        (words["aes64es"], "max,-zkne", "max,zkne=off", -signal.SIGILL),
        (words["aes64ds"], "max,-zkne", "max,zkne=off", 0),
        (words["aes64ks1i"], "max,-zkne", "max,zkne=off", 0),
        (words["aes64ks1i"] | (11 << 20), "max", "max", -signal.SIGILL),
        (words["clmul"], "rva23u64,+zbkc", "rva23u64,zbkc=on", 0),
        (words["clmulr"], "rva23u64,+zbkc", "rva23u64,zbkc=on", -signal.SIGILL),
    ]
    probes = [(word, [], *rest) for word, *rest in probes] + [
        (vec, ["vsetivli zero,1,e64,m1,tu,mu"], "max", "max", 0),
        (vec, ["vsetivli zero,1,e64,m1,tu,mu"], "max,-zvbc", "max,zvbc=off", -signal.SIGILL),
        (vec, ["vsetivli zero,1,e32,m1,tu,mu"], "max", "max", -signal.SIGILL),
        (lh | (2 << 25), aligned, "rva23u64", "rva23u64", -signal.SIGILL),
        (lh | (1 << 25), aligned, "max", "max", -signal.SIGILL),
        (sh | (2 << 25), aligned, "max", "max", -signal.SIGILL),
        (lh | (2 << 25), misaligned, "max", "max", -signal.SIGBUS),
        (sh | (1 << 25), misaligned, "max", "max", -signal.SIGBUS),
        (amoh, misaligned, "max", "max", -signal.SIGBUS),
        (casq | (1 << 7), aligned, "max", "max", -signal.SIGILL),
        (casq, misaligned, "max", "max", -signal.SIGBUS),
        (casq, aligned, "max,-zacas", "max,zacas=off", -signal.SIGILL),
        (words["fcvt_bf16_s"], [], "rva23u64", "rva23u64", -signal.SIGILL),
        (words["fcvt_bf16_s"], [], "rva23u64,+zfbfmin", "rva23u64,zfbfmin=on", 0),
        (words["fadd_h"], [], "rva23u64", "rva23u64", -signal.SIGILL),
        (words["fadd_h"], [], "rva23u64,+zfh", "rva23u64,zfh=on", 0),
        (0x015012f3, [], "rva23u64", "rva23u64", -signal.SIGILL),  # csrrw t0,seed,zero
        (0x015022f3, [], "max", "max", -signal.SIGILL),  # csrrs t0,seed,zero
        (words["vfwcvtbf16_f_f_v"] | (1 << 25) | (4 << 7),
         ["vsetivli zero,1,e32,m1,tu,mu"], "max", "max", -signal.SIGILL),
        (vg, ["vsetivli zero,3,e32,m1,tu,mu"], "max", "max", -signal.SIGILL),
        (vg, ["vsetivli zero,4,e32,m1,tu,mu", "csrwi vstart,2"], "max", "max", -signal.SIGILL),
        (vg, ["vsetivli zero,0,e32,mf2,tu,mu"], "max", "max", -signal.SIGILL),
        (vg, ["vsetivli zero,4,e32,m1,tu,mu"], "max,-zvkg", "max,zvkg=off", -signal.SIGILL),
        (aes, ["vsetivli zero,4,e32,m1,tu,mu"], "max", "max", -signal.SIGILL),
        (aes_lmul, ["vsetivli zero,4,e32,m2,tu,mu"], "max", "max", -signal.SIGILL),
        (bf16_overlap, ["vsetivli zero,1,e16,m1,tu,mu"], "max", "max", -signal.SIGILL),
        (sha, ["vsetivli zero,4,e32,m1,tu,mu"],
         "rva23u64,+zvknha", "rva23u64,zvknha=on", 0),
        (sha, ["vsetivli zero,4,e64,m2,tu,mu"],
         "rva23u64,+zvknha", "rva23u64,zvknha=on", -signal.SIGILL),
    ]
    for word, setup, aemu_cpu, qemu_cpu, expected in probes:
        assemble(args.cc, elf, [*setup, f".word {word:#x}", "li a0,0", "li a7,93", "ecall"])
        for emu, cpu in ((args.aemu, aemu_cpu), (args.qemu, qemu_cpu)):
            result = run(emu, elf, cpu)
            if result.returncode != expected:
                raise SystemExit(f"{emu} -cpu {cpu}, {word:#010x}: status "
                                 f"{result.returncode}, wanted {expected}: {result.stderr!r}")
    print(f"{len(probes)} feature and illegal-encoding probes")


def check_wait_on_reservation(args, elf):
    words = encodings(32, ("wrs_nto", "wrs_sto"))
    asm = ["la s1,result", "la t1,reservation", "li t2,17"]
    cases = []
    for size in ("w", "d"):
        for name, word in words.items():
            asm += [f"lr.{size} zero,(t1)", f".word {word:#x}",
                    f"sc.{size} t0,t2,(t1)", "snez t0,t0", "sd t0,0(s1)", "addi s1,s1,8"]
            cases.append(f"{name} clears an lr.{size} reservation")
    asm += [f"addi s1,s1,-{8 * len(cases)}"]
    assemble(args.cc, elf, asm + dump_result(len(cases) * 8) +
             [".balign 8", "reservation: .space 8"])
    compare(args, elf, cases, 1, "max", "max")
    for emu, cpu in ((args.aemu, "max,-zawrs"), (args.qemu, "max,zawrs=off")):
        result = run(emu, elf, cpu)
        if result.returncode != -signal.SIGILL:
            raise SystemExit(f"{emu} -cpu {cpu}: WRS returned {result.returncode}")
    print("WRS.NTO and WRS.STO clear LR reservations and honor the Zawrs feature")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("aemu", type=Path)
    parser.add_argument("qemu", type=Path)
    parser.add_argument("--cc")
    parser.add_argument("--vector-sweep", action="store_true",
                        help="also compare OP-V encodings across SEWs, masks and register aliases")
    parser.add_argument("--shared-atomics", action="store_true",
                        help="also exercise host 128-bit atomics with concurrent emulator processes")
    args = parser.parse_args()
    args.aemu = args.aemu.resolve()
    args.qemu = args.qemu.resolve()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    words = encodings(32, (*UNARY, *BINARY, *VECTOR, *AMO, *CAS, *ORDERED, *BF16_SCALAR,
                          *BF16_VECTOR, *GHASH, *AES, *SM4, *SHA2, *SM3, *HALF_BINARY,
                          *HALF_FUSED, *HALF_UNARY, *VABD, "fli_h", "aes64ks1i", "sm4ed", "sm4ks"))
    with tcg.workspace() as tmp:
        elf = Path(tmp) / "guest"
        check_scalar(args, elf, words)
        check_vector(args, elf, words)
        check_atomic(args, elf, words)
        check_zama16b(args, elf)
        check_tagged_atomic_faults(args, elf)
        check_cas(args, elf, words)
        if args.shared_atomics:
            check_shared_cas(args, elf, words)
        check_wait_on_reservation(args, elf)
        check_half(args, elf, words)
        check_vector_half(args, elf)
        check_control_and_moves(args, elf)
        check_vector_input_widths(args, elf)
        check_bf16_scalar(args, elf, words)
        check_bf16_vector(args, elf, words)
        check_bf16_alt(args, elf)
        check_fp_inx(args, elf)
        check_crypto_groups(args, elf, words)
        check_hash_groups(args, elf, words)
        check_compressed(args, elf)
        check_abs_difference(args, elf, words)
        check_removed_vendor_extensions(args, elf)
        check_memory_alignment(args, elf)
        check_vector_length_policy(args, elf)
        check_gates(args, elf, words)
        check_hwprobe(args, elf)
        check_seed(args, elf)
        if args.vector_sweep:
            check_vector_sweep(args, elf)


if __name__ == "__main__":
    main()
