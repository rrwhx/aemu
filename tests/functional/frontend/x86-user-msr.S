/* SPDX-License-Identifier: GPL-2.0-or-later */
    .intel_syntax noprefix
#include "x86-ring3.inc"
    .equ BITMAP, 0x18000
#ifndef TEST_MSR_INDEX
#define TEST_MSR_INDEX 0x1b01
#endif
    .equ UARCH_CTL, TEST_MSR_INDEX
    .macro urdmsr_reg
    .byte 0xf2,0x45,0x0f,0x38,0xf8,0xc8 /* urdmsr r8,r9 */
    .endm

    .macro uwrmsr_reg
    .byte 0xf3,0x45,0x0f,0x38,0xf8,0xc8 /* uwrmsr r9,r8 */
    .endm

    .macro urdmsr_imm index
    .byte 0xc4,0xc7,0x7b,0xf8,0xc2 /* urdmsr r10,imm32 */
    .long \index
    .endm

    .macro uwrmsr_imm index
    .byte 0xc4,0xc7,0x7a,0xf8,0xc2 /* uwrmsr imm32,r10 */
    .long \index
    .endm

    .text
    .globl _start
_start:
    prepare_ring3 BITMAP
    gate 0x80, finish, 0xee00
    mov eax, 7
    mov ecx, 1
    cpuid
    test edx, 1 << 15
    jz fail

    mov r9d, UARCH_CTL
    expect 6, disabled
    urdmsr_reg
    jmp fail
disabled:
    xor edx, edx
    mov ecx, 0x1c
    mov eax, BITMAP+3
    expect 13, reserved_ctl
    wrmsr
    jmp fail
reserved_ctl:
    mov eax, BITMAP+1
    mov edx, 0x01000000
    expect 13, canonical_ctl
    wrmsr
    jmp fail
canonical_ctl:
    xor edx, edx
    wrmsr
    mov byte ptr [BITMAP+UARCH_CTL/8], 1 << (UARCH_CTL%8)
    mov byte ptr [BITMAP+2048+UARCH_CTL/8], 1 << (UARCH_CTL%8)
    mov byte ptr [BITMAP+0x174/8], 1 << (0x174%8)
    mov byte ptr [BITMAP+2048+0x174/8], 1 << (0x174%8)
    mov byte ptr [BITMAP+0x3fff/8], 0x80

    mov ecx, UARCH_CTL
    mov eax, 1
    wrmsr
#ifndef TEST_ROM
    mov ecx, 100000
1:  dec ecx
    jnz 1b
#endif
check_state:
    enter_ring3 unprivileged

unprivileged:
    urdmsr_reg
    cmp r8, 1
    jne fail
    xor r8d, r8d
    uwrmsr_reg
    urdmsr_imm UARCH_CTL
    test r10, r10
    jnz fail
    mov r10d, 1
    uwrmsr_imm UARCH_CTL
    urdmsr_reg
    cmp r8, 1
    jne fail
    urdmsr_imm 0x174
    test r10, r10
    jnz fail

    expect 13, reserved_data
    mov r10d, 2
    uwrmsr_imm UARCH_CTL
    jmp fail
reserved_data:
    expect 13, bitmap_denied
    urdmsr_imm 0x10
    jmp fail
bitmap_denied:
    expect 13, unknown_register
    urdmsr_imm 0x3fff
    jmp fail
unknown_register:
    expect 13, high_index
    movabs r9, (1 << 32) | UARCH_CTL
    urdmsr_reg
    jmp fail
high_index:
#ifdef TEST_APX
    mov r18d, 1
    mov r20d, UARCH_CTL
    .byte 0x62,0xec,0x7e,0x08,0xf8,0xe2 /* uwrmsr r20,r18 */
    .byte 0x62,0xff,0x7f,0x08,0xf8,0xc5 /* urdmsr r21,imm32 */
    .long UARCH_CTL
    cmp r21, 1
    jne fail
    xor r21d, r21d
    .byte 0x62,0xff,0x7e,0x08,0xf8,0xc5 /* uwrmsr imm32,r21 */
    .long UARCH_CTL
    .byte 0x62,0xec,0x7f,0x08,0xf8,0xe2 /* urdmsr r18,r20 */
    test r18, r18
    jnz fail
#endif
#ifdef TEST_ROM
    mov r10d, 8
    uwrmsr_imm 0x174
    urdmsr_imm 0x174
    cmp r10, 8
    jne fail
#else
    /* Intel permits user writes only to IA32_UARCH_MISC_CTL. */
    expect 13, forbidden_write
    xor r10d, r10d
    uwrmsr_imm 0x174
    jmp fail
forbidden_write:
#endif
    mov r11b, 'M'
    int 0x80

    ring3_traps
    .section .note.GNU-stack,"",@progbits
