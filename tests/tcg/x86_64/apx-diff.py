#!/usr/bin/env python3
"""Compare x86-64 APX and atomic memory instructions with QEMU."""

import argparse
from pathlib import Path
import sys
import resource
import signal
import subprocess

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg


CF, PF, AF, ZF, SF, OF = (1, 4, 16, 64, 128, 2048)
CC = CF | PF | AF | ZF | SF | OF
RECORD_SIZE = 200
UPDATES = 50000
CONDITIONS = ("o", "no", "b", "nb", "z", "nz", "be", "nbe",
              "s", "ns", "p", "np", "l", "nl", "le", "nle")


def cases():
    yield from (
        ("mov r31, r16", CC),
        ("mov sil, 0x2a\nmov r16b, sil", CC),
        ("mov r31b, r23b\nmovzx r21d, r31b\nmovsx r22, r31w", CC),
        ("bswap r22\nbswap r17d", CC),
        ("imul r20, r19, -11", CF | OF),
        ("xadd r16d, r31d", CC),
        ("btc r23, r16\nbts r20w, 7", CF),
        ("cmovb r22, r17\nsetb r23b", CC),
        ("lea r20, [rip+data]\nmov r28, 3\nmov r31, [r20+r28*4+4]", CC),
        ("lea r21, [rip+data]\nmov r20, 7\nmov [r21+r20*8-8], r31", CC),
        ("lea r22d, [r16d+r31d*2+0xa0]", CC),
        ("mov r17, [rip+data+8]", CC),
        ("push r31\npop r20", CC),
        ("push r16w\npop r20w", CC),
        ("push2 r18, r19\npop2 r21, r20", CC),
        ("push2 r16, r16\npop2 r23, r31", CC),
        ("pushp r31\npopp r20", CC),
        ("push2p r18, r19\npop2p r21, r20", CC),
        ("jmpabs 1f\nmov r19, 0\n1:", CC),
        ("lea r18, [rip+1f]\njmp r18\nmov r19, 0\n1:", CC),
        ("lea r31, [rip+data]\nmovdqu xmm0, [r31]\nmovdqu [r31+16], xmm0", CC),
        ("movq xmm1, r16\nmovq r20, xmm1\npextrw r25d, xmm1, 1", CC),
        ("cvtsi2sd xmm8, r16\ncvttsd2si r20, xmm8", CC),
        ("movq xmm1, r16\n.byte 0x66, 0xd5, 0xc0, 0x6f, 0xc1\nmovq r20, xmm0", CC),
        ("movq xmm1, r16\n.byte 0x66, 0xd5, 0x90, 0x6f, 0xc1\nmovq r20, xmm0", CC),
        ("cmp r16, r17\nccmpe {dfv=of,zf} r16, r17", CC),
        ("cmp r16, r17\nccmpne {dfv=sf,cf} r16, 7", CC),
        ("cmp r16, r17\nctestne {dfv=sf} r18d, r19d", CC & ~AF),
        # Intel specifies AF=0 for default flags. This QEMU revision sets AF here.
        ("cmp r16, r17\ncteste {dfv=cf,zf} r18b, 15", CC & ~AF),
        ("setz r22", CC),
        ("clc\nmov r16, 0\ncfcmovb r20, r19, [r16]", CC),
        ("clc\nmov r16, 0\ncfcmovb r20, [r16]", CC),
        ("clc\nmov r16, 0\ncfcmovb [r16], r20", CC),
        ("stc\nlea r16, [rip+data]\ncfcmovb r20, r19, [r16]", CC),
        ("stc\nlea r16, [rip+data]\ncfcmovb [r16], r20", CC),
        ("{evex} movbe r19, r17\n{evex} movbe r16d, r23d", CC),
        ("{evex} crc32 r21, r17\n{evex} crc32 r22d, r18w", CC),
        ("adcx r19, r17, r18\nadox r21, r20, r31", CC),
        ("{evex} popcnt r20, r17", CC),
        ("{evex} lzcnt r19, r17\n{evex} tzcnt r23w, r18w", CF | ZF),
        ("andn r22, r16, r18", CF | ZF | SF | OF),
        ("{nf} andn r22, r16, r18\n{nf} bextr r31, r17, r16", CC),
        ("bzhi r22d, r16d, r18d\n{nf} blsi r21d, r31d", CF | ZF | SF | OF),
        ("shlx r21, r17, r31\nsarx r20, r18, r31\nshrx r31d, r19d, r16d", CC),
        ("pdep r25, r17, r18\npext r31, r18, r17\nrorx r22, r19, 13", CC),
        ("mulx r21, r20, r31", CC),
        ("lea r19, [rip+data]\n{nf} add qword ptr [r19+16], r18", CC),
        ("stc\nadc r20, r16, r17\nsbb r31, r17, r16", CC),
        ("{nf} mul r16", CC),
        ("{evex} div r16", 0),
        ("xor eax, eax\ncpuid\nmov ecx, 0\nmov edx, 0\nmov r21d, eax", CC & ~AF),
        ("mov eax, 7\nmov ecx, 1\ncpuid\nand eax, 0x80\nand edx, 1<<21\n"
         "mov ecx, 0\ncmp edx, 1<<21\njne bad", CC & ~AF),
        ("mov eax, 0x29\nxor ecx, ecx\ncpuid\nmov r21d, ebx", CC & ~AF),
        ("mov eax, 0x29\nmov ecx, 1\ncpuid\nmov r21d, ebx", CC),
        ("mov eax, 0xd\nxor ecx, ecx\ncpuid\nmov ecx, 0\nand eax, 0x80007", CC & ~AF),
        ("xor ecx, ecx\nxgetbv\nand eax, 0x80007", CC & ~AF),
        ("mov eax, 0xd\nmov ecx, 19\ncpuid\nmov r21d, ebx", CC),
        ("mov eax, 1<<19\nxor edx, edx\nxsave [rip+xstate]\n"
         "mov r16, 0\nmov r17, 1\nmov r31, 2\nxrstor [rip+xstate]", CC & ~AF),
        ("mov eax, 1<<19\nxor edx, edx\nxsave [rip+xstate]\nmov r21, [rip+xstate+512]\n"
         "mov r23, [rip+xstate+960+56]", CC & ~AF),
        ("mov eax, 1<<19\nxor edx, edx\nxsaveopt [rip+xstate]\n"
         "mov r17, 0\nmov r21, 0\nmov r31, 0\nxrstor [rip+xstate]\n"
         "mov r22, [rip+xstate+512]", CC & ~AF),
        ("mov qword ptr [rip+xstate+512], 0\nmov eax, 1<<19\nxor edx, edx\nxrstor [rip+xstate]", CC & ~AF),
    )
    for suffix in ("b", "w", "d", ""):
        r = lambda i: f"r{i}{suffix}"
        for op in ("add", "sub", "adc", "sbb", "and", "or", "xor"):
            flags = CC & ~AF if op in ("and", "or", "xor") else CC
            yield f"{op} {r(19)}, {r(16)}, {r(17)}", flags
            yield f"{op} {r(31)}, {r(16)}, -9", flags
            if op not in ("adc", "sbb"):
                yield f"{{nf}} {op} {r(31)}, {r(16)}, {r(17)}", CC
        for op in ("inc", "dec", "neg", "not"):
            yield f"{op} {r(20)}, {r(17)}", CC
        for op in ("shl", "shr", "sar", "rol", "ror", "rcl", "rcr"):
            yield f"{op} {r(22)}, {r(17)}, 1", CC if op[0] == "r" else CC & ~AF
            if op not in ("rcl", "rcr"):
                yield f"{{nf}} {op} {r(23)}, {r(17)}, 7", CC
        if suffix != "b":
            for op in ("shld", "shrd"):
                yield f"{op} {r(21)}, {r(18)}, {r(17)}, 1", CC & ~AF
                yield f"mov cl, 5\n{{nf}} {op} {r(31)}, {r(23)}, {r(18)}, cl", CC
            yield f"{{nf}} imul {r(18)}, {r(22)}, {r(17)}", CC
            yield f"cmovb {r(19)}, {r(16)}, {r(17)}", CC
    yield from cmpccxadd_cases()
    yield from locked_cases()
    yield from apx_memory_cases()
    yield from conditional_cases()


def conditional_cases():
    for cond in CONDITIONS:
        for flags in (0x202, 0xad7, 0x282, 0xa03):
            setup = f"push {flags}\npopfq\n"
            yield f"{setup}{{evex}} set{cond} r21b", CC
            yield f"{setup}set{cond} r21", CC
            yield f"{setup}cmov{cond} r20, r17, r18", CC
            yield f"{setup}cfcmov{cond} r20, r17, r18", CC
            yield f"{setup}cfcmov{cond} r20, qword ptr [r12+8]", CC
            yield f"{setup}cfcmov{cond} qword ptr [r12+16], r17", CC
            predicate = {"p": "t", "np": "f"}.get(cond, cond)
            yield f"{setup}ccmp{predicate} {{dfv=of,cf}} r16, r17", CC & ~AF
            yield f"{setup}ctest{predicate} {{dfv=sf,zf}} r16, 7", CC & ~AF


def apx_memory_cases():
    for width, suffix in (("byte", "b"), ("word", "w"), ("dword", "d"), ("qword", "")):
        mem = f"{width} ptr [r20+r28*2+1]"
        setup = "lea r20, [rip+data]\nmov r28, 3\n"
        src, dst = f"r17{suffix}", f"r21{suffix}"
        for op in ("add", "sub", "adc", "sbb", "and", "or", "xor"):
            flags = CC & ~AF if op in ("and", "or", "xor") else CC
            yield f"{setup}{op} {dst}, {mem}, {src}", flags
            yield f"{setup}{op} {dst}, {src}, {mem}", flags
            yield f"{setup}{op} {dst}, {mem}, -9", flags
            if op not in ("adc", "sbb"):
                yield f"{setup}{{nf}} {op} {mem}, {src}", CC
                yield f"{setup}{{nf}} {op} {mem}, -9", CC
        for op in ("inc", "dec", "neg", "not"):
            yield f"{setup}{op} {dst}, {mem}", CC
        for op in ("shl", "shr", "sar", "rol", "ror", "rcl", "rcr"):
            yield f"{setup}{op} {dst}, {mem}, 1", CC if op[0] == "r" else CC & ~AF
            yield f"{setup}xor ecx, ecx\nstc\n{op} {dst}, {mem}, cl", CC
        yield f"{setup}{{nf}} mul {mem}", CC
        yield f"{setup}{{nf}} imul {mem}", CC
        yield f"{setup}ccmpt {{dfv=of}} {mem}, {src}", CC
        yield f"{setup}ccmpt {{dfv=of}} {src}, {mem}", CC
        yield f"{setup}ccmpt {{dfv=of}} {mem}, -9", CC
        yield f"{setup}ctestt {{dfv=of}} {mem}, {src}", CC & ~AF
        yield f"{setup}ctestt {{dfv=of}} {mem}, -9", CC & ~AF

        if suffix == "b":
            yield f"{setup}setb {mem}", CC
            yield f"{setup}{{evex}} crc32 r21d, {mem}", CC
            continue
        for op in ("shld", "shrd"):
            yield f"{setup}{op} {dst}, {mem}, {src}, 1", CC & ~AF
            yield f"{setup}{{nf}} {op} {dst}, {mem}, {src}, cl", CC
        yield f"{setup}{{nf}} imul {dst}, {src}, {mem}", CC
        yield f"{setup}{{nf}} imul {dst}, {mem}, 0x1337", CC
        yield f"{setup}{{evex}} movbe {dst}, {mem}", CC
        yield f"{setup}{{evex}} movbe {mem}, {src}", CC
        if suffix != "w":
            yield f"{setup}adcx {dst}, {src}, {mem}", CC
            yield f"{setup}adox {dst}, {src}, {mem}", CC
            yield f"{setup}rorx {dst}, {mem}, 13", CC
            yield f"{setup}pdep {dst}, {src}, {mem}", CC
            yield f"{setup}pext {dst}, {src}, {mem}", CC
        for carry in ("stc", "clc"):
            prefix = f"{setup}{carry}\n"
            yield f"{prefix}cmovb {dst}, {src}, {mem}", CC
            yield f"{prefix}cfcmovb {dst}, {src}, {mem}", CC
            yield f"{prefix}cfcmovb {dst}, {mem}", CC
            yield f"{prefix}cfcmovb {mem}, {src}", CC

    # Address-size override truncates the effective address to 32 bits.
    yield ("lea r20, [rip+data]\nmov r28, 3\n"
           "add r21, qword ptr [r20d+r28d*2+1], 0x12345678"), CC
    # RIP-relative addressing includes the immediate in the instruction length.
    yield "sub r21, qword ptr [rip+data+7], 0x12345678", CC


def cmpccxadd_cases():
    for size, width, legacy, extended in ((4, "dword", ("eax", "edx"), ("r16d", "r17d")),
                                         (8, "qword", ("rax", "rdx"), ("r16", "r17"))):
        sign = 1 << (size * 8 - 1)
        full = 2 * sign - 1
        for cond in CONDITIONS:
            for offset in (8, 3, 17 - size):
                for value, compare in ((3, 3), (0, 1), (sign - 1, full), (sign, 1)):
                    for result, addend in (legacy, extended):
                        operand = f"{width} ptr [r12+{offset}]"
                        yield (f"mov {addend}, {value}\nmov {operand}, {addend}\n"
                               f"mov {result}, {compare}\nmov {addend}, 0x19327\n"
                               f"cmp{cond}xadd {operand}, {result}, {addend}"), CC
    yield ("lea r18, [rip+data]\nmov r31, 11\nmov [r18], r31\n"
           "cmpzxadd qword ptr [r18], r31, r31"), CC


def locked_cases():
    for width, reg, acc, size in (("byte", "r16b", "al", 1), ("word", "r16w", "ax", 2),
                                   ("dword", "r16d", "eax", 4), ("qword", "r16", "rax", 8)):
        for offset in dict.fromkeys((8, 3, 17 - size)):
            operand = f"{width} ptr [r18+{offset}]"
            setup = "lea r18, [rip+data]\nstc\n"
            for op in ("add", "adc", "sub", "sbb", "and", "or", "xor"):
                status = CC & ~AF if op in ("and", "or", "xor") else CC
                yield f"{setup}lock {op} {operand}, {reg}", status
                yield f"{setup}lock {op} {operand}, -9", status
            for op in ("inc", "dec", "neg", "not"):
                yield f"{setup}lock {op} {operand}", CC
            for op in ("xadd", "xchg", "cmpxchg"):
                yield f"{setup}lock {op} {operand}, {reg}", CC
            yield f"{setup}xchg {operand}, {reg}", CC
            yield f"{setup}mov {acc}, {operand}\nlock cmpxchg {operand}, {reg}", CC
            if size > 1:
                for op in ("bts", "btr", "btc"):
                    yield f"{setup}lock {op} {operand}, 7", CF
                    yield f"{setup}mov {reg}, -1\nlock {op} {operand}, {reg}", CF
    yield ("mov eax, 0x01234567\nmov edx, 0x89abcdef\nmov ebx, 5\nmov ecx, 9\n"
           "mov dword ptr [r12], eax\nmov dword ptr [r12+4], edx\nlock cmpxchg8b [r12]"), ZF


def assembly(tests):
    lines = [".intel_syntax noprefix", ".text", ".globl _start", "_start:",
             "cmp qword ptr [rsp], 2", "je negative"]
    for code, flags in tests:
        lines.extend(("call init", code, f"mov r13d, {flags}", "call emit"))
    lines.extend((
        "xor edi, edi", "exit:", "mov eax, 60", "syscall",
        "negative:", "mov rax, [rsp+16]", "movzx eax, byte ptr [rax]", "cmp eax, 'a'", "je first",
        "cmp eax, 'b'", "je malformed", "cmp eax, 'c'", "je stack",
        "cmp eax, 'd'", "je ordinary_load", "cmp eax, 'e'", "je cmpccxadd_register",
        "cmp eax, 'f'", "je cmpccxadd_readonly", "cmp eax, 'g'", "je locked_register",
        "cmp eax, 'h'", "je locked_wrong_opcode", "cmp eax, 'i'", "je locked_readonly",
        "cmp eax, 'j'", "je unlocked_readonly", "cmp eax, 'k'", "je long_mode_82",
        "cmp eax, 'l'", "je nf_adc_imm", "cmp eax, 'm'", "je nf_sbb_imm",
        "cmp eax, 'n'", "je reserved_v", "cmp eax, 'o'", "je locked_evex",
        "cmp eax, 'p'", "je no_apx_v3", "cmp eax, 'q'", "je no_apx_v4", "jmp bad",
        "first:", "mov r16, 3", "jmp bad",
        "malformed:", ".byte 0x48, 0xd5, 0x18, 0x89, 0xc0", "jmp bad",
        "stack:", "or rsp, 8", "push2 r16, r17", "jmp bad",
        "ordinary_load:", "mov r16, 0", "clc", "cmovb r20, r19, [r16]", "jmp bad",
        "cmpccxadd_register:", ".byte 0xc4, 0xe2, 0xe9, 0xe4, 0xc0", "jmp bad",
        "cmpccxadd_readonly:", "mov eax, 1", "mov edx, 2",
        "cmpzxadd qword ptr [rip+readonly], rax, rdx", "jmp bad",
        "locked_register:", ".byte 0xf0, 0xd5, 0x18, 0x83, 0xc0, 1", "jmp bad",
        "locked_wrong_opcode:", ".byte 0xf0, 0x0f, 0x94, 0xc0", "jmp bad",
        "locked_readonly:", "mov eax, 1", "mov edx, 2",
        "lock cmpxchg qword ptr [rip+readonly], rdx", "jmp bad",
        "unlocked_readonly:", "mov eax, 1", "mov edx, 2",
        "cmpxchg qword ptr [rip+readonly], rdx", "jmp bad",
        "long_mode_82:", ".byte 0x82, 0xc0, 1", "jmp bad",
        "nf_adc_imm:", ".byte 0x62, 0xf4, 0xfc, 0x0c, 0x83, 0xd0, 1", "jmp bad",
        "nf_sbb_imm:", ".byte 0x62, 0xf4, 0xfc, 0x1c, 0x83, 0xd8, 1", "jmp bad",
        "reserved_v:", ".byte 0x62, 0xf4, 0xf4, 0x08, 0x01, 0xc0", "jmp bad",
        "locked_evex:", ".byte 0xf0, 0x62, 0xf4, 0xfc, 0x08, 0x01, 0x00", "jmp bad",
        "no_apx_v3:", "mov esi, 832", "jmp check_no_apx",
        "no_apx_v4:", "mov esi, 2688",
        "check_no_apx:", "mov eax, 7", "mov ecx, 1", "cpuid", "test edx, 1<<21", "jnz bad",
        "mov eax, 0xd", "xor ecx, ecx", "cpuid", "test eax, 1<<19", "jnz bad",
        "cmp ebx, esi", "jne bad", "cmp ecx, esi", "jne bad",
        "xor ecx, ecx", "xgetbv", "test eax, 1<<19", "jnz bad",
        "mov eax, 0x29", "xor ecx, ecx", "cpuid", "or eax, ebx", "or eax, ecx",
        "or eax, edx", "jnz bad", "xor edi, edi", "jmp exit",
        "bad:", "mov edi, 1", "jmp exit",
        "init:", "lea r12, [rip+data]", "mov rax, 0x135799aacc001248",
        "mov ecx, 1", "xor edx, edx", "mov r8d, 0x40", "mov r9d, 0xf2",
        "movabs r16, 0xf343009907ffa12d", "movabs r17, 0x7987401681f84fa8",
        "movabs r18, 0xa54932cafed14227", "movabs r19, 0xc456ab3456712378",
        "mov r20, -311", "mov r21, -2011", "mov r22, -5", "mov r23, 73",
        "mov r25, 37", "mov r31, -103", "movabs r11, 0x91bf7a0df3e13c66",
        "mov [r12], r11", "mov [r12+8], r31", "mov [r12+16], r11", "mov [r12+24], r31",
        "mov [r12+32], r11", "mov [r12+40], r31", "mov [r12+48], r11", "mov [r12+56], r31",
        "push 0xa97", "popfq", "ret", "emit:",
        "pushfq", "pop r11", "and r11, r13", "lea rsi, [rip+record]",
    ))
    for i, reg in enumerate(("r11", "rax", "rcx", "rdx", "r8", "r9", "r16", "r17", "r18", "r19",
                             "r20", "r21", "r22", "r23", "r25", "r31", "rsp")):
        # Record stack alignment rather than comparing independently allocated stacks.
        if reg == "rsp":
            lines.extend(("mov r11, rsp", "and r11, 15"))
            reg = "r11"
        lines.append(f"mov [rsi+{8 * i}], {reg}")
    for i in range(8):
        lines.extend((f"mov r11, [r12+{i * 8}]", f"mov [rsi+{136 + i * 8}], r11"))
    lines.extend(("mov eax, 1", "mov edi, 1", f"mov edx, {RECORD_SIZE}", "syscall", "ret",
                  ".bss", ".balign 64", "data: .skip 64", "record: .skip 200",
                  ".balign 64", "xstate: .skip 1088", ".section .rodata",
                  ".balign 8", "readonly: .quad 0", '.section .note.GNU-stack,"",@progbits'))
    return "\n".join(lines) + "\n"


def check_shared_memory(cc, emulators, directory):
    guest = Path(directory) / "shared"
    source = f"""
        .intel_syntax noprefix
        .text
        .globl _start
    _start:
        mov eax, 257
        mov edi, -100
        mov rsi, [rsp+16]
        mov edx, 2
        xor r10d, r10d
        syscall
        test rax, rax
        js fail
        mov r8, rax
        mov eax, 9
        xor edi, edi
        mov esi, 4096
        mov edx, 3
        mov r10d, 1
        xor r9d, r9d
        syscall
        test rax, rax
        js fail
        mov r12, rax

        xor eax, eax
        xor edi, edi
        lea rsi, [rsp-8]
        mov edx, 1
        syscall
        cmp eax, 1
        jne fail

        mov r13d, {UPDATES}
    update:
        mov r16d, 1
    acquire:
        xchg [r12], r16d
        test r16d, r16d
        jnz acquire
        inc qword ptr [r12+8]
        mov dword ptr [r12], 0
        stc
        lock adc qword ptr [r12+16], 0
        mov r16d, 1
        lock xadd [r12+24], r16
        mov rax, [r12+32]
    retry:
        lea r17, [rax+1]
        lock cmpxchg [r12+32], r17
        jne retry
        dec r13d
        jnz update

        xor edi, edi
        jmp done
    fail:
        mov edi, 1
    done:
        mov eax, 60
        syscall
        .section .note.GNU-stack,"",@progbits
    """
    tcg.assemble("x86_64", guest, source, cc=cc)
    shared = Path(directory) / "counters"
    workers = 4
    for emulator, cpu in emulators:
        shared.write_bytes(bytes(4096))
        processes = [subprocess.Popen([emulator, "-cpu", cpu, guest, shared], stdin=subprocess.PIPE)
                     for _ in range(workers)]
        try:
            for process in processes:
                process.stdin.write(b"1")
                process.stdin.close()
            results = [process.wait(timeout=15) for process in processes]
        finally:
            for process in processes:
                if process.poll() is None:
                    process.kill()
                    process.wait()
        data = shared.read_bytes()
        counts = [int.from_bytes(data[i:i + 8], "little") for i in range(8, 40, 8)]
        if results != [0] * workers or counts != [workers * UPDATES] * 4:
            raise SystemExit(f"{emulator}: shared counters {counts}, worker exits {results}")
    print(f"{workers * UPDATES} updates per shared counter for XCHG, LOCK ADC, XADD and CMPXCHG")


def check_signal_state(cc, emulators, directory):
    guest = Path(directory) / "signal-state"
    source = """
        .intel_syntax noprefix
        .text
        .globl _start
    _start:
        mov eax, 13             /* rt_sigaction(SIGILL, &action, NULL, 8) */
        mov edi, 4
        lea rsi, [rip+action]
        xor edx, edx
        mov r10d, 8
        syscall
        test eax, eax
        jne fail

        mov r16, 17
        mov r31, 31
        vpcmpeqd ymm0, ymm0, ymm0
        ud2
        cmp r16, 42
        jne fail
        cmp r31, 31
        jne fail
        vpmovmskb eax, ymm0
        cmp eax, -1
        jne fail
        xor edi, edi
    exit:
        mov eax, 60
        syscall
    fail:
        mov edi, 1
        jmp exit
    handler:
        mov rax, [rdx+224]      /* uc_mcontext.fpstate */
        test dword ptr [rax+512], 1<<19
        jz fail
        cmp qword ptr [rax+960], 17
        jne fail
        mov qword ptr [rax+960], 42
        mov r31, 99
        vzeroall
        add qword ptr [rdx+168], 2  /* uc_mcontext.rip */
        ret
    restorer:
        mov eax, 15             /* rt_sigreturn */
        syscall
        jmp fail
        .section .rodata
        .balign 8
    action:
        .quad handler, 0x04000004, restorer, 0
        .section .note.GNU-stack,"",@progbits
    """
    tcg.assemble("x86_64", guest, source, cc=cc)
    for command, cpu in emulators:
        subprocess.run([command, "-cpu", cpu, guest], check=True, timeout=30)
    print("Signal return restored YMM and APX state from the guest frame")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("emulator")
    p.add_argument("--qemu", default="qemu-x86_64")
    p.add_argument("--cc")
    args = p.parse_args()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    tests = list(cases())
    with tcg.workspace() as directory:
        guest = Path(directory) / "apx"
        tcg.assemble("x86_64", guest, assembly(tests), cc=args.cc)
        tcg.compare(guest, args.qemu, args.emulator, len(tests), RECORD_SIZE,
                    lambda i: tests[i][0], qcpu="max", acpu="max", timeout=30)
        current = ((args.qemu, "max"), (args.emulator, "max"))
        for command, cpu in current:
            for case, fault in (("b", signal.SIGILL), ("c", signal.SIGSEGV), ("d", signal.SIGSEGV),
                                ("e", signal.SIGILL), ("f", signal.SIGSEGV), ("g", signal.SIGILL),
                                ("h", signal.SIGILL), ("i", signal.SIGSEGV),
                                ("j", signal.SIGSEGV), ("k", signal.SIGILL), ("o", signal.SIGILL)):
                tcg.check_signal(command, guest, cpu, fault, [case])
        # These encodings are reserved by Intel, but accepted by the QEMU reference.
        for case in ("l", "m", "n"):
            tcg.check_signal(args.emulator, guest, "max", signal.SIGILL, [case])
        tcg.check_signal(args.qemu, guest, "max,apxf=off", signal.SIGILL, ["a"])
        for cpu, case in (("max,-apx,-amx-tile,-pku", "q"), ("x86-64-v3", "p"), ("x86-64-v4", "q")):
            tcg.check_signal(args.emulator, guest, cpu, signal.SIGILL, ["a"])
            subprocess.run([args.emulator, "-cpu", cpu, guest, case], check=True, timeout=30)
        print(f"{len(tests)} APX and atomic-instruction state comparisons passed")
        check_shared_memory(args.cc, current, directory)
        check_signal_state(args.cc, current, directory)


if __name__ == "__main__":
    main()
