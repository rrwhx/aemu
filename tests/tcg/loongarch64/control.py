#!/usr/bin/env python3
"""Compare Linux U-mode branches, CPUCFG, traps and LA464/LA664 feature gates."""
import argparse
from pathlib import Path
import sys
import re
import resource
import signal
import struct

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg


def probe_rows(decode, exhaustive):
    privileged = False
    rows, core = {}, []
    for line in decode.splitlines():
        if line == "# Core instructions":
            privileged = True
        if line == "# LSX Fields":
            privileged = False
        m = re.fullmatch(r"(\w+)\s+([01. -]+)\s+@\w+", line.strip())
        if m:
            name, bits = m.groups()
            word = int("".join(bits.split()).replace(".", "0").replace("-", "0"), 2)
            rows[name] = word
            if privileged:
                # Distinguish CSRXCHG from the CSRRD/CSRWR aliases.
                core.append((name, word | (5 << 5 if name == "csrxchg" else 0),
                             signal.SIGILL, signal.SIGILL))
    for name in ("bstrins_w", "bstrins_d", "bstrpick_w", "bstrpick_d"):
        # ls = 1 > ms = 0, even when the destination is the zero register.
        core.append((name, rows[name] | 1 << 10, signal.SIGILL, signal.SIGILL))
    for name in ("vldi", "xvldi"):
        for mode in (13, 14, 15):
            for val in range(256) if exhaustive else (0, 1, 127, 128, 255):
                imm = 0x1000 | mode << 8 | val
                core.append((f"{name} {imm:#x}", rows[name] | imm << 5, signal.SIGILL, signal.SIGILL))
    for imm, sig in ((0, signal.SIGTRAP), (6, signal.SIGFPE), (7, signal.SIGFPE),
                     (0x7fff, signal.SIGTRAP)):
        core.append((f"break {imm}", rows["break"] | imm, sig, sig))
    for name, base in rows.items():
        bh = re.fullmatch(r"am(swap|add)(_db)?_[bh]", name)
        if (bh or name.startswith(("amcas_", "llacq_", "screl_"))
                or "frecipe_" in name or "frsqrte_" in name):
            indexed = name.startswith("am")
            word = base | 4 | (5 << 5) | ((6 << 10) if indexed else 0)
            core.append((name, word, signal.SIGILL, 0))
    return core, rows["sc_q"] | 4 | 5 << 5 | 6 << 10


def main_code(probes):
    asm = ["""
.text
.globl _start
_start:
    la.local $s0,result
    move $s1,$s0
    ld.d $t0,$sp,0
    li.w $t1,1
    beq $t0,$t1,normal
    ld.d $t0,$sp,16
    move $t2,$zero
    li.w $t3,10
1:  ld.bu $t1,$t0,0
    beqz $t1,2f
    addi.w $t1,$t1,-48
    mul.w $t2,$t2,$t3
    add.w $t2,$t2,$t1
    addi.d $t0,$t0,1
    b 1b
2:  la.local $t0,probes
    alsl.d $t0,$t2,$t0,3
    addi.d $r5,$s0,32
    li.w $t1,1
    st.d $t1,$r5,8
    ll.d $r4,$r5,0
    li.w $r6,42
    jirl $ra,$t0,0
    b check_scq
normal:
"""]
    for n, op in enumerate(("beq", "bne", "blt", "bltu", "bge", "bgeu",
                            "beqz", "bnez", "bceqz", "bcnez")):
        for k, (lhs, rhs) in enumerate(((0, 0), (-1, 0), (1, 0), (0, -1),
                                        (-(1 << 63), (1 << 63) - 1))):
            args = "$r5,$r6" if n < 6 else "$r5" if n < 8 else "$fcc7"
            asm += [f"li.d $r5,{lhs}", f"li.d $r6,{rhs}", "movgr2cf $fcc7,$r5",
                    "li.w $r4,1", f"{op} {args},taken{n}_{k}",
                    "move $r4,$zero", f"taken{n}_{k}:", "st.b $r4,$s0,0",
                    "addi.d $s0,$s0,1"]
    asm += ["""
    li.w $r4,3
3:  addi.w $r4,$r4,-1
    bnez $r4,3b
    bl check_bl
returned:
    la.local $r5,aliased_target
    addi.d $r5,$r5,4
    jirl $r5,$r5,-4
link:
    b fail
aliased_target:
    la.local $t0,link
    bne $r5,$t0,fail
    b counters
check_bl:
    la.local $t0,returned
    bne $ra,$t0,fail
    jr $ra
counters:
    rdtime.d $t0,$t7
    rdtimel.w $t1,$t2
    bne $t2,$t7,fail
    addi.w $t3,$t1,0
    bne $t3,$t1,fail
    rdtimeh.w $t3,$t2
    bne $t2,$t7,fail
    addi.w $t4,$t3,0
    bne $t4,$t3,fail
    rdtime.d $t4,$t2
    bne $t2,$t7,fail
    bltu $t4,$t0,fail
    sub.d $t5,$t1,$t0
    bstrpick.d $t5,$t5,31,0
    sub.d $t6,$t4,$t0
    bltu $t6,$t5,fail
    bstrpick.d $t3,$t3,31,0
    srli.d $t0,$t0,32
    srli.d $t4,$t4,32
    bltu $t3,$t0,fail
    bltu $t4,$t3,fail
    rdtime.d $t0,$t0
    bne $t0,$t7,fail
    li.w $a7,172
    syscall 1234
    bge $zero,$a0,fail
    li.w $a7,4095
    syscall 0
    li.w $t0,-38
    bne $t0,$a0,fail
    addi.d $s0,$s1,56
    move $t0,$zero
4:  move $t1,$t0
    cpucfg $t1,$t1
    st.d $t1,$s0,0
    addi.d $s0,$s0,8
    addi.d $t0,$t0,1
    li.w $t1,32
    bltu $t0,$t1,4b
    li.d $r4,-1
    cpucfg $r4,$r4
    bnez $r4,fail
    li.w $a0,1
    move $a1,$s1
    sub.d $a2,$s0,$s1
    li.w $a7,64
    syscall 0
exit:
    move $a0,$zero
    b 5f
fail:
    li.w $a0,1
5:  li.w $a7,93
    syscall 0
probes:
"""]
    for _, word, _, _ in probes:
        asm += [f".word {word:#010x}", "jr $ra"]
    asm += ["check_scq:", f"li.w $t0,{len(probes) - 1}", "bne $t2,$t0,exit",
            "li.w $t0,2", "cpucfg $t0,$t0", "bstrpick.d $t0,$t0,30,30",
            "bne $r4,$t0,fail", "b exit"]
    asm += [".bss", ".balign 64", "result: .space 512"]
    return "\n".join(asm) + "\n"


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("qemu_src", type=Path)
    p.add_argument("qemu", type=Path)
    p.add_argument("aemu", type=Path)
    p.add_argument("--cc")
    p.add_argument("--exhaustive-vldi", action="store_true",
                   help="test every payload for both VLDI reserved-mode fields")
    args = p.parse_args()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    decode = (args.qemu_src / "target/loongarch/insns.decode").read_text()
    probes, scq = probe_rows(decode, args.exhaustive_vldi)
    # The encoding executes on both models. A 128-bit reservation after LL.D
    # succeeds on LA664. LA464 did not reserve the nonzero upper doubleword.
    probes.append(("sc_q", scq, 0, 0))
    with tcg.workspace() as tmp:
        elf = Path(tmp) / "guest"
        tcg.assemble("loongarch64", elf, main_code(probes), cc=args.cc,
                     flags=["-march=la664", "-Wl,-e,_start"])
        for model in ("la464", "la664"):
            outputs = tcg.records(elf, args.qemu, args.aemu, 1, 312, qcpu=model, acpu=model, timeout=10)
            for emulator in (args.qemu, args.aemu):
                for n, (name, _, old, new) in enumerate(probes):
                    want = old if model == "la464" else new
                    r = tcg.run(emulator, elf, model, [str(n)], timeout=10)
                    if r.returncode != -want:
                        raise SystemExit(f"{model} {emulator} {name} returned {r.returncode}, expected {-want}")
            ref, actual = outputs
            if ref[:56] != actual[:56]:
                raise SystemExit(f"{model}: branch predicate results differ")
            ref_cfg = struct.unpack("<32Q", ref[56:])
            cfg = struct.unpack("<32Q", actual[56:])
            # QEMU 11.2-rc4 inherits the LA464 PRID for its LA664 model.
            prid = 0x0014d000 if model == "la664" else 0x0014c010
            if cfg[0] != prid or ref_cfg[0] not in (prid, 0x0014c010):
                raise SystemExit(f"{model}: unexpected PRID reference={ref_cfg[0]:#x}, aemu={cfg[0]:#x}")
            for n, (x, y) in enumerate(zip(ref_cfg[1:], cfg[1:]), 1):
                if x != y:
                    raise SystemExit(f"{model}: CPUCFG[{n}] reference={x:#x}, aemu={y:#x}")
            print(f"{model}: branches, links, timer, syscalls, 32 CPUCFG words and "
                  f"{len(probes)} privilege/feature probes passed")


if __name__ == "__main__":
    main()
