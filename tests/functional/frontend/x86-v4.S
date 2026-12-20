/* SPDX-License-Identifier: GPL-2.0-or-later */
    .intel_syntax noprefix
    .text
    .globl _start
_start:
#ifdef TEST_SYSTEM
    mov rax, cr0
    and rax, ~12
    mov cr0, rax
    mov rax, cr4
    or rax, 0x40600
    mov cr4, rax
    xor ecx, ecx
    xor edx, edx
    mov eax, 0xe7
    xsetbv
#ifdef TEST_EXTENSIONS
    mov ecx, 0xe1             /* IA32_UMWAIT_CONTROL */
    mov eax, 0x1001
    wrmsr
#endif
#else
    mov eax, 13                 /* rt_sigaction(SIGILL, &action, NULL, 8) */
    mov edi, 4
    lea rsi, [rip+action]
    xor edx, edx
    mov r10d, 8
    syscall
    test rax, rax
    jnz fail
#endif

    mov eax, 7
    xor ecx, ecx
    cpuid
    and ebx, 0xd0030000
    cmp ebx, 0xd0030000
    jne fail
    xor ecx, ecx
    mov eax, 0xd
    cpuid
    cmp eax, 0xe7
    jne fail
    cmp ebx, 0xa80
    jne fail
    cmp ecx, 0xa80
    jne fail
    xor ecx, ecx
    xgetbv
    cmp eax, 0xe7
    jne fail

    movabs rax, 0x123456789abcdef0
    kmovq k7, rax
    movabs r9, 0x76543210fedcba98
    vpbroadcastq zmm23, r9
    vpbroadcastq zmm5, r9
#ifdef TEST_SYSTEM
    /* Leave time for the serial frontend to arm the checkpoint breakpoint. */
    mov ecx, 100000
1:  dec ecx
    jnz 1b
#else
    ud2
#endif
check_state:
#ifdef TEST_EXTENSIONS
    mov eax, 7
    xor ecx, ecx
    cpuid
    test ecx, 1 << 14         /* AVX512_VPOPCNTDQ */
    jz fail
    test ecx, 1 << 5          /* WAITPKG */
    jz fail
    mov eax, 7
    mov ecx, 1
    cpuid
    test edx, 1 << 19         /* AVX10 */
    jz fail
    mov eax, 0x24
    xor ecx, ecx
    cpuid
#ifdef TEST_AVX10_2
    cmp eax, 1               /* Maximum subleaf */
    jne fail
    cmp ebx, 0x70002
    jne fail
    mov eax, 0x24
    mov ecx, 1
    cpuid
    cmp ecx, (1 << 2) | (1 << 1) /* AVX10_V1_AUX and AVX10_BMM */
    jne fail
    mov eax, 0x3fc0          /* 1.5 as BF16 */
    vpbroadcastw xmm28, eax
    mov eax, 0x4000          /* 2.0 as BF16 */
    vpbroadcastw xmm29, eax
    .byte 0x62,0x05,0x1d,0x00,0x58,0xfd /* vaddbf16 xmm31,xmm28,xmm29 */
    vpextrw eax, xmm31, 0
    cmp eax, 0x4060          /* 3.5 as BF16 */
    jne fail
    mov eax, 0x93
    vpbroadcastd zmm28, eax
    .byte 0x62,0x06,0x7c,0x48,0x81,0xfc /* vbitrev zmm31,zmm28 */
    vpextrd eax, xmm31, 0
    cmp eax, 0xc9
    jne fail
#else
    test eax, eax
    jnz fail
    cmp ebx, 0x70001
    jne fail
#endif
#ifdef TEST_SYSTEM
    mov ecx, 0xe1
    rdmsr
    cmp eax, 0x1001
    jne fail
#endif
    lea rdi, [rip+state]
    umonitor rdi
    xor eax, eax
    xor edx, edx
    xor ecx, ecx
    stc
    umwait ecx
    jc fail
    stc
    tpause ecx
    jc fail
    mov eax, 0xd
    mov ecx, 1
    cpuid
    test eax, 2               /* XSAVEC */
    jz fail
    mov eax, 0xe0
    xor edx, edx
    xsavec [rip+state]
    movabs rax, 0x80000000000000e0
    cmp qword ptr [rip+state+520], rax
    jne fail
    vpopcntq zmm20, zmm5
    vpextrq rax, xmm20, 0
    cmp eax, 32
    jne fail
    mov qword ptr [rip+state+520], 0
#endif
    mov eax, 0xe7
    xor edx, edx
    xsave [rip+state]
    movabs rax, 0x123456789abcdef0
    cmp qword ptr [rip+state+0x440+7*8], rax
    jne fail
    movabs rax, 0x76543210fedcba98
    cmp qword ptr [rip+state+0x480+5*32+24], rax
    jne fail
    cmp qword ptr [rip+state+0x680+7*64+56], rax
    jne fail

#ifdef TEST_SYSTEM
    mov al, 'V'
    jmp halt
fail:
    mov al, 'F'
halt:
    mov dx, 0x3f8
    out dx, al
    mov dx, 0x604
    mov ax, 0x3400
    out dx, ax
    hlt
#else
    xor edi, edi
    jmp exit
fail:
    mov edi, 1
exit:
    mov eax, 60
    syscall

handler:
    mov rax, [rdx+224]          /* uc_mcontext.fpstate */
    mov rcx, [rax+512]         /* XSAVE header */
    and ecx, 0xe0
    cmp ecx, 0xe0
    jne fail
    kxorq k7, k7, k7
    vpxord zmm5, zmm5, zmm5
    vpxord zmm23, zmm23, zmm23
    add qword ptr [rdx+168], 2 /* uc_mcontext.rip */
    ret
restorer:
    mov eax, 15
    syscall
    jmp fail
    .section .rodata
    .balign 8
action:
    .quad handler, 0x04000004, restorer, 0
#endif

    .bss
    .balign 64
state:
    .skip 0xa80
    .section .note.GNU-stack,"",@progbits
