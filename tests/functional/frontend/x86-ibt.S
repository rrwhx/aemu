/* SPDX-License-Identifier: GPL-2.0-or-later */
    .intel_syntax noprefix
#include "x86-ring3.inc"
    .equ LEGACY_MAP, 0x1a000
    .equ STATE, 0x20000
    .equ CET_U, 1 << 11
    .equ IBT, 1 << 2
    .equ LEGACY, 1 << 3
    .equ NO_TRACK, 1 << 4

    .macro endbranch
    .byte 0xf3,0x0f,0x1e,0xfa /* endbr64 */
    .endm

    .macro write_cet value
    mov ecx, 0x6a0
    mov eax, \value
    xor edx, edx
    wrmsr
    .endm

    .text
    .globl _start
_start:
    prepare_ring3 0x18000
    gate 21, cp
    gate 0x80, finish, 0xee00
    gate 0x81, legacy_enable, 0xee00
    gate 0x82, switch_compat, 0xee00
    mov eax, 7
    xor ecx, ecx
    cpuid
    test edx, 1 << 20
    jz fail

    mov rax, cr0
    and eax, ~(1 << 16)
    mov cr0, rax
    mov rax, cr4
    or eax, (1 << 23) | (1 << 18)
    expect 13, write_protect_required
    mov cr4, rax
    jmp fail
write_protect_required:
    mov rax, cr0
    or eax, 1 << 16
    mov cr0, rax
    mov rax, cr4
    or eax, (1 << 23) | (1 << 18)
    mov cr4, rax
    expect 13, invalid_tracker
    write_cet IBT | (3 << 10)
    jmp fail
invalid_tracker:
    write_cet IBT | NO_TRACK

    mov eax, 0xd
    mov ecx, 1
    cpuid
    test eax, 1 << 3
    jz fail
    test ecx, CET_U
    jz fail
    mov ecx, 0xda0
    mov eax, CET_U
    xor edx, edx
    wrmsr
    mov edi, STATE
    .byte 0x0f,0xc7,0x2f /* xsaves [rdi] */
    cmp qword ptr [rdi+576], IBT | NO_TRACK
    jne fail
    write_cet 0
    mov eax, CET_U
    .byte 0x0f,0xc7,0x1f /* xrstors [rdi] */
    mov ecx, 0x6a0
    rdmsr
    cmp eax, IBT | NO_TRACK
    jne fail

    lea rax, [rip+legacy_target]
    mov rcx, rax
    shr rax, 15
    shr rcx, 12
    and ecx, 7
    mov dl, 1
    shl dl, cl
    mov byte ptr [rax+LEGACY_MAP], dl
#ifndef TEST_ROM
    mov ecx, 100000
1:  dec ecx
    jnz 1b
#endif
    enter_ring3 direct_target

direct_target:
    mov r9d, 9
    jmp after_direct
after_direct:
    cmp r9d, 9
    jne fail
    lea rax, [rip+valid_target]
    mov ecx, 2
.Ltracked_call:
    call rax
    cmp r8d, 8
    jne fail
    dec ecx
    jnz .Ltracked_call
    expect 21, recovered
    lea rax, [rip+direct_target]
    jmp rax
recovered:
    endbranch
    expect 21, recovered_mode
    lea rax, [rip+wrong_mode]
    jmp rax
wrong_mode:
    .byte 0xf3,0x0f,0x1e,0xfb /* endbr32 */
    jmp fail
recovered_mode:
    endbranch
    expect 21, recovered_checkpoint
    lea rax, [rip+check_state]
    jmp rax
check_state:
    nop
    jmp fail
recovered_checkpoint:
    endbranch
    lea rax, [rip+notrack_target]
    .byte 0x3e,0xff,0xe0 /* notrack jmp rax */
notrack_target:
    int 0x81
    lea rax, [rip+legacy_target]
    jmp rax
legacy_target:
    lea rax, [rip+suppressed_target]
    jmp rax
suppressed_target:
    endbranch
    int 0x82
valid_target:
    endbranch
    mov r8d, 8
    ret

legacy_enable:
    write_cet LEGACY_MAP | IBT | LEGACY | NO_TRACK
    iretq
switch_compat:
    write_cet IBT | NO_TRACK
    gate 0x80, finish_compat, 0xee00
    lea rax, [rip+compat]
    mov qword ptr [rsp], rax
    mov qword ptr [rsp+8], 0x3b
    iretq
finish_compat:
    mov r11b, bl
    jmp finish

    .code32
compat:
    call 1f
1:  pop eax
    add eax, compat_target-1b
    jmp eax
compat_target:
    .byte 0xf3,0x0f,0x1e,0xfb /* endbr32 */
    mov ebx, 'E'
    int 0x80
    .code64
cp:
    cmp r14d, 21
    jne unexpected
    cmp qword ptr [rsp], 3
    jne unexpected
    add rsp, 8
    jmp resume

    ring3_traps
    .section .note.GNU-stack,"",@progbits
