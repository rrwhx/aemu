#!/usr/bin/env python3
"""Compare the x86 AES, VAES and SHA instruction results against QEMU."""

import argparse
from pathlib import Path
import random
import sys
import resource
import signal

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg


def instructions():
    for suffix in ("enc", "enclast", "dec", "declast"):
        for source in ("xmm0", "xmm1", "[esi+32]"):
            yield f"aes{suffix} xmm0,{source}"
        for width in ("xmm", "ymm"):
            for state in (f"{width}0", f"{width}2"):
                for key in (f"{width}0", f"{width}1", "[esi+33]"):
                    yield f"vaes{suffix} {width}0,{state},{key}"
    for prefix in ("", "v"):
        memory = "[esi+33]" if prefix else "[esi+32]"
        for source in ("xmm0", "xmm1", memory):
            yield f"{prefix}aesimc xmm0,{source}"
            for immediate in (0, 1, 27, 128, 255):
                yield f"{prefix}aeskeygenassist xmm0,{source},{immediate}"
    for source in ("xmm0", "xmm1", "[esi+32]"):
        for control in (0, 1, 16, 17, 255):
            yield f"pclmulqdq xmm0,{source},{control}"
        for op in ("sha1nexte", "sha1msg1", "sha1msg2", "sha256msg1", "sha256msg2"):
            yield f"{op} xmm0,{source}"
        for phase in (0, 1, 2, 3, 0xff):
            yield f"sha1rnds4 xmm0,{source},{phase}"
        yield f"sha256rnds2 xmm0,{source},xmm0"
        yield f"sha256rnds2 xmm2,{source},xmm0\nvmovdqa ymm0,ymm2"


def assembly(ops):
    lines = [".intel_syntax noprefix", ".text", ".globl _start", "_start:"]
    rng = random.Random(0xAE5)
    count = 24
    for index in range(count):
        for op in ops:
            lines.extend((f"mov esi, OFFSET FLAT:input{index}",
                          "vmovdqa ymm0,[esi]", "vmovdqa ymm1,[esi+32]",
                          "vmovdqa ymm2,[esi+64]", "stc", op, "call emit"))
    lines.extend((
        "xor ebx,ebx",
        "#ifdef __x86_64__", "xor edi,edi", "mov eax,60", "syscall", "#else",
        "mov eax,1", "int 0x80", "#endif", "ud2",
        "emit:", "vmovdqa [result],ymm0", "setc byte ptr [result+32]",
        "#ifdef __x86_64__", "mov edi,1", "mov esi,OFFSET FLAT:result",
        "mov edx,33", "mov eax,1", "syscall", "#else", "mov ebx,1",
        "mov ecx,OFFSET FLAT:result", "mov edx,33", "mov eax,4", "int 0x80",
        "#endif", "ret", ".section .rodata", ".balign 32",
    ))
    for index in range(count):
        values = ",".join(hex(rng.getrandbits(64)) for _ in range(12))
        lines.append(f"input{index}: .quad {values}")
    lines.extend((".bss", ".balign 32", "result: .skip 33",
                  '.section .note.GNU-stack,"",@progbits'))
    return "\n".join(lines) + "\n", count


def single_instruction(op):
    return f""".globl _start
_start:
    {op}
#ifdef __x86_64__
    xor %edi,%edi
    mov $60,%eax
    syscall
#else
    xor %ebx,%ebx
    mov $1,%eax
    int $0x80
#endif
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("aemu_build", type=Path)
    parser.add_argument("qemu_build", type=Path)
    parser.add_argument("--cc")
    parser.add_argument("--native", action="store_true",
                        help="also use a host with AES, VAES, AVX and SHA")
    args = parser.parse_args()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    ops = list(instructions())
    source, inputs = assembly(ops)
    with tcg.workspace() as directory:
        guest = Path(directory) / "probe"
        for abi, qemu, aemu, baseline in tcg.x86_targets(args):
            tcg.assemble(abi, guest, source, cc=args.cc, cpp=True)

            def describe(index):
                vector, instr = divmod(index, len(ops))
                return f"{abi} {ops[instr]}, input {vector}"

            tcg.compare(guest, qemu, aemu, inputs * len(ops), 33, describe, qcpu="max", acpu="max")
            if args.native:
                tcg.compare(guest, qemu, None, inputs * len(ops), 33, describe, qcpu="max")
            for op, disabled in (("aesenc", "-aes,-vaes"), ("sha1msg1", "-sha-ni")):
                tcg.assemble(abi, guest, single_instruction(f"{op} %xmm0,%xmm0"), cc=args.cc, cpp=True)
                tcg.check_signal(aemu, guest, baseline, signal.SIGILL)
                tcg.check_signal(qemu, guest, f"max,{disabled}", signal.SIGILL)
            print(f"{abi}: {inputs * len(ops)} AES, VAES, PCLMULQDQ and SHA state comparisons passed")


if __name__ == "__main__":
    main()
