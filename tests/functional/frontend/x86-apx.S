/* SPDX-License-Identifier: GPL-2.0-or-later */
    .intel_syntax noprefix
#include "x86-ring3.inc"

    .equ XSAVE_AREA, 0x1a000
    .equ APX_XCR0, 1 << 19

    .text
    .globl _start
_start:
    prepare_ring3 0x18000
    gate 0x80, finish, 0xee00
    gate 14, page_fault
    mov eax, 7
    xor ecx, ecx
    cpuid
    test eax, eax
    jz fail
    mov eax, 7
    mov ecx, 1
    cpuid
    test edx, 1 << 21
    jz fail
#ifndef TEST_ROM
    /* The Bochs model predates the dedicated APX CPUID leaf. */
    mov eax, 0x29
    xor ecx, ecx
    cpuid
    test ebx, 1
    jz fail
#endif
    mov eax, 0xd
    mov ecx, 19
    cpuid
    cmp eax, 128
    jne fail
    cmp ebx, 960
    jne fail

    mov rax, cr4
    or eax, 1 << 18
    mov cr4, rax
    mov eax, 1
    xor ecx, ecx
    xor edx, edx
    xsetbv
    expect 6, xcr0_disabled
    .byte 0xd5, 0x18, 0x89, 0xc0 /* mov r16, rax */
    jmp fail
xcr0_disabled:
    mov eax, APX_XCR0 | 1
    xsetbv
    mov rbx, cr4
    mov rax, rbx
    and eax, ~(1 << 18)
    mov cr4, rax
    expect 6, osxsave_disabled
    .byte 0xd5, 0x18, 0x89, 0xc0 /* mov r16, rax */
    jmp fail
osxsave_disabled:
    mov cr4, rbx
    mov eax, 617
    mov ecx, 143
    .byte 0xd5, 0x18, 0x89, 0xc0 /* mov r16, rax */
    .byte 0xd5, 0x19, 0x89, 0xcf /* mov r31, rcx */
    enter_ring3 user_entry

user_entry:
#ifndef TEST_ROM
    mov ecx, 100000
1:  dec ecx
    jnz 1b
#endif
check_state:
    .byte 0xd5, 0x48, 0x89, 0xc0 /* mov rax, r16 */
    cmp rax, 617
    jne fail
    .byte 0xd5, 0x4c, 0x89, 0xf9 /* mov rcx, r31 */
    cmp rcx, 143
    jne fail
    .byte 0x62, 0x6c, 0xcc, 0x10, 0x01, 0xf8 /* add r22, r16, r31 */
    mov eax, 760
    .byte 0xd5, 0x18, 0x39, 0xc6 /* cmp r22, rax */
    jne fail

    mov eax, APX_XCR0
    xor edx, edx
    mov edi, XSAVE_AREA
    xsave [rdi]
    test dword ptr [rdi+512], APX_XCR0
    jz fail
    cmp qword ptr [rdi+960], 617
    jne fail
    cmp qword ptr [rdi+960+15*8], 143
    jne fail
    .byte 0xd5, 0x50, 0x31, 0xc0 /* xor r16d, r16d */
    .byte 0xd5, 0x55, 0x31, 0xff /* xor r31d, r31d */
    xrstor [rdi]

    .byte 0x62, 0xdc, 0x7c, 0x10, 0xff, 0xf7 /* push2 r16, r31 */
    cmp qword ptr [rsp], 143
    jne fail
    cmp qword ptr [rsp+8], 617
    jne fail
    .byte 0x62, 0xfc, 0x64, 0x10, 0x8f, 0xc4 /* pop2 r19, r20 */
    .byte 0xd5, 0x5c, 0x39, 0xfb /* cmp r19, r31 */
    jne fail
    .byte 0xd5, 0x58, 0x39, 0xc4 /* cmp r20, r16 */
    jne fail
    cmp rsp, USER_SP
    jne fail

    expect 13, misaligned
    lea rsp, [rsp-8]
    .byte 0x62, 0xdc, 0x7c, 0x10, 0xff, 0xf7 /* push2 r16, r31 */
    jmp fail
misaligned:
    cmp rsp, USER_SP-8
    jne fail
    expect 14, protected
    mov esp, 0x19000
    .byte 0x62, 0xdc, 0x7c, 0x10, 0xff, 0xf7 /* push2 r16, r31 */
    jmp fail
protected:
    cmp rsp, 0x19000
    jne fail
    mov esp, USER_SP
    mov r11b, 'A'
    int 0x80

page_fault:
    cmp r14d, 14
    jne unexpected
    cmp qword ptr [rsp], 7
    jne unexpected
    mov rax, cr2
    cmp rax, 0x18ff0
    jne unexpected
    add rsp, 8
    jmp resume

    ring3_traps
    .section .note.GNU-stack,"",@progbits
