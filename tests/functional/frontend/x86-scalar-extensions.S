/* SPDX-License-Identifier: GPL-2.0-or-later */
    .intel_syntax noprefix
#include "x86-ring3.inc"

    .equ DATA, 0x19000
    .equ SCALAR_EBX, (1 << 18) | (1 << 19) | (1 << 23) | (1 << 24) | (1 << 29)

    .macro cmpxadd cc, width, modrm=0x07
    .if \width == 8
    .byte 0xc4, 0xe2, 0xe9, 0xe0+\cc, \modrm
    .else
    .byte 0xc4, 0xe2, 0x69, 0xe0+\cc, \modrm
    .endif
    .endm

    .macro verify_condition cond, opcode, width, left, right
    movabs r8, \left
    movabs rax, \right
    mov edx, 0x19327
    .if \width == 8
    mov [rdi], r8
    cmp r8, rax
    .else
    mov [rdi], r8d
    cmp r8d, eax
    .endif
    pushfq
    pop r9
    mov r10, r8
    j\cond 1f
    jmp 2f
1:  add r10, rdx
2:  cmpxadd \opcode, \width
    pushfq
    pop rcx
    xor ecx, r9d
    test ecx, 0x8d5
    jnz fail
    .if \width == 8
    cmp rax, r8
    jne fail
    cmp [rdi], r10
    .else
    mov r8d, r8d
    cmp rax, r8
    jne fail
    cmp [rdi], r10d
    .endif
    jne fail
    .endm

    .macro verify_width width, top
    .set cc, 0
    .irp cond, o,no,b,nb,z,nz,be,nbe,s,ns,p,np,l,nl,le,nle
    verify_condition \cond, cc, \width, 3, 3
    verify_condition \cond, cc, \width, 0, 1
    verify_condition \cond, cc, \width, \top, -1
    verify_condition \cond, cc, \width, \top+1, 1
    .set cc, cc+1
    .endr
    .endm

    .macro verify_random op, reg
    mov ecx, 100
1:  xor ebx, ebx
    \op \reg
    jc 2f
    loop 1b
    jmp fail
2:  pushfq
    pop rbx
    and ebx, 0x8d5
    cmp ebx, 1
    jne fail
    .endm

    .text
    .globl _start
_start:
    prepare_ring3 0x18000
    gate 0x80, finish, 0xee00
    gate 0x81, enable_umip, 0xee00
    gate 17, ac
    gate 12, stack_fault
    mov rax, cr4
    and eax, ~(1 << 18) /* CMPccXADD does not need CR4.OSXSAVE. */
    or eax, 1 << 9
    mov cr4, rax
    mov rax, cr0
    or eax, 1 << 18
    mov cr0, rax
    enter_ring3 user_entry

user_entry:
#ifndef TEST_ROM
    mov ecx, 100000
1:  dec ecx
    jnz 1b
#endif
check_state:
    mov eax, 7
    mov ecx, 1
    cpuid
    test eax, 1 << 7
    jz disabled
    mov eax, 7
    xor ecx, ecx
    cpuid
    test eax, eax
    jz fail
    and ebx, SCALAR_EBX
    cmp ebx, SCALAR_EBX
    jne fail
    mov eax, 1
    cpuid
    test ecx, 1 << 30
    jz fail

    mov edi, DATA
    verify_width 4, 0x7fffffff
    verify_width 8, 0x7fffffffffffffff

    verify_random rdrand, ax
    verify_random rdrand, eax
    verify_random rdrand, rax
    verify_random rdseed, ax
    verify_random rdseed, eax
    verify_random rdseed, rax
    mov eax, 1
    xor edx, edx
    stc
    adcx eax, edx
    jnz fail
    jc fail
    cmp eax, 2
    jne fail
    mov eax, -1
    mov ecx, 0x7fffffff
    add ecx, 1
    adox eax, edx
    jno fail
    jc fail
    test eax, eax
    jnz fail
    clflushopt [rdi]
    clwb [rdi]
    pxor xmm0, xmm0
    sha1msg1 xmm0, xmm0
    movq rax, xmm0
    test rax, rax
    jnz fail

    int 0x81
    expect 13, blocked_sldt
    sldt eax
    jmp fail
blocked_sldt:
    expect 13, blocked_str
    str eax
    jmp fail
blocked_str:
    expect 13, blocked_sgdt
    sgdt [rdi]
    jmp fail
blocked_sgdt:
    expect 13, blocked_sidt
    sidt [rdi]
    jmp fail
blocked_sidt:
    expect 13, blocked_smsw
    smsw ax
    jmp fail
blocked_smsw:
    inc rdi
    mov qword ptr [rdi], 77
    mov eax, 77
    mov edx, 1
#ifdef TEST_ROM
    expect 13, unaligned
    cmpxadd 4, 8
    jmp fail
unaligned:
    /* The pinned Bochs faults even with alignment checking disabled. */
    cmp qword ptr [rdi], 77
#else
    cmpxadd 4, 8
    cmp qword ptr [rdi], 78
    jne fail
    pushfq
    bts qword ptr [rsp], 18
    popfq
    expect 17, unaligned
    mov eax, 78
    cmpxadd 4, 8
    jmp fail
unaligned:
    cmp qword ptr [rdi], 78
#endif
    jne fail
    movabs rdi, 0x0000800000000000
    expect 13, noncanonical
    cmpxadd 4, 8
    jmp fail
noncanonical:
    expect 13, ignored_override
    .byte 0x36 /* SS override is ignored in 64-bit mode. */
    cmpxadd 4, 8
    jmp fail
ignored_override:
    expect 12, noncanonical_ss
    mov rbp, rdi
    cmpxadd 4, 8, 0x45 /* [rbp+0] uses SS. */
    .byte 0
    jmp fail
noncanonical_ss:
    expect 6, register_form
    .byte 0xc4, 0xe2, 0xe9, 0xe4, 0xc7
    jmp fail
register_form:
    mov r11b, 'X'
    int 0x80

disabled:
    mov edi, DATA
    expect 6, no_rdrand
    cmpxadd 4, 8
    jmp fail
no_rdrand:
    expect 6, no_rdseed
    rdrand eax
    jmp fail
no_rdseed:
    expect 6, no_adx
    rdseed eax
    jmp fail
no_adx:
    expect 6, no_clflushopt
    adcx eax, edx
    jmp fail
no_clflushopt:
    expect 6, no_clwb
    clflushopt [rdi]
    jmp fail
no_clwb:
    expect 6, no_sha
    clwb [rdi]
    jmp fail
no_sha:
    expect 6, disabled_ok
    sha1msg1 xmm0, xmm0
    jmp fail
disabled_ok:
    mov r11b, 'D'
    int 0x80

enable_umip:
    mov rax, cr4
    or eax, 1 << 11
    mov cr4, rax
    iretq

ac:
    cmp r14d, 17
    jne unexpected
    cmp qword ptr [rsp], 0
    jne unexpected
    btr qword ptr [rsp+24], 18
    add rsp, 8
    jmp resume
stack_fault:
    cmp r14d, 12
    jne unexpected
    cmp qword ptr [rsp], 0
    jne unexpected
    add rsp, 8
    jmp resume
    ring3_traps
    .section .note.GNU-stack,"",@progbits
