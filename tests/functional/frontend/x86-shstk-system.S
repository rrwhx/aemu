/* SPDX-License-Identifier: GPL-2.0-or-later */
    .intel_syntax noprefix
    .arch .shstk
#include "x86-ring3.inc"
    .equ SHADOW_A, 0x28000
    .equ SHADOW_B, 0x29000
    .equ SHADOW_S, 0x2a000
    .equ TOP_A, SHADOW_A+0x800
    .equ TOP_B, SHADOW_B+0x800
    .equ TOKEN_S, SHADOW_S+0x800
    .equ CET_U, 1 << 11
    .equ CET_S, 1 << 12
    .equ XSAVE_AREA, 0x20000

    .macro write_msr index, data
    mov ecx, \index
    mov eax, \data
    xor edx, edx
    wrmsr
    .endm

    .text
    .globl _start
_start:
    prepare_ring3 0x18000
    gate 14, pf
    gate 21, cp
    gate 0x80, finish, 0xee00
    mov eax, 7
    xor ecx, ecx
    cpuid
    test ecx, 1 << 7
    jz fail
    mov qword ptr [PT+8*(SHADOW_A/4096)], SHADOW_A+0x45
    mov qword ptr [PT+8*(SHADOW_B/4096)], SHADOW_B+0x45
    mov qword ptr [TOKEN_S], TOKEN_S
    mov qword ptr [PT+8*(SHADOW_S/4096)], SHADOW_S+0x41
    mov rax, cr3
    mov cr3, rax
    mov rax, cr0
    or eax, 1 << 16
    mov cr0, rax
    mov rax, cr4
    or eax, (1 << 23) | (1 << 18)
    mov cr4, rax
    write_msr 0x6a4, TOKEN_S
    write_msr 0x6a2, 3
    setssbsy
    rdsspq rax
    cmp rax, TOKEN_S
    jne fail
    cmp qword ptr [TOKEN_S], TOKEN_S+1
    jne fail
    clrssbsy [TOKEN_S]
#ifdef TEST_ROM
    jnc fail /* This Bochs revision inverts the success flag. */
#else
    jc fail
#endif
    cmp qword ptr [TOKEN_S], TOKEN_S
    jne fail
    write_msr 0x6a2, 0

    mov eax, TOP_B+1
    wrussq [TOP_B-8], rax
    mov eax, 0x12345678
    wrussd [TOP_A+4], eax
    cmp dword ptr [TOP_A+4], eax
    jne fail
    write_msr 0x6a7, TOP_A
    write_msr 0x6a0, 3
    write_msr 0xda0, CET_U | CET_S
    mov edi, XSAVE_AREA
    mov eax, CET_U | CET_S
    .byte 0x0f,0xc7,0x2f /* xsaves [rdi] */
    cmp qword ptr [rdi+576], 3
    jne fail
    cmp qword ptr [rdi+584], TOP_A
    jne fail
    cmp qword ptr [rdi+592], TOKEN_S
    jne fail
    write_msr 0x6a7, 0
    mov eax, CET_U | CET_S
    .byte 0x0f,0xc7,0x1f /* xrstors [rdi] */
    enter_ring3 user_entry

user_entry:
    rdsspq r9
    cmp r9, TOP_A
    jne fail
#ifndef TEST_ROM
    mov ecx, 100000
1:  dec ecx
    jnz 1b
#endif
    call subroutine
after_call:
    rdsspd r9d
    cmp r9, TOP_A
    jne fail
    mov eax, 1
    incsspd eax
    rdsspq r9
    cmp r9, TOP_A+4
    jne fail
    incsspd eax
    rdsspq r9
    cmp r9, TOP_A+8
    jne fail

    rstorssp [TOP_B-8]
    rdsspq r9
    cmp r9, TOP_B-8
    jne fail
    saveprevssp
    rdsspq r9
    cmp r9, TOP_B
    jne fail
    cmp qword ptr [TOP_A], TOP_A+9
    jne fail
    rstorssp [TOP_A]
    saveprevssp
    rdsspq r9
    cmp r9, TOP_A+8
    jne fail

    movabs rax, 0x1234567887654321
    wrssq [TOP_A+16], rax
    cmp qword ptr [TOP_A+16], rax
    jne fail
    wrssd [TOP_A+20], eax
    cmp dword ptr [TOP_A+20], eax
    jne fail
    expect 14, blocked_store
    mov r13d, 7
    mov qword ptr [TOP_A+16], rax
    jmp fail
blocked_store:
    expect 14, ordinary_page
    mov r13d, 0x47
    wrssq [USER_SP-8], rax
    jmp fail
ordinary_page:
    expect 13, wruss_privileged
    wrussq [TOP_A+16], rax
    jmp fail
wruss_privileged:
    call mismatch
    jmp fail
recovered:
    rdsspq rax
    cmp rax, TOP_A
    jne fail
    add rsp, 8
    mov eax, 1
    incsspq rax
    rdsspq rax
    cmp rax, TOP_A+8
    jne fail
    mov r11b, 'S'
    int 0x80

subroutine:
check_state:
    rdsspq rax
    cmp rax, TOP_A-8
    jne fail
    lea rdx, [rip+after_call]
    cmp qword ptr [rax], rdx
    jne fail
    ret
mismatch:
    lea rax, [rip+fail]
    mov [rsp], rax
    expect 21, recovered
    ret

pf:
    cmp r14d, 14
    jne unexpected
    cmp qword ptr [rsp], r13
    jne unexpected
    add rsp, 8
    jmp resume
cp:
    cmp r14d, 21
    jne unexpected
    cmp qword ptr [rsp], 1
    jne unexpected
    add rsp, 8
    jmp resume

    ring3_traps
    .section .note.GNU-stack,"",@progbits
