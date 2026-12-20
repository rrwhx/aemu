/* SPDX-License-Identifier: GPL-2.0-or-later */
    .intel_syntax noprefix
    .arch .shstk
#include "x86-ring3.inc"

    .equ SUPERVISOR_SSP, 0x28818
    .equ INTERRUPT_SSP, 0x29818
    .equ USER_SSP_BASE, 0x2a800
    .equ SSP_TABLE, 0x17000
    .equ FAR_POINTER, 0x19000

    .macro write_msr index, value
    mov ecx, \index
    mov eax, \value
    xor edx, edx
    wrmsr
    .endm

    .text
    .globl _start
_start:
    prepare_ring3 0x18000
    gate 0x80, user_interrupt, 0xee00
    gate 0x81, ist_interrupt
    gate 0x82, finish, 0xee00
    lea rax, [rip+call_gate_handler]
    mov word ptr [GDT+64], ax
    mov dword ptr [GDT+66], 0xec000008 /* DPL3 call gate to selector 8. */
    shr rax, 16
    mov word ptr [GDT+70], ax
    shr rax, 16
    mov qword ptr [GDT+72], rax
    push GDT
    pushw 10*8-1
    lgdt [rsp]
    add rsp, 10
    mov byte ptr [IDT+16*0x81+4], 1
    mov qword ptr [TSS+36], KERNEL_SP-0x2000
    mov qword ptr [SSP_TABLE+8], INTERRUPT_SSP
    mov qword ptr [SUPERVISOR_SSP], SUPERVISOR_SSP
    mov qword ptr [INTERRUPT_SSP], INTERRUPT_SSP
    mov qword ptr [PT+8*(SUPERVISOR_SSP/4096)], 0x28041
    mov qword ptr [PT+8*(INTERRUPT_SSP/4096)], 0x29041
    mov qword ptr [PT+8*(USER_SSP_BASE/4096)], 0x2a045
    mov rax, cr3
    mov cr3, rax
    mov rax, cr0
    or eax, 1 << 16
    mov cr0, rax
    mov rax, cr4
    or eax, 1 << 23
    mov cr4, rax
    write_msr 0x6a4, SUPERVISOR_SSP
    write_msr 0x6a7, USER_SSP_BASE
    write_msr 0x6a8, SSP_TABLE
    write_msr 0x6a0, 1
    write_msr 0x6a2, 1
    setssbsy

    call 1f
1:  pop rax
    rdsspq r9
    cmp r9, SUPERVISOR_SSP
    jne fail

    lea rax, [rip+far_handler]
    mov edi, FAR_POINTER
    mov [rdi], rax
    mov word ptr [rdi+8], 8
    .byte 0x48, 0xff, 0x1f /* call far [rdi] */
far_return:
    rdsspq r9
    cmp r9, SUPERVISOR_SSP
    jne fail
    int 0x81
ist_return:
    rdsspq r9
    cmp r9, SUPERVISOR_SSP
    jne fail
    cmp qword ptr [INTERRUPT_SSP], INTERRUPT_SSP
    jne fail
    enter_ring3 user_entry

far_handler:
    rdsspq r9
    cmp r9, SUPERVISOR_SSP-24
    jne fail
    cmp qword ptr [r9], SUPERVISOR_SSP
    jne fail
    lea rax, [rip+far_return]
    cmp qword ptr [r9+8], rax
    jne fail
    cmp qword ptr [r9+16], 8
    jne fail
    .byte 0x48, 0xcb /* retfq */

ist_interrupt:
    rdsspq r9
    cmp r9, INTERRUPT_SSP-24
    jne fail
    cmp qword ptr [r9], SUPERVISOR_SSP
    jne fail
    lea rax, [rip+ist_return]
    cmp qword ptr [r9+8], rax
    jne fail
    cmp qword ptr [r9+16], 8
    jne fail
    cmp qword ptr [r9+24], INTERRUPT_SSP+1
    jne fail
    iretq

user_entry:
    rdsspq r9
    cmp r9, USER_SSP_BASE
    jne fail
    int 0x80
    rdsspq r9
    cmp r9, USER_SSP_BASE
    jne fail
    mov edi, FAR_POINTER
    mov word ptr [rdi+8], 0x43
    .byte 0x48, 0xff, 0x1f /* call far through the gate, ignoring the offset */
    cmp eax, 91
    jne fail
    rdsspq r9
    cmp r9, USER_SSP_BASE
    jne fail
    mov r11b, 'T'
    int 0x82

user_interrupt:
    rdsspq r9
    cmp r9, SUPERVISOR_SSP
    jne fail
    cmp qword ptr [r9], SUPERVISOR_SSP+1
    jne fail
    mov ecx, 0x6a7
    rdmsr
    cmp eax, USER_SSP_BASE
    jne fail
    test edx, edx
    jnz fail
    iretq

call_gate_handler:
    rdsspq r9
    cmp r9, SUPERVISOR_SSP
    jne fail
    cmp qword ptr [r9], SUPERVISOR_SSP+1
    jne fail
    mov eax, 91
    .byte 0x48, 0xcb /* retfq */
    ring3_traps
    .section .note.GNU-stack,"",@progbits
