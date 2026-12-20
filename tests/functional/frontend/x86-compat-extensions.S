/* SPDX-License-Identifier: GPL-2.0-or-later */
    .intel_syntax noprefix
#ifndef TEST_USER
#include "x86-ring3.inc"
#endif

    .text
    .globl _start
_start:
#ifndef TEST_USER
    prepare_ring3 0x18000
    gate 4, overflow, 0xee00
    gate 0x80, finish_compat, 0xee00
    gate 0x81, set_up_compat, 0xee00

    expect 6, no_into64
    .byte 0xce
    jmp fail
no_into64:
    mov rax, cr4
    and eax, ~(1 << 8)
    or eax, (1 << 9) | (1 << 18)
    mov cr4, rax
    mov eax, 0xe7
    xor ecx, ecx
    xor edx, edx
    xsetbv
    rdpmc
    or eax, edx
    jnz fail
    enter_ring3 rdpmc_disabled
rdpmc_disabled:
    expect 13, rdpmc_trapped
    xor ecx, ecx
    rdpmc
    jmp fail
rdpmc_trapped:
    int 0x81
set_up_compat:
    mov rax, cr4
    or eax, 1 << 8
    mov cr4, rax
    mov esp, KERNEL_SP
    push 0x1b
    push USER_SP
    push 2
    push 0x3b
    lea rax, [rip+compat_entry]
    push rax
    iretq
#endif

    .code32
compat_entry:
#ifndef TEST_USER
    mov ax, ss
    mov ds, ax
    mov es, ax
    mov ecx, 0x80000011
    mov eax, -1
    mov edx, -1
    rdpmc
    or eax, edx
    jnz fail32
#endif
    xor eax, eax
    into
#ifndef TEST_USER
    xor ebp, ebp
    mov eax, 0x7fffffff
    add eax, 1
    into
after_overflow:
    cmp ebp, 7
    jne fail32
#else
    cmp dword ptr [esp], 2
    jne check_auxv
    mov eax, 0x7fffffff
    add eax, 1
    into
    jmp fail32
check_auxv:
    mov eax, [esp]
    lea ecx, [esp+eax*4+8]
1:  add ecx, 4
    cmp dword ptr [ecx-4], 0
    jne 1b
2:  mov eax, [ecx]
    test eax, eax
    jz fail32
    add ecx, 8
    cmp eax, 51 /* AT_MINSIGSTKSZ */
    jne 2b
    cmp dword ptr [ecx-4], 2688
    jbe fail32
    cmp dword ptr [ecx-4], 4096
    ja fail32
#endif
check_vector:
    mov eax, 7
    xor ecx, ecx
    cpuid
    test ebx, 1 << 16
    jz fail32
    mov eax, 0xd
    mov ecx, 1
    cpuid
    test eax, 1
    jz fail32

    and esp, -64
    sub esp, 1280
    mov esi, esp
    lea edi, [esi+64]
    mov eax, 0x80401020
#ifdef TEST_ROM
    vpbroadcastd zmm1, eax /* The pinned Bochs interprets W1 as a quadword. */
#else
    /* VPBROADCASTQ zmm1, rax is the W1 encoding of VPBROADCASTD here. */
    .byte 0x62, 0xf2, 0xfd, 0x48, 0x7c, 0xc8
#endif
    vpaddd zmm2, zmm1, zmm1
    vmovdqu32 [esi], zmm2
    mov ecx, 16
1:  cmp dword ptr [esi+ecx*4-4], 0x00802040
    jne fail32
    loop 1b
    mov eax, 0x807f
    kmovw k1, eax
    kmovw ebx, k1
    cmp ebx, eax
    jne fail32
    mov dword ptr [edi+512], 0
    mov eax, 1 << 5
    xor edx, edx
    xsaveopt [edi]
    test dword ptr [edi+512], 1 << 5
    jz fail32
    cmp dword ptr [edi+1088+8], 0x807f
    jne fail32

#ifndef TEST_ROM
    /* Sapphire Rapids predates the AVX10 CPUID leaf. */
    mov eax, 0x24
    xor ecx, ecx
    cpuid
    cmp bl, 2
    jb fail32
#endif
    mov eax, 0x3f803f80
    vpbroadcastd zmm0, eax
    .byte 0x62, 0xf5, 0x7d, 0x48, 0x58, 0xc8 /* vaddbf16 zmm1, zmm0, zmm0 */
    vmovdqu32 [esi], zmm1
    mov ecx, 16
2:  cmp dword ptr [esi+ecx*4-4], 0x40004000
    jne fail32
    loop 2b

#ifdef TEST_USER
    mov eax, 186 /* sigaltstack */
    mov ebx, OFFSET FLAT:alternate_stack
    xor ecx, ecx
    int 0x80
    test eax, eax
    jne fail32
    mov eax, 174 /* rt_sigaction */
    mov ebx, 4  /* SIGILL */
    mov ecx, OFFSET FLAT:action
    xor edx, edx
    mov esi, 8
    int 0x80
    test eax, eax
    jne fail32
    ud2
    vmovdqu32 [esp], zmm1
    cmp dword ptr [esp], 0x40004000
    jne fail32
    cmp dword ptr [esp+32], 0x42424242
    jne fail32
    cmp dword ptr [esp+60], 0x40004000
    jne fail32

    xor ebx, ebx
    mov eax, 1
    int 0x80
fail32:
    mov ebx, 1
    mov eax, 1
    int 0x80

signal_handler:
    cmp esp, OFFSET FLAT:stack_memory
    jb fail32
    cmp esp, OFFSET FLAT:stack_memory+4096
    jae fail32
    mov ecx, [esp+12] /* ucontext */
    mov eax, [ecx+96] /* uc_mcontext.fpstate */
    test dword ptr [eax+112+512], 1 << 6
    jz fail32
    cmp dword ptr [eax+112+1152+32], 0x40004000
    jne fail32
    mov dword ptr [eax+112+1152+32], 0x42424242
    vpxord zmm1, zmm1, zmm1
    add dword ptr [ecx+76], 2 /* uc_mcontext.eip */
    ret

    .section .rodata
    .balign 4
action:
    .long signal_handler, 0x08000004, 0, 0, 0 /* SA_ONSTACK | SA_SIGINFO */
alternate_stack:
    .long stack_memory, 0, 4096
    .bss
    .balign 64
stack_memory:
    .skip 4096
#else
    mov ebx, 'V'
    int 0x80
fail32:
    mov ebx, 'F'
    int 0x80

    .code64
overflow:
    lea rax, [rip+after_overflow]
    cmp [rsp], rax
    jne unexpected
    mov ebp, 7
    iretq

finish_compat:
    mov r11b, bl
    jmp finish
    ring3_traps
#endif
    .section .note.GNU-stack,"",@progbits
