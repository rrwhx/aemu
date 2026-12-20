/* SPDX-License-Identifier: GPL-2.0-or-later */
    .intel_syntax noprefix
    .equ RECORD_SIZE, 32 + 48
    .text
    .globl _start
_start:
#ifdef TEST_USER
#ifdef __x86_64__
    cmp qword ptr [rsp], 2
    jne check_state
#define ARG mov rsi, [rsp + 16]
#else
    cmp dword ptr [esp], 2
    jne check_state
#define ARG mov esi, [esp + 8]
#endif
    /* Match the full probe name. Repeat encodings to exercise replay. */
    .macro probe name, insn:vararg
    .pushsection .rodata
.Lname\@:
    .asciz "\name"
    .set len\@, . - .Lname\@
    .popsection
    ARG
    lea edi, [.Lname\@]
    mov ecx, offset len\@
    repe cmpsb
    jne .Lnext\@
    mov ebp, 2
.Lrepeat\@:
    \insn
    dec ebp
    jnz .Lrepeat\@
    jmp done
.Lnext\@:
    .endm

    probe sse3, addsubps xmm0, xmm0
    probe shuffle, pshufb xmm0, xmm0
    probe multiply, pmulld xmm0, xmm0
    probe crc32c, jmp crc32c
    probe compare, pcmpgtq xmm0, xmm0
    probe popcnt, popcnt eax, eax
    probe aes, aesenc xmm0, xmm0
    probe rdtscp, rdtscp
    probe avx, vaddps ymm0, ymm0, ymm0
    probe f16c, vcvtph2ps ymm1, xmm0
    probe vex128, vpaddd xmm1, xmm0, xmm0
    probe move256, vmovdqu ymm1, ymm0
    probe fma, vfmadd132ps xmm0, xmm1, xmm2
    probe bmi, andn eax, ecx, edx
    probe bmi2, pdep eax, ecx, edx
    probe avx2, vpaddd ymm1, ymm0, ymm0
    probe wide, vpshufb ymm1, ymm0, ymm0
    probe broadcast, vbroadcastss ymm0, xmm1
    probe adx, adcx eax, eax
    probe xinuse, jmp read_xinuse
    probe avx512, vpaddd zmm0, zmm0, zmm0
    probe vnni, vpdpbusd zmm0, zmm0, zmm0
    probe half, vaddph zmm0, zmm0, zmm0
    ud2
/* CRC32C("123456789"), before the final complement. */
crc32c:
    mov eax, -1
    mov edx, 0x34333231
    crc32 eax, edx
    mov edx, 0x3635
    crc32 eax, dx
    mov edx, 0x3837
    crc32 eax, dx
    mov edx, '9'
    crc32 eax, dl
    cmp eax, 0x1cf96d7c
    jne crc_error
#ifdef __x86_64__
    mov rax, -1
    mov rdx, 0x3837363534333231
    crc32 rax, rdx
    mov edx, '9'
    crc32 eax, dl
    cmp eax, 0x1cf96d7c
    jne crc_error
#endif
    jmp done
crc_error:
    ud2
read_xinuse:
    mov ecx, 1
    xgetbv
    jmp done
#else
    mov ecx, 0x10000
1:  dec ecx
    jnz 1b
#endif
check_state:
    lea esi, [records]
    mov eax, 1
    cpuid
    mov [esi], eax
    mov [esi+4], ecx
#ifndef TEST_USER
    test edx, 1 << 16
    jz pat_failed
    mov ecx, 0x277
    rdmsr
    cmp eax, 0x00070406
    jne pat_failed
    cmp edx, eax
    jne pat_failed
    mov eax, 0x00070106
    mov edx, 0x04070506
    wrmsr
    rdmsr
    cmp eax, 0x00070106
    jne pat_failed
    cmp edx, 0x04070506
    je pat_ok
pat_failed:
    mov dword ptr [esi], 0
pat_ok:
#endif
    mov eax, 7
    xor ecx, ecx
    cpuid
    mov [esi+8], ebx
    mov [esi+12], ecx
    mov [esi+16], edx
    mov eax, 0x80000001
    cpuid
    mov [esi+20], edx
    test edx, 1 << 27
    jz 2f
    rdtscp
2:  mov eax, 0xd
    mov ecx, 1
    cpuid
    mov [esi+24], eax
    xor eax, eax
    cpuid
    mov [esi+28], eax
    test dword ptr [esi+24], 1 << 2
    jz 3f
#ifndef TEST_USER
#ifdef __x86_64__
    mov rax, cr4
    or eax, 1 << 18             /* CR4.OSXSAVE */
    mov cr4, rax
#else
    mov eax, cr4
    or eax, 1 << 18
    mov cr4, eax
#endif
#endif
    mov ecx, 1
    xgetbv
3:
    /* Collect all 48 brand bytes in CPUID string order. Reuse one CPUID
     * instruction with changing leaves and a nonzero, ignored subleaf. */
    mov eax, 0x80000000
    cpuid
    cmp eax, 0x80000004
    jb 5f
    lea edi, [esi + 32]
    mov ebp, 0x80000002
4:  mov eax, ebp
    mov ecx, -1
    cpuid
    mov [edi], eax
    mov [edi+4], ebx
    mov [edi+8], ecx
    mov [edi+12], edx
    add edi, 16
    inc ebp
    cmp ebp, 0x80000004
    jbe 4b
5:
#ifdef TEST_USER
#ifdef __x86_64__
    mov edi, 1
    mov edx, RECORD_SIZE
    mov eax, 1
    syscall
done:
    xor edi, edi
    mov eax, 60
    syscall
#else
    mov ebx, 1
    mov ecx, esi
    mov edx, RECORD_SIZE
    mov eax, 4
    int 0x80
done:
    xor ebx, ebx
    mov eax, 1
    int 0x80
#endif
#else
    mov dx, 0x3f8
    mov ecx, RECORD_SIZE
1:  mov al, [esi]
    out dx, al
    inc esi
    loop 1b
    mov dx, 0x604
    mov ax, 0x3400
    out dx, ax
#endif
    .bss
    .balign 4
records:
    .space RECORD_SIZE
    .section .note.GNU-stack,"",@progbits
