/* SPDX-License-Identifier: GPL-2.0-or-later */
    .intel_syntax noprefix
    .arch .shstk
    .equ SHSTK_ENABLE, 0x5001
    .equ SHSTK_DISABLE, 0x5002
    .equ SHSTK_LOCK, 0x5003
    .equ SHSTK_STATUS, 0x5005

    .macro shadow_ctl command, value
    mov eax, 158
    mov edi, \command
    mov rsi, \value
    syscall
    .endm

    .text
    .globl _start
_start:
    mov ebp, 1
    mov eax, 7
    xor ecx, ecx
    cpuid
    test ecx, 1 << 7
    jz fail

    mov ebp, 2
    shadow_ctl SHSTK_ENABLE, 1
    test rax, rax
    jnz fail
    rdsspq r12
    test r12, r12
    jz fail
    call check_call
after_call:
    rdsspq rax
    cmp rax, r12
    jne fail
    shadow_ctl SHSTK_ENABLE, 2
    test rax, rax
    jnz fail
    lea rdx, [rip+status]
    shadow_ctl SHSTK_STATUS, rdx
    test rax, rax
    jnz fail
    cmp qword ptr [rip+status], 3
    jne fail

    mov ebp, 3
    mov eax, 13
    mov edi, 11
    lea rsi, [rip+action]
    xor edx, edx
    mov r10d, 8
    syscall
    test rax, rax
    jnz fail

    mov ebp, 4
    mov eax, 453 /* map_shadow_stack */
    xor edi, edi
    mov esi, 4096
    mov edx, 1
    syscall
    mov rdx, rax
    shr rdx, 32
    jz fail
    test rax, rax
    js fail
    mov rbx, rax
    lea r10, [rax+4096]
    lea rdx, [r10+1]
    cmp qword ptr [r10-8], rdx
    jne fail
    rstorssp [r10-8]
    saveprevssp
    rdsspq r13
    cmp r13, r10
    jne fail
    cmp qword ptr [r12-8], 0
    je fail

    mov ebp, 5
    mov rsi, 0x1234
    wrssq [rbx], rsi
    cmp qword ptr [rbx], rsi
    jne fail
    mov eax, 10 /* mprotect */
    mov rdi, rbx
    mov esi, 4096
    mov edx, 3
    syscall
    test rax, rax
    jnz fail
    mov r14d, 2 /* SEGV_ACCERR */
    lea r15, [rip+store_fault]
    mov qword ptr [rbx], 0
    jmp fail
store_fault:
    rdsspq rax
    cmp rax, r13
    jne fail
    cmp qword ptr [rbx], 0x1234
    jne fail

    mov ebp, 6
    call mismatch
    jmp fail
mismatch_fault:
    rdsspq rax
    cmp rax, r13
    jne fail
    add rsp, 8
    mov eax, 1
    incsspq rax
    rstorssp [r12-8]
    saveprevssp
    rdsspq rax
    cmp rax, r12
    jne fail

    mov ebp, 7
    shadow_ctl SHSTK_LOCK, 1
    test rax, rax
    jnz fail
    shadow_ctl SHSTK_DISABLE, 1
    cmp rax, -1 /* EPERM */
    jne fail
    xor ebp, ebp
fail:
    mov edi, ebp
    mov eax, 60
    syscall
    ud2

check_call:
    rdsspq rax
    lea rcx, [r12-8]
    cmp rax, rcx
    jne fail
    lea rcx, [rip+after_call]
    cmp qword ptr [rax], rcx
    jne fail
    ret
mismatch:
    rdsspq r13
    lea rax, [rip+fail]
    mov qword ptr [rsp], rax
    mov r14d, 10 /* SEGV_CPERR */
    lea r15, [rip+mismatch_fault]
    ret

handler:
    cmp edi, 11
    jne fail
    cmp dword ptr [rsi+8], r14d
    jne fail
    rdsspq rax
    lea rcx, [r13-16]
    cmp rax, rcx
    jne fail
    mov rax, r13
    bts rax, 63
    cmp qword ptr [rcx+8], rax
    jne fail
    mov qword ptr [rdx+168], r15 /* uc_mcontext.gregs[REG_RIP] */
    ret
restorer:
    mov eax, 15
    syscall
    ud2

    .section .rodata
    .balign 8
action:
    .quad handler, 0x04000004, restorer, 0
    .bss
    .balign 8
status:
    .skip 8
    .section .note.GNU-stack,"",@progbits
