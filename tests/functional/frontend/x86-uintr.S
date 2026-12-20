/* SPDX-License-Identifier: GPL-2.0-or-later */
    .intel_syntax noprefix
#include "x86-ring3.inc"

    .equ UITT, 0x18000
    .equ UPID, 0x18100
    .equ STATE, 0x20000
    .equ HANDLER_SP, 0x39000
    .equ NOTIFICATION, 0xf1
    .equ UINTR_STATE, 1 << 14

    .macro write_msr index, lo, hi=0
    mov ecx, \index
    mov eax, \lo
    mov edx, \hi
    wrmsr
    .endm

    .macro enable_user_interrupts
    .byte 0xf3,0x0f,0x01,0xef /* stui */
    .endm

    .macro disable_user_interrupts
    .byte 0xf3,0x0f,0x01,0xee /* clui */
    .endm

    .macro test_user_interrupts
    .byte 0xf3,0x0f,0x01,0xed /* testui */
    .endm

    .macro send_user_interrupt
    .byte 0xf3,0x0f,0xc7,0xf0 /* senduipi rax */
    .endm

    .macro save_supervisor
    mov eax, UINTR_STATE
    xor edx, edx
    .byte 0x0f,0xc7,0x2f /* xsaves [rdi] */
    .endm

    .macro restore_supervisor
    mov eax, UINTR_STATE
    xor edx, edx
    .byte 0x0f,0xc7,0x1f /* xrstors [rdi] */
    .endm

    .text
    .globl _start
_start:
    prepare_ring3 UITT
    gate 0x80, completed, 0xee00
    mov al, 0xff
    out 0x21, al
    out 0xa1, al
    mov eax, 7
    xor ecx, ecx
    cpuid
    test edx, 1 << 5
    jz fail
    mov eax, 7
    mov ecx, 1
    cpuid
    test edx, 1 << 17
    jz fail
    mov eax, 0xd
    mov ecx, 1
    cpuid
    test eax, 1 << 3
    jz fail
    test ecx, UINTR_STATE
    jz fail
    mov eax, 0xd
    mov ecx, 14
    cpuid
    cmp eax, 48
    jne fail
    cmp ecx, 1
    jne fail

    expect 6, disabled
    enable_user_interrupts
    jmp fail
disabled:
    mov rax, cr4
    or eax, (1 << 25) | (1 << 18)
    mov cr4, rax
    write_msr 0xda0, UINTR_STATE
    lea rax, [rip+user_handler]
    mov ecx, 0x986
    xor edx, edx
    wrmsr
    write_msr 0x987, HANDLER_SP+1
    write_msr 0x988, 1, NOTIFICATION
    write_msr 0x989, UPID
    write_msr 0x98a, UITT+1
    enable_user_interrupts

    mov edi, STATE
    expect 13, invalid_restore
    restore_supervisor
    jmp fail
invalid_restore:
    save_supervisor
    cmp qword ptr [rdi+512], UINTR_STATE
    jne fail
    movabs rax, (1 << 63) | UINTR_STATE
    cmp qword ptr [rdi+520], rax
    jne fail
    lea rax, [rip+user_handler]
    cmp qword ptr [rdi+576], rax
    jne fail
    movabs rax, (1 << 63) | (NOTIFICATION << 32) | 1
    cmp qword ptr [rdi+592], rax
    jne fail
    mov ecx, 0x988
    rdmsr
    test edx, edx
    jnz fail
    disable_user_interrupts
    write_msr 0x986, 0
    restore_supervisor
    test_user_interrupts
    jnc fail
    disable_user_interrupts

    mov ecx, 0x1b
    rdmsr
    or eax, 0xc00
    wrmsr
    write_msr 0x80f, 0x1ff /* Enable the local x2APIC. */
    mov qword ptr [UITT], (17 << 8) | 1
    mov qword ptr [UITT+8], UPID
    mov qword ptr [UITT+16], (63 << 8) | 1
    mov qword ptr [UITT+24], UPID
    mov qword ptr [UPID], NOTIFICATION << 16
    write_msr 0x985, 1 << 31
#ifndef TEST_ROM
    mov ecx, 100000
1:  dec ecx
    jnz 1b
#endif
check_state:
    enter_ring3 user_entry, 0x202

user_entry:
    test_user_interrupts
    jc fail
    expect 13, bad_index
    mov eax, 2
    send_user_interrupt
    jmp fail
bad_index:
    xor r10d, r10d
    xor eax, eax
    send_user_interrupt
    mov eax, 1
    send_user_interrupt
    test r10d, r10d
    jnz fail
    stc
    enable_user_interrupts
    .rept 8
    nop
    .endr
    jnc fail
    cmp r10d, 3
    jne fail
    cmp rsp, USER_SP
    jne fail
    test_user_interrupts
    jc fail
    mov r11b, 'N'
    int 0x80

user_handler:
    cmp rsp, HANDLER_SP-32
    jne fail
    test_user_interrupts
    jc fail
    pop rax
    inc r10d
    cmp r10d, 1
    jne second
    cmp eax, 63
    jne fail
    .byte 0xf3,0x0f,0x01,0xec /* uiret */
second:
    cmp r10d, 2
    jne third
    cmp eax, 31
    jne fail
    .byte 0xf3,0x0f,0x01,0xec /* uiret */
third:
    cmp eax, 17
    jne fail
    and byte ptr [rsp+8], ~2
    .byte 0xf3,0x0f,0x01,0xec /* uiret */

completed:
    cmp r11b, 'N'
    jne finish
    cmp qword ptr [UPID], NOTIFICATION << 16
    jne unexpected
    cmp qword ptr [UPID+8], 0
    jne unexpected
    mov ecx, 0x985
    rdmsr
    or eax, edx
    jnz unexpected
    jmp finish

    ring3_traps
    .section .note.GNU-stack,"",@progbits
