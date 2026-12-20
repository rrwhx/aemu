#!/usr/bin/env python3
"""Compare LA664 scalar/FP/vector memory, atomics and bounds with reference QEMU."""

import argparse
from dataclasses import dataclass
import os
from pathlib import Path
import sys
import re
import resource
import signal
import struct
import subprocess

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg


@dataclass
class Case:
    name: str
    code: list
    vector_bytes: int = 32
    fault: int = 0


def decode_rows(path):
    rows = {}
    for line in path.read_text().splitlines():
        m = re.fullmatch(r"(\w+)\s+([01. -]+)\s+(@\w+)", line.strip())
        if not m:
            continue
        name, pat, fmt = m.groups()
        if (name.startswith(("ld", "st", "fld", "fst", "ll_", "llacq_", "sc_",
                             "screl_", "am", "asrt", "preld", "vld", "vst", "xvld", "xvst"))
                or name in ("dbar", "ibar")) and name not in (
                    "vldi", "xvldi", "lddir", "ldpte"):
            rows[name] = int("".join(pat.split()).replace(".", "0").replace("-", "0"), 2), fmt
    return rows


def cases(rows):
    def word(name, rd=4, rj=5, high=6):
        fixed, _ = rows[name]
        return f".word 0x{fixed | rd | rj << 5 | high << 10:08x}"

    for name, (_, fmt) in rows.items():
        if name in ("dbar", "ibar"):
            for hint in (0, 15, 16, 31, 0x700):
                yield Case(name, [f".word {rows[name][0] | hint}"])
            continue
        if name.startswith(("ll", "sc", "am")):
            suffix = name.rsplit("_", 1)[1].rstrip("u")
            size = {"b": 1, "h": 2, "w": 4, "d": 8, "q": 16}[suffix]
            if name.startswith("am"):
                for rd, rk in ((4, 6), (0, 6), (4, 5), (4, 0)):
                    yield Case(name, [word(name, rd=rd, high=rk)])
                if name.startswith("amcas"):
                    load = {1: "ld.b", 2: "ld.h", 4: "ld.w", 8: "ld.d"}[size]
                    yield Case(name, [f"{load} $r4,$r5,0", word(name)])
                    for rd in (5, 6):
                        yield Case(name, [word(name, rd=rd)])
                else:
                    yield Case(name, [word(name, rd=5)], fault=signal.SIGILL)
            elif name.startswith("sc"):
                ll = "ll_d" if suffix == "q" else f"ll_{suffix}"
                op = word(name, high=6 if suffix == "q" else 0)
                reserve = word(ll, rd=8, high=0)
                yield Case(name, [reserve, op])
                yield Case(name, [reserve, "addi.d $r5,$r5,16", op])
                yield Case(name, [reserve, "st.b $r4,$r5,0", op])
                for rd in (0, 5, 6):
                    yield Case(name, [reserve, word(name, rd=rd, high=6 if suffix == "q" else 0)])
                if suffix == "q":
                    yield Case(name, [reserve, "ld.d $r8,$r5,8", "st.b $r4,$r5,8", op])
            else:
                yield Case(name, [word(name, high=0)])
                yield Case(name, [word(name, rd=5, high=0)])
                if fmt == "@rr_i14s2":
                    yield Case(name, ["addi.d $r5,$r5,8", word(name, high=0x3ffe)])
            if size > 1 and not name.startswith("sc"):
                yield Case(name, ["addi.d $r5,$r5,-1",
                                  word(name, high=6 if name.startswith("am") else 0)],
                           fault=signal.SIGBUS)
            continue
        if name.startswith("asrt"):
            gt = name == "asrtgt_d"
            op = word(name, rd=0, high=6)
            yield Case(name, ["li.d $r5,-1", f"li.d $r6,{-2 if gt else 0}", op])
            yield Case(name, ["li.d $r5,-1", f"li.d $r6,{0 if gt else -2}", op],
                       fault=signal.SIGSYS)
            continue
        bounded = "gt_" in name or "le_" in name
        indexed = "x_" in name or name.endswith("ldx") or name.endswith("stx")
        fp = name.startswith("f")
        vec = name.startswith(("v", "xv"))
        read = "ld" in name and not name.startswith("preld")
        defined = (8 if fp else 16 if name.startswith("v") else 32) if read else 32
        if bounded:
            gt = "gt_" in name
            setup = f"addi.d $r6,$r5,{-1 if gt else 0}"
            for adj in (0, -1):
                yield Case(name, [f"addi.d $r5,$r5,{adj}", setup, word(name)], defined)
            if not gt:
                yield Case(name, ["li.d $r6,-1", word(name)], defined)
            yield Case(name, [f"addi.d $r6,$r5,{0 if gt else -1}", word(name)],
                       fault=signal.SIGSYS)
            continue
        if indexed:
            for off in (-1, 0, 3):
                for rd in ((4,) if fp or vec or name == "preldx" else (0, 4, 5, 6)):
                    yield Case(name, [f"li.d $r6,{off}", word(name, rd=rd)], defined)
            continue
        # Immediate field sizes and their architectural scaling are taken from
        # the reference formats. Drive both the most negative and positive
        # offsets into the mapped window by biasing the base, plus an unaligned
        # case straddling a page boundary.
        if fmt == "@rr_i14s2":
            width, shift = 14, 2
        elif "stelm" in name or "ldrepl" in name:
            shift = "bhwd".index(name[-1])
            width = 8 if "stelm" in name else 12 - shift
        else:
            width, shift = 12, 0
        slots = (32 if name.startswith("xv") else 16) >> shift if "stelm" in name else 1
        imm_values = [(0, 0), (-1, -1), (-(1 << (width - 1)), 0), ((1 << (width - 1)) - 1, 0)]
        for imm, adj in imm_values:
            for lane in {0, slots - 1}:
                high = ((imm & ((1 << width) - 1)) | (lane << 8))
                prefix = [f"li.d $r7,{adj - (imm << shift)}", "add.d $r5,$r5,$r7"]
                yield Case(name, prefix + [word(name, high=high)], defined)
            if not fp and not vec and name != "preld" and imm == 0:
                yield Case(name, [word(name, rd=5, high=0)])
                yield Case(name, [word(name, rd=0, high=0)])

    # Cross from a readable/writable page into PROT_NONE. A scalarized vector
    # operation must fault even when only its final byte is inaccessible.
    for name, size in (("ld_d", 8), ("st_d", 8), ("fld_d", 8), ("fst_d", 8),
                       ("vld", 16), ("vst", 16), ("xvld", 32), ("xvst", 32)):
        yield Case(name, ["la.local $a0,guard_edge", "li.d $a1,65536",
                          "move $a2,$zero", "li.w $a7,226", "syscall 0",
                          "la.local $r5,guard_edge", f"addi.d $r5,$r5,{1 - size}",
                          word(name, high=0)], fault=signal.SIGSEGV)


def assembly(normal, faults):
    asm = ["""
.text
.global _start
_start:
    la.local $s0,table
    la.local $s1,end_table
    la.local $s2,source
    la.local $s3,scratch
    la.local $s4,result
    ld.d $t0,$sp,0
    li.w $t1,1
    beq $t0,$t1,loop
    ld.d $t0,$sp,16
    li.w $t2,10
    move $t3,$zero
1:  ld.bu $t1,$t0,0
    beqz $t1,2f
    addi.w $t1,$t1,-48
    mul.w $t3,$t3,$t2
    add.w $t3,$t3,$t1
    addi.d $t0,$t0,1
    b 1b
2:  alsl.d $s0,$t3,$s1,3
    addi.d $s1,$s0,8
loop:
"""]
    for n in range(0, 128, 32):
        asm += [f"xvld $xr0,$s2,{n}", f"xvst $xr0,$s3,{n}"]
    asm += ["xvld $xr4,$s2,32", "ld.d $r4,$s2,0", "addi.d $r5,$s3,64",
            "ld.d $r6,$s2,8", "ld.d $t0,$s0,0", "jirl $ra,$t0,0",
            "st.d $r4,$s4,0", "st.d $r5,$s4,8", "st.d $r6,$s4,16",
            "xvst $xr4,$s4,32"]
    for n in range(0, 128, 32):
        asm += [f"xvld $xr0,$s3,{n}", f"xvst $xr0,$s4,{64+n}"]
    asm += ["li.w $a0,1", "move $a1,$s4", "li.w $a2,192", "li.w $a7,64", "syscall 0",
            "addi.d $s0,$s0,8", "bne $s0,$s1,loop", "move $a0,$zero", "li.w $a7,93",
            "syscall 0"]
    for n, case in enumerate(normal + faults):
        asm += [f"op{n}:", *case.code, "jr $ra"]
    asm += [".data", ".balign 32", "source:",
            ".byte " + ",".join(str((197 * n + 131) % 256) for n in range(128)),
            ".balign 8", "table:"]
    asm += [f".dword op{n}" for n in range(len(normal))]
    asm += ["end_table:"] + [f".dword op{len(normal) + n}" for n in range(len(faults))]
    asm += [".bss", ".balign 65536", ".space 65472", "scratch: .space 128",
            ".balign 32", "result: .space 192", ".balign 65536", ".space 65536",
            "guard_edge: .space 65536"]
    return "\n".join(asm) + "\n"


def check_shared_atomics(args, elf):
    rounds = 250_000
    fd = os.memfd_create("loongarch-atomics")
    try:
        os.ftruncate(fd, 4096)
        source = f"""
.text
.global _start
_start:
    ld.d $s2,$sp,16
    ld.bu $s2,$s2,0
    ld.d $s3,$sp,24
    ld.bu $s3,$s3,0
    andi $s3,$s3,1
    move $a0,$zero
    li.d $a1,4096
    li.w $a2,3
    li.w $a3,1
    li.d $a4,{fd}
    move $a5,$zero
    li.w $a7,222
    syscall 0
    bltz $a0,fail
    move $s0,$a0
    li.d $s1,{rounds}

    /* Both processes map the page before either starts updating it. */
    addi.d $t0,$s0,32
    add.d $t1,$t0,$s3
    li.w $t2,1
    st.b $t2,$t1,0
    dbar 0
    xori $t1,$s3,1
    add.d $t1,$t0,$t1
1:  ld.b $t0,$t1,0
    beqz $t0,1b
    dbar 0

    li.w $t0,'a'
    beq $s2,$t0,add_loop
    li.w $t0,'c'
    beq $s2,$t0,cas_loop
    li.w $t0,'s'
    beq $s2,$t0,sc_loop
    b pair_loop

add_loop:
    li.w $t0,1
1:  amadd_db.d $zero,$t0,$s0
    addi.d $s1,$s1,-1
    bnez $s1,1b
    b done

cas_loop:
1:  ld.d $t0,$s0,0
    move $t1,$t0
    addi.d $t2,$t0,1
    amcas_db.d $t1,$t2,$s0
    bne $t0,$t1,1b
    addi.d $s1,$s1,-1
    bnez $s1,1b
    b done

sc_loop:
1:  llacq.d $t0,$s0
    addi.d $t0,$t0,1
    screl.d $t0,$s0
    beqz $t0,1b
    addi.d $s1,$s1,-1
    bnez $s1,1b
    b done

pair_loop:
1:  ll.d $t0,$s0,0
    ld.d $t1,$s0,8
    addi.d $t0,$t0,1
    addi.d $t1,$t1,1
    sc.q $t0,$t1,$s0
    beqz $t0,1b
    addi.d $s1,$s1,-1
    bnez $s1,1b
done:
    move $a0,$zero
    b exit
fail:
    li.w $a0,1
exit:
    li.w $a7,93
    syscall 0
"""
        tcg.assemble("loongarch64", elf, source, cc=args.cc,
                     flags=["-march=la664", "-Wl,-e,_start"])
        for emu in (args.qemu, args.aemu):
            for name, mode in (("AMADD_DB.D", "a"), ("AMCAS_DB.D", "c"),
                               ("LLACQ.D/SCREL.D", "s"), ("LL.D/SC.Q", "q")):
                os.pwrite(fd, bytes(4096), 0)
                guests = []
                try:
                    for worker in ("0", "1"):
                        guests.append(subprocess.Popen([emu.resolve(), "-cpu", "la664", elf,
                                                        mode, worker], pass_fds=(fd,)))
                    statuses = [guest.wait(timeout=20) for guest in guests]
                    counters = struct.unpack("<QQ", os.pread(fd, 16, 0))
                    expected = (2 * rounds, 2 * rounds if mode == "q" else 0)
                    if any(statuses) or counters != expected:
                        raise SystemExit(f"{emu}: {name} updated {counters}, expected {expected}, "
                                         f"statuses {statuses}")
                finally:
                    for guest in guests:
                        if guest.poll() is None:
                            guest.kill()
                        guest.wait()
    finally:
        os.close(fd)
    print(f"Four LoongArch atomic loops completed {2 * rounds} shared updates each")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("qemu_src", type=Path)
    p.add_argument("qemu", type=Path)
    p.add_argument("aemu", type=Path)
    p.add_argument("--cc")
    p.add_argument("--shared-atomics", action="store_true",
                   help="also exercise host atomics with concurrent emulator processes")
    args = p.parse_args()
    rows = decode_rows(args.qemu_src / "target/loongarch/insns.decode")
    normal, faults = [], []
    for case in cases(rows):
        (faults if case.fault else normal).append(case)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    with tcg.workspace() as tmp:
        elf = Path(tmp) / "guest"
        tcg.assemble("loongarch64", elf, assembly(normal, faults), cc=args.cc,
                     flags=["-march=la664", "-Wl,-e,_start"])
        def defined_bytes(index, record):
            return record[:32 + normal[index].vector_bytes] + record[64:]

        tcg.compare(elf, args.qemu, args.aemu, len(normal), 192, normal.__getitem__,
                    normalize=defined_bytes, qcpu="la664", acpu="la664")
        for emu in (args.qemu, args.aemu):
            for n, case in enumerate(faults):
                tcg.check_signal(emu, elf, "la664", case.fault, [str(n)])
        if args.shared_atomics:
            check_shared_atomics(args, Path(tmp) / "shared-atomics")
    print(f"{len(rows)} memory/atomic/barrier/bounds decode rows, {len(normal)} "
          f"register/memory results and {len(faults)} fault cases matched")


if __name__ == "__main__":
    main()
