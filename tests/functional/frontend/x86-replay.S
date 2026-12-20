/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifdef __x86_64__
#define SP %rsp
#define BP %rbp
#define AX %rax
#define WORD 8
#else
#define SP %esp
#define BP %ebp
#define AX %eax
#define WORD 4
#endif

    .text
    .globl _start
_start:
    mov (SP), %ebp
    mov $mutable_page, %ebx
    mov $7, %edx                   /* Make the test encodings writable. */
    call protect
    mov $3, %edi
again:
    mov $0x40000000, %eax
    add %eax, %eax                 /* Set OF, then set CF independently. */
    stc
    test %eax, %eax
    jo fail
    jc fail
    jns fail
    jz fail
    jnp fail
#ifdef __x86_64__
    movabs $0x8000000000000000, %r8
    test %r8d, %r8d
    jnz fail
    test %r8, %r8
    jns fail
    test %rax, %r8                 /* Same low ModR/M bits, different registers. */
    jnz fail
#endif
    /* ROL/ROR update CF and OF independently of the other flags. */
    xor %eax, %eax
    mov $0x80000000, %eax
    rol $1, %eax
    jnc fail
    jno fail
    jnz fail
    ror $32, %eax                  /* Zero masked count preserves both flags. */
    jnc fail
    jno fail
    cmp $1, %eax
    jne fail
    ror $33, %eax
    jnc fail
    jno fail
    cmp $0x80000000, %eax
    jne fail

    /* A full byte rotation still writes CF. Through-carry rotates wrap
     * after 9 or 17 bits, including the incoming CF. */
    mov $0x12348100, %eax
    clc
    ror $8, %ah
    jnc fail
    rcl $9, %ah
    jnc fail
    mov $10, %cl
    rcl %cl, %ah
    jnc fail
    cmp $0x12340300, %eax
    jne fail
    stc
    rcr $18, %ax
    jc fail
    jno fail
    cmp $0x12348180, %eax
    jne fail
#ifdef __x86_64__
    mov $1, %rax
    ror $63, %rax
    cmp $2, %rax
    jne fail
    stc
    rcr $1, %rax
    jc fail
    jno fail
    movabs $0x8000000000000001, %rdx
    cmp %rdx, %rax
    jne fail
    clc
    rcl $1, %rax
    jnc fail
    jno fail
    cmp $2, %rax
    jne fail
#endif
    /* Short register opcodes in i386, ModR/M encodings in long mode. */
    mov $0x7fffffff, %eax
    stc
    inc %eax
    jnc fail
    jno fail
    clc
    dec %eax
    jc fail
    jno fail
    cmp $0x7fffffff, %eax
    jne fail
    inc %ah
    jnz fail
    cmp $0x7fff00ff, %eax
    jne fail
    movb $0, scratch
    stc
    decb scratch
    jnc fail
    jns fail
    incb scratch
    jnc fail
    jnz fail

    mov $0x80ff, %eax
    test $0x80, %al
    setns %ah
    cmp $0xff, %eax
    jne fail
    movl $0x80000000, scratch
    testl $0x80000000, scratch
    sets scratch
    cmpl $0x80000001, scratch
    jne fail
    xor %ecx, %ecx
    cmovz scratch, %ecx
    cmovnz %eax, %ecx
    cmp $0x80000001, %ecx
    jne fail
    /* LEAVE, PUSH [SP] and an indirect jump to a new stack value. */
    push BP
    mov SP, BP
    push $-1
    leave
    push $jump_target
    push (SP)
    pop AX
    jmp *(SP)
    jmp fail
jump_target:
    add $WORD, SP
    cmp $jump_target, AX
    jne fail

    /* Both IMUL immediate encodings sign extend. NOT preserves carry. */
    mov $7, %eax
    imul $-9, %eax, %edx
    imul $-1024, %edx, %eax
    cmp $64512, %eax
    jne fail
    stc
    not %ah
    jnc fail
    cmp $0x300, %eax
    jne fail
    neg %eax
    jnc fail
    cmp $-0x300, %eax
    jne fail
    bsf %eax, %edx
    cmp $8, %edx
    jne fail
    bsr %eax, %edx
    cmp $31, %edx
    jne fail

    /* TZCNT and LZCNT fall back to BSF and BSR on the baseline CPUs. */
    mov $7, %eax
    xor %ecx, %ecx
    cpuid
    xor %eax, %eax
    test $8, %ebx                   /* BMI1 on the Haswell preset. */
    jz legacy_scan
    tzcnt %eax, %edx
    jnc fail
    cmp $32, %edx
    jne fail
    lzcnt %eax, %edx
    jnc fail
    cmp $32, %edx
    jne fail
    jmp scan_done
legacy_scan:
    tzcnt %eax, %edx
    jnz fail
    lzcnt %eax, %edx
    jnz fail
scan_done:
    mov $0x12345678, %eax
    movd %eax, %xmm0
    psllq $8, %xmm0
    movlhps %xmm0, %xmm1
    movhlps %xmm1, %xmm2
    psrlq $8, %xmm2
    movd %xmm2, %edx
    cmp %eax, %edx
    jne fail
    /* MOVD uses an unaligned four-byte operand, even with a 128-bit XMM. */
    push $-1
    push $-1
    movd %xmm2, 1(SP)
    movd 1(SP), %xmm2
    cmpb $-1, (SP)
    jne fail
    cmpb $-1, 5(SP)
    jne fail
    add $(2 * WORD), SP
    movd %xmm2, %edx
    cmp %eax, %edx
    jne fail
    pslldq $8, %xmm0
    psrldq $8, %xmm0
    movd %xmm0, %edx
    cmp $0x34567800, %edx
    jne fail
#ifdef __x86_64__
    movabs $0xfedcba9876543210, %r9
    movq %r9, %xmm9
    movq %xmm9, %r10
    cmp %r9, %r10
    jne fail
#endif

    /* A 15-byte NOP with an inaccessible memory operand. */
    .fill 6,1,0x66
    .byte 0x2e,0x0f,0x1f,0x84,0x25,0xff,0xff,0xff,0xff
    push $callee
#ifdef __x86_64__
    .byte 0x66                      /* Intel near CALL still reads a qword. */
#endif
    call *(SP)
    add $WORD, SP
    cmp $42, %eax
    jne fail
#ifdef __x86_64__
    movslq scratch, %rax
    cmp $-2147483647, %rax
    jne fail
    mov $-1, %r8
    cmovnel %ecx, %r8d             /* False 32-bit CMOV clears the high half. */
    shr $32, %r8
    jne fail
#endif
    dec %edi
    jnz again

    /* Run the same ModR/M addressing forms cached and across a page.
     * The latter forces demand fetch for the SIB or displacement. */
#ifdef __x86_64__
    mov $158, %eax                  /* arch_prctl(ARCH_SET_FS, scratch) */
    mov $0x1002, %edi
    mov $scratch, %esi
    syscall
    test %eax, %eax
    jne fail
    mov $158, %eax                  /* arch_prctl(ARCH_SET_GS, scratch) */
    mov $0x1001, %edi
    syscall
    test %eax, %eax
    jne fail
    xor %ebx, %ebx
#else
    mov $scratch, %ebx
#endif
    mov $1, %ecx
    mov $3, %edi
address_loop:
    call local_sib
    cmp $0x80000001, %eax
    jne fail
    call split_sib
    cmp $0x80000001, %eax
    jne fail
    call local_disp
    call split_disp
    dec %edi
    jnz address_loop

    /* Change only byte 15 of an instruction already executed at this PC. */
    call long_move
    call long_move
    cmp $0x12, %eax
    jne fail
    movb $0x34, long_tail
    call long_move
    cmp $0x34, %eax
    jne fail

    /* The first store alters its own disp32. The second must use the new address. */
    mov $self_disp, %esi
    mov $(sentinel - self_disp), %al
    call self_store
    mov $0x5a, %al
    call self_store
    cmpb $0x5a, sentinel
    jne fail

    call cross_page
    cmp $0x123456c3, %eax
    jne fail
    mov $guard, %ebx
    xor %edx, %edx
    call protect
    call last_byte                  /* RET ends exactly at the protected page. */
    call last_byte
    cmp $2, %ebp
    je cross_page                   /* The immediate now crosses into PROT_NONE. */
    cmp $3, %ebp
    jne pass
    cmovne guard, %eax              /* A false CMOV still reads its operand. */
fail:
    mov $1, %edi
    jmp finish
pass:
    xor %edi, %edi
finish:
#ifdef __x86_64__
    mov $60, %eax
    syscall
#else
    mov %edi, %ebx
    mov $1, %eax
    int $0x80
#endif

protect:
#ifdef __x86_64__
    mov %ebx, %edi
    mov $4096, %esi
    mov $10, %eax
    syscall
#else
    mov $4096, %ecx
    mov $125, %eax
    int $0x80
#endif
    test %eax, %eax
    jne fail
    ret

callee:
#ifdef __x86_64__
    endbr64
#else
    endbr32
#endif
    mov $42, %eax
#ifdef __x86_64__
    .byte 0x66                      /* Near RET consumes the full return RIP. */
#endif
    ret

    .macro read_sib
#ifdef __x86_64__
    movl %fs:-4(%rbx,%rcx,4), %eax
#else
    movl -4(%ebx,%ecx,4), %eax
#endif
    ret
    .endm
    .macro read_disp
#ifdef __x86_64__
    movl %gs:-4(,%rcx,4), %eax
    cmp $0x80000001, %eax
    jne fail
    movl scratch(%rip), %eax
    cmp $0x80000001, %eax
#else
    .byte 0x67,0x8d,0x06,0xff,0x8f  /* lea disp16, %eax */
    cmp $0x8fff, %eax
#endif
    jne fail
    ret
    .endm
local_sib:
    read_sib
local_disp:
    read_disp
    .balign 4096
    .space 4094
split_sib:
    read_sib
    .balign 4096
    .space 4092
split_disp:
    read_disp

    .balign 4096
mutable_page:
long_move:
#ifdef __x86_64__
    .fill 5,1,0x3e
    .byte 0x48,0xb8
    .quad 0x1200000000000000
    .set long_tail, .-1
    shr $56, %rax
#else
    .fill 10,1,0x3e
    mov $0x12000000, %eax
    .set long_tail, .-1
    shr $24, %eax
#endif
    ret
self_store:
    .fill 6,1,0x3e
    .byte 0x88,0x86                 /* mov %al, disp32(%esi/%rsi) */
self_disp:
    .long 0
    ret
sentinel:
    .byte 0

    .balign 4096
    .space 4094
cross_page:
    .byte 0xb8                      /* mov $0x123456c3, %eax */
last_byte:
    ret
guard:
    .byte 0x56,0x34,0x12
    ret
    .bss
    .lcomm scratch,4
    .section .note.GNU-stack,"",@progbits
