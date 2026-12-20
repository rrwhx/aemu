/* SPDX-License-Identifier: GPL-2.0-or-later */
    .intel_syntax noprefix
#include "x86-ring3.inc"

    .text
    .globl _start
_start:
    prepare_ring3 0x18000
    gate 0x80, finish, 0xee00
    mov eax, 1
    cpuid
    test edx, 1 << 11
    jz fail

    expect 13, unconfigured
    sysenter
    jmp fail
unconfigured:
    mov ecx, 0x174
    mov eax, 8
    xor edx, edx
    wrmsr
    mov ecx, 0x175
    mov eax, KERNEL_SP-0x800
    wrmsr
    mov ecx, 0x176
    lea rax, [rip+system_entry]
    wrmsr
    xor ebx, ebx
    enter_ring3 entry64, 0x202

entry64:
    expect 13, privileged
    .byte 0x48,0x0f,0x35 /* sysexitq */
    jmp fail
privileged:
    sysenter
    jmp fail

system_entry:
    mov ax, cs
    cmp ax, 8
    jne fail
    mov ax, ss
    cmp ax, 16
    jne fail
    cmp rsp, KERNEL_SP-0x800
    jne fail
    pushfq
    pop rax
    test ax, 1 << 9
    jnz fail
    inc ebx
    cmp ebx, 1
    jne compatibility
    expect 13, bad_return
    movabs rdx, 1 << 56
    mov ecx, USER_SP
    .byte 0x48,0x0f,0x35 /* sysexitq */
    jmp fail
bad_return:
    lea rdx, [rip+returned64]
    mov ecx, USER_SP
    .byte 0x48,0x0f,0x35 /* sysexitq */
    jmp fail
returned64:
    mov ax, cs
    cmp ax, 0x2b
    jne fail
    mov ax, ss
    cmp ax, 0x33
    jne fail
    cmp rsp, USER_SP
    jne fail
    sysenter
    jmp fail

compatibility:
    cmp ebx, 2
    jne completed
    lea rdx, [rip+returned32]
    mov ecx, USER_SP
    .byte 0x0f,0x35 /* sysexit */
    jmp fail

    .code32
returned32:
    mov ax, cs
    cmp ax, 0x1b
    jne error32
    mov ax, ss
    cmp ax, 0x23
    jne error32
    cmp esp, USER_SP
    jne error32
    sysenter
error32:
    mov ebx, 100
    sysenter
    .code64

completed:
    cmp ebx, 3
    jne fail
    mov r11b, 'Y'
    jmp finish

    ring3_traps
    .section .note.GNU-stack,"",@progbits
