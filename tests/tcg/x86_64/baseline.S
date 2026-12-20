/* State, precision and fault probes for the legacy SSE2 profile. */
.text
.globl _start
_start:
    cmpq $1,(%rsp)
    je normal
    mov 16(%rsp),%rax
    movb (%rax),%al
    cmp $'m',%al
    je bad_mxcsr
    cmp $'s',%al
    je bad_sse
    cmp $'a',%al
    je bad_alignment
    cmp $'f',%al
    je pending_x87
    cmp $'v',%al
    je vex
    .byte 0x62,0xf1,0x7d,0x48,0xef,0xc0 /* EVEX VPXORD */
    jmp fail
vex:
    vpxor %ymm1,%ymm1,%ymm1
    jmp fail
bad_mxcsr:
    ldmxcsr reserved(%rip)
    jmp fail
bad_sse:
    ldmxcsr unmask_invalid(%rip)
    xorps %xmm0,%xmm0
    divss %xmm0,%xmm0
    jmp fail
bad_alignment:
    movdqa scratch+1(%rip),%xmm0
    jmp fail
pending_x87:
    fninit
    fldcw unmask_ie(%rip)
    fadd %st(1),%st
    fwait
    jmp fail
normal:
    fninit
    fadd %st(1),%st
    fnstsw %ax
    and $0x241,%eax
    cmp $0x41,%eax
    jne fail
    fxsave64 scratch(%rip)
    cmpb $1,scratch+4(%rip)
    jne fail
    movabs $0xc000000000000000,%rax
    cmp %rax,scratch+32(%rip)
    jne fail
    cmpw $0xffff,scratch+40(%rip)
    jne fail
    fninit
    .rept 9
    fld1
    .endr
    fnstsw %ax
    and $0x241,%eax
    cmp $0x241,%eax
    jne fail
    fninit
    fldcw unmask_ie(%rip)
    fldz
    fldz
    fdivp
    fnstsw %ax
    and $0x3881,%eax
    cmp $0x3081,%eax /* deferred #MF: no pop, status.ES and status.IE */
    jne fail
    fninit
    xorps %xmm0,%xmm0
    divss %xmm0,%xmm0
    stmxcsr scratch(%rip)
    testl $1,scratch(%rip)
    jz fail
    xor %edi,%edi
    jmp exit
fail:
    mov $1,%edi
exit:
    mov $60,%eax
    syscall
.data
.balign 16
scratch: .skip 512
reserved: .long 0x10000
unmask_invalid: .long 0x1f00
unmask_ie: .short 0x37e
.section .note.GNU-stack,"",@progbits
