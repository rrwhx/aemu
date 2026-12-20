#!/usr/bin/env python3
"""Compare AMD 3DNow! instructions with QEMU in both x86 Linux-user ABIs."""

import argparse
from pathlib import Path
import random
import sys
import resource
import signal

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg


OPS = {
    0x0c: "pi2fw", 0x0d: "pi2fd", 0x1c: "pf2iw", 0x1d: "pf2id",
    0x8a: "pfnacc", 0x8e: "pfpnacc", 0x90: "pfcmpge", 0x94: "pfmin",
    0x96: "pfrcp", 0x97: "pfrsqrt", 0x9a: "pfsub", 0x9e: "pfadd",
    0xa0: "pfcmpgt", 0xa4: "pfmax", 0xa6: "pfrcpit1", 0xa7: "pfrsqit1",
    0xaa: "pfsubr", 0xae: "pfacc", 0xb0: "pfcmpeq", 0xb4: "pfmul",
    0xb6: "pfrcpit2", 0xb7: "pmulhrw", 0xbb: "pswapd", 0xbf: "pavgusb",
}
RECORD_BYTES = 16


def inputs():
    special = [
        (0x3f80000000000000, 0x80000000be800000),   # signed zero and negative finite
        (0xbf80000040800000, 0x40400000c0400000),   # distinct positive and negative lanes
        (0x7f7fffff00800000, 0x0000000180000001),   # largest finite and denormals
        (0x800000017f800000, 0x7f800001ffc00012),   # infinity and NaN payloads
        (0xff8000007fc00001, 0xffc100007f800111),
        (0x46ffff0046fffe00, 0x47800000c7800000),   # signed 16-bit conversion limits
        (0x4effffffcf000000, 0x4f000000cf000001),   # signed 32-bit conversion limits
        (0x80007fff80ff0001, 0x80ffff000001ff80),   # packed integer extrema
    ]
    rng = random.Random(0x3D)
    return special + [(rng.getrandbits(64), rng.getrandbits(64)) for _ in range(16)]


def assembly(cases, operands):
    text = [".intel_syntax noprefix", ".text", ".global _start", "_start:",
            "#ifdef __x86_64__", "cmp qword ptr [rsp],2", "#else",
            "cmp dword ptr [esp],2", "#endif", "je illegal_test",
            "xor eax,eax", ".byte 0x0f,0x0d,0x00", ".byte 0x0f,0x0d,0x08"]
    for op, pair, kind in cases:
        source = "mm2" if kind == "alias" else "mm3" if kind == "reg" else "qword ptr [esi+8]"
        text.extend((f"mov esi, OFFSET FLAT:operand{pair}", "call init",
                     f"{OPS[op]} mm2, {source}", "call emit"))
    text.extend((
        "xor ebx,ebx", "jmp exit", "illegal_test:",
        ".byte 0x0f, 0x0f, 0xd3, 0xff", "mov ebx,1", "exit:",
        "#ifdef __x86_64__", "mov edi,ebx", "mov eax,60", "syscall", "#else",
        "mov eax,1", "int 0x80", "#endif", "ud2", "init:",
        "fninit", "movq mm2,[esi]", "movq mm3,[esi+8]", "emms", "fld1", "ldmxcsr [mxcsr]", "ret",
        "emit:", "fxsave [state]", "movq [record],mm2", "mov ax,[state+2]",
        "and ax,0x3800", "mov [record+8],ax", "mov al,[state+4]", "mov [record+10],al",
        "femms", "fxsave [state]", "mov al,[state+4]", "mov [record+11],al", "stmxcsr [record+12]",
        "#ifdef __x86_64__", "mov edi,1", "mov esi,OFFSET FLAT:record", f"mov edx,{RECORD_BYTES}",
        "mov eax,1", "syscall", "#else", "mov ebx,1", "mov ecx,OFFSET FLAT:record",
        f"mov edx,{RECORD_BYTES}", "mov eax,4", "int 0x80", "#endif", "ret",
        ".section .rodata", ".balign 16", "mxcsr: .long 0xbfc0", ".balign 16",
    ))
    text.extend(f"operand{i}: .quad {a:#x},{b:#x}" for i, (a, b) in enumerate(operands))
    text.extend((".bss", ".balign 64", "state: .skip 512", f"record: .skip {RECORD_BYTES}",
                 '.section .note.GNU-stack,"",@progbits'))
    return "\n".join(text) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("aemu_build", type=Path)
    parser.add_argument("qemu_build", type=Path)
    parser.add_argument("--cc")
    args = parser.parse_args()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    operands = inputs()
    cases = [(op, pair, kind) for op in OPS for pair in range(len(operands))
             for kind in ("reg", "mem", "alias")]

    with tcg.workspace() as directory:
        guest = Path(directory) / "probe"
        for abi, qemu, aemu, _ in tcg.x86_targets(args):
            tcg.assemble(abi, guest, assembly(cases, operands), cc=args.cc, cpp=True)

            def describe(index):
                op, pair, kind = cases[index]
                x, y = operands[pair]
                return f"{abi} {OPS[op]} {kind} {x:#018x} {y:#018x}"

            tcg.compare(guest, qemu, aemu, len(cases), RECORD_BYTES, describe, qcpu="max", acpu="max")
            for exe in (qemu, aemu):
                tcg.check_signal(exe, guest, "max", signal.SIGILL, ["reserved"])
            print(f"{abi}: {len(cases)} 3DNow! state comparisons passed")


if __name__ == "__main__":
    main()
