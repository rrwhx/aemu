#!/usr/bin/env python3
"""Compare the native vector interpreter against QEMU on identical guest ELFs.

Use the encoding.h from riscv-isa-sim to assemble the test words independently
of aemu's decoder. Compare complete register groups, FCSR/VCSR and memory.
"""
import argparse
from pathlib import Path
import random
import sys
import re
import signal
import subprocess

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg


# The extension differential suite uses explicit configuration and operands
# for these instructions. This suite runs the base vector profile plus Zvbb.
EXTENSION_PREFIXES = ("vabd", "vwabd", "vaes", "vclmul", "vghsh", "vgmul", "vsha2", "vsm3", "vsm4")


def opcode_name(name):
    # Decodetree uses a common operation for ordered and unordered indexed access.
    return re.sub(r"^v([ls])[ou]xei", r"v\1xei", name)


def load_encodings(path):
    definitions = dict(re.findall(
        r"^#define ((?:MATCH|MASK)_V\w+) (0x[\da-fA-F]+)", path.read_text(), re.M))
    return {key[6:].lower(): (int(value, 16), int(definitions["MASK_" + key[6:]], 16))
            for key, value in definitions.items() if key.startswith("MATCH_")}


def vector_cases(encodings):
    # The unprivileged V encoding space plus the Zvbb vector-crypto opcodes.
    zvbb = {"vandn", "vbrev", "vbrev8", "vclz", "vcpop", "vctz",
            "vrev8", "vrol", "vror", "vwsll"}
    for name, (match, mask) in sorted(encodings.items()):
        opcode = match & 127
        memory = opcode in (7, 39)
        if opcode == 0x77:
            if name.split("_")[0] not in zvbb:
                continue
        elif opcode != 0x57 and not memory:
            continue
        if "bf16" in name or name.startswith(("vset", *EXTENSION_PREFIXES)):
            continue
        if memory and "seg" in name:
            continue  # exercised by varying NF below
        # V includes FP32/FP64 operations. Zvfhmin additionally converts
        # float16 <-> float32. E8/E16 integer conversions can use wide FP.
        floating = (name.startswith("vf") and name != "vfirst_m") or name.startswith("vmf")
        sews = [32, 64] if floating else [8, 16, 32, 64]
        if name.startswith(("vw", "vn", "vfw", "vfn")):
            sews.remove(64)
        if name in ("vfwcvt_f_f_v", "vfncvt_f_f_w", "vfwcvt_f_xu_v", "vfwcvt_f_x_v",
                    "vfncvt_xu_f_w", "vfncvt_x_f_w", "vfncvt_rtz_xu_f_w", "vfncvt_rtz_x_f_w"):
            sews = [16, 32]
        if name.startswith(("vzext", "vsext")):
            div = int(name[-1])
            sews = [sew for sew in sews if sew // div >= 8]
        for sew in sews:
            for vm in (0, 1):
                if mask & (1 << 25) and vm != (match >> 25) & 1:
                    continue
                nf = 1 if mask & (7 << 29) or not memory else 2
                if memory:
                    eew = {0: 8, 5: 16, 6: 32, 7: 64}[(match >> 12) & 7]
                    lmul = 1 if sew == 64 else 2
                    if lmul * eew > 8 * sew or (nf * lmul * eew > 8 * sew and not (match >> 26) & 1):
                        continue
                immediate = name.endswith(("_vi", "_vim", "_wi", "_v_i"))
                rs1 = 31 if immediate and vm else 8
                dynamic = 24 << 7 | rs1 << 15 | 16 << 20 | vm << 25 | (nf - 1) << 29
                if name == "vror_vi" and vm:
                    dynamic |= 1 << 26
                word = match | (dynamic & ~mask)
                yield name, sew, vm, word, memory


def assembly(cases, group_bytes, policy, zero_avl=False):
    vlenb = group_bytes // 8
    arena_size = 4 * group_bytes
    record_header = group_bytes + 64
    lines = [".option norelax", ".option norvc", ".text", ".globl _start", "_start:",
             "li a0,4", "la a1,action", "li a2,0", "li a3,8", "li a7,134", "ecall", "bnez a0,fail"]
    for name, sew, vm, word, memory in cases:
        lmul = 1 if sew == 64 else 2
        avl = 5 if vlenb == 16 else (vlenb * 8 * lmul // sew) - 1
        if zero_avl:
            avl = 0
        # Across SEWs and masking modes, exercise all four fixed-point
        # rounding modes and all five legal floating-point rounding modes.
        fixed_rm = (sew.bit_length() + vm) % 4
        float_rm = (sew.bit_length() + vm) % 5
        lines += ["call setup", f"li s9,{avl}", f"vsetvli zero,s9,e{sew},m{lmul},{policy}",
                  f"csrwi vxrm,{fixed_rm}", f"csrwi frm,{float_rm}"]
        if memory:
            lines += ["la x8, arena", "li x16, 8"]
            if (word >> 26) & 1:
                # Indices up to 64 bits wide must point into the test arena.
                lines += ["la t0, indices", "vl8re8.v v16,(t0)"]
        lines += ["la s10,1f", "li s11,1", f"1: .word {word:#x}", "call report"]

    # The handler skips just the test word. s11 in ucontext records SIGILL.
    lines += ["li a0,0", "li a7,93", "ecall", "fail:", "li a0,1", "li a7,93", "ecall",
              "sigill:", "ld t0,176(a2)", "ld t1,384(a2)", "bne t0,t1,fail",
              "addi t0,t0,4", "sd t0,176(a2)", "sd zero,392(a2)", "ret", "setup:",
              "la t0, initial", "vl8re8.v v0,(t0)", f"addi t0,t0,{group_bytes}",
              "vl8re8.v v8,(t0)", f"addi t0,t0,{group_bytes}", "vl8re8.v v16,(t0)",
              f"addi t0,t0,{group_bytes}", "vl8re8.v v24,(t0)", "la t0, arena"]
    for _ in range(4):
        lines += ["vs8r.v v24,(t0)", f"addi t0,t0,{group_bytes}"]
    lines += ["li x8,3", "li x24,0x1020304", "li t0,0xffffffff3fa00000",
              "fmv.d.x f8,t0", "fmv.d.x f24,zero", "csrw fcsr,zero",
              "csrw vcsr,zero", "ret", "report:", "la t0, record",
              "vs8r.v v24,(t0)", f"addi t1,t0,{group_bytes}", "sd x24,0(t1)", "fsd f24,8(t1)",
              "csrr t2,vcsr", "sd t2,16(t1)", "csrr t2,fcsr", "sd t2,24(t1)",
              "csrr t2,vl", "sd t2,32(t1)", "csrr t2,vstart", "sd t2,40(t1)",
              "sd s11,48(t1)", "li a0,1", "mv a1,t0", f"li a2,{record_header + arena_size}",
              "li a7,64", "ecall", "ret", ".section .rodata", ".balign 16",
              "action: .dword sigill,4,0", ".balign 16", "initial:"]
    rng = random.Random(0x1234567)
    lines += [".byte " + ",".join(str(rng.randrange(256)) for _ in range(16))
              for _ in range(arena_size // 16)]
    # For all index EEWs including 64-bit, the value fits in the arena.
    lines += ["indices:", f".rept {vlenb}", ".dword 9", ".endr",
              ".bss", ".balign 16", "record:", f".space {record_header}", "arena:", f".space {arena_size}"]
    return "\n".join(lines) + "\n"


def illegal_cases(compiler, emulators, directory):
    # Exercise the illegal-instruction path as well as successful results.
    cases = [
        "vsetivli zero,2,e32,m2,tu,mu\nvadd.vv v1,v8,v16",   # misaligned destination
        "vsetivli zero,2,e64,m8,tu,mu\nvwaddu.vv v24,v8,v16", # EMUL exceeds 8
        "vsetivli zero,2,e32,m1,tu,mu\ncsrwi vstart,1\nvredsum.vs v24,v8,v16",
        "li t0,-1\nvsetvl zero,zero,t0\nvadd.vv v24,v8,v16", # VILL
        ".half 0",                                           # unallocated compressed word
    ]
    for case in cases:
        executable = directory / "illegal"
        code = f".text\n.globl _start\n_start:\n{case}\nli a0,0\nli a7,93\necall\n"
        tcg.assemble("riscv64", executable, code, cc=compiler, flags=["-march=rv64gcv", "-mabi=lp64d"])
        for emu in emulators:
            proc = subprocess.run([*emu, executable], cwd=directory, timeout=5,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            if proc.returncode != -signal.SIGILL:
                raise AssertionError(f"{emu[0]} returned {proc.returncode} for {case}")


def compare_results(ref, got, cases, required, group_bytes, policy):
    record_size = 5 * group_bytes + 64
    failures = []
    decoded = set()
    successful = 0
    for i, case in enumerate(cases):
        start = i * record_size
        expected = ref[start:start + record_size]
        actual = got[start:start + record_size]
        if expected != actual:
            byte = next(j for j in range(record_size) if expected[j] != actual[j])
            failures.append((case[:3], byte, expected[byte], actual[byte]))
        if expected[group_bytes + 48]:
            decoded.add(opcode_name(case[0]))
            successful += 1
    if failures:
        raise AssertionError(f"VLEN={group_bytes} {policy}: {len(failures)} failed cases: {failures[:30]}")
    if required - decoded:
        raise AssertionError(f"No successful QEMU cases for {sorted(required - decoded)}")
    print(f"VLEN={group_bytes} {policy}: {successful} configurations matched across {len(decoded)} operations, "
          f"{len(cases) - successful} SIGILL results matched")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("emulator", type=Path)
    parser.add_argument("encoding", type=Path, help="riscv-isa-sim/riscv/encoding.h")
    parser.add_argument("--qemu", default="qemu-riscv64")
    parser.add_argument("--cc")
    parser.add_argument("--agnostic", action="store_true", help="compare the optional all-ones policies")
    args = parser.parse_args()
    cases = list(vector_cases(load_encodings(args.encoding)))
    table = Path(__file__).resolve().parents[3] / "target/riscv/interp/vector-table.c.inc"
    required = set(re.findall(r"^VECTOR(?:_FP)?\((\w+),", table.read_text(), re.M))
    required = {name for name in required if not name.startswith(EXTENSION_PREFIXES)}
    required -= {"vsetvli", "vsetivli", "vsetvl"}  # Checked by vector-state.S.
    missing = required - {opcode_name(c[0]) for c in cases}
    if missing:
        raise ValueError(f"Spike encoding.h lacks coverage for {sorted(missing)}")
    with tcg.workspace() as tmp:
        src = Path(tmp)
        state = src / "vector-state"
        tcg.assemble("riscv64", state, Path(__file__).with_name("vector-state.S").read_text(),
                     cc=args.cc, cpp=True, flags=["-march=rv64gcv", "-mabi=lp64d"])
        fault = src / "vector-fault"
        subprocess.run([*tcg.compiler("riscv64", args.cc), "-march=rv64gcv", "-mno-relax", "-O1", "-ffreestanding",
                        "-fno-pie", "-fno-stack-protector", "-nostdlib", "-static", "-no-pie",
                        "-o", fault, Path(__file__).with_name("vector-fault.c")], check=True)
        binary = src / "test"
        for vlen in (128, 256, 512, 1024):
            # Eight registers occupy VLEN bytes.
            record_size = 5 * vlen + 64
            cpu = f"rva23u64,vlen={vlen}"
            native = [args.emulator.resolve(), "-cpu", cpu]
            reference = [args.qemu, "-cpu", cpu]
            for emulator in (reference, native):
                subprocess.run([*emulator, state], check=True, timeout=30)
                subprocess.run([*emulator, fault], check=True, timeout=30)
            illegal_cases(args.cc, (native, reference), src)
            settings = [("tu,mu", False), ("tu,mu", True)]
            if args.agnostic:
                cpu += ",rvv_ta_all_1s=on,rvv_ma_all_1s=on"
                native[-1] = reference[-1] = cpu
                settings = [("tu,mu", False), ("tu,ma", False), ("ta,mu", False),
                            ("ta,ma", False), ("ta,ma", True)]
            for policy, zero_avl in settings:
                tcg.assemble("riscv64", binary, assembly(cases, vlen, policy, zero_avl),
                             cc=args.cc, flags=["-march=rv64gcv", "-mabi=lp64d"])
                ref, got = tcg.records(binary, args.qemu, args.emulator, len(cases), record_size,
                                       qcpu=cpu, acpu=cpu)
                label = f"{policy} VL=0" if zero_avl else policy
                compare_results(ref, got, cases, required, vlen, label)


if __name__ == "__main__":
    main()
