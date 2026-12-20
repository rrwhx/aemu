/* The same user-mode instructions run in the i386 and x86-64 ABIs. */
.text
.globl _start
_start:
    mov $1, %eax
    cpuid
    and $0x42000002, %ecx           /* RDRAND, AES, PCLMULQDQ */
    cmp $0x42000002, %ecx
    jne fail
    mov $7, %eax
    xor %ecx, %ecx
    cpuid
    and $0x218c0128, %ebx          /* SHA, CLWB, CLFLUSHOPT, ADX, RDSEED, BMI2, AVX2, BMI1 */
    cmp $0x218c0128, %ebx
    jne fail
    and $0x400200, %ecx             /* RDPID, VAES */
    cmp $0x400200, %ecx
    jne fail
    mov $0x80000001, %eax
    cpuid
    test $0x08000000, %edx         /* RDTSCP */
    jz fail
    test $0x40, %ecx               /* SSE4a */
    jz fail
    and $0xc0000000, %edx          /* 3DNow! and 3DNow! extensions */
    cmp $0xc0000000, %edx
    jne fail

    mov $0xd, %eax
    mov $1, %ecx
    cpuid
    and $5, %eax                  /* XSAVEOPT and XGETBV with ECX=1 */
    cmp $5, %eax
    jne fail
    mov $1, %ecx
    xgetbv
    and $7, %eax
    cmp $7, %eax
    jne fail
    vpcmpeqd %ymm7, %ymm7, %ymm7
    vmovdqa %ymm7, saved+832
    mov $7, %eax
    xor %edx, %edx
    xsaveopt saved
    vzeroall
    xrstor saved
    vpxor saved+832, %ymm7, %ymm7
    vpmovmskb %ymm7, %eax
    test %eax, %eax
    jnz fail

    vmovdqa polynomial, %ymm4
    pclmulqdq $0xef, coefficients, %xmm4
    vpxor legacy_product, %ymm4, %ymm4
    vptest %ymm4, %ymm4
    jnz fail
    vmovdqa polynomial, %ymm4
    vpclmulqdq $0x10, unaligned_coefficients, %xmm4, %xmm4
    vpxor vex_product, %ymm4, %ymm4
    vptest %ymm4, %ymm4
    jnz fail

    /* Check both the store and the sticky flags after target-width rounding. */
    .macro check_x87_store op, input, status
    fninit
    fldt \input
    \op saved
    fnstsw %ax
    and $0x383f, %ax              /* TOP and the numeric exception flags */
    cmp $\status, %ax
    jne fail
    .endm
    check_x87_store fists, over_i16, 0x3801
    cmpw $0x8000, saved
    jne fail
    check_x87_store fistps, over_i16, 1
    cmpw $0x8000, saved
    jne fail
    check_x87_store fistpl, over_i32, 1
    cmpl $0x80000000, saved
    jne fail
    check_x87_store fisttps, under_i16, 1
    cmpw $0x8000, saved
    jne fail
    check_x87_store fisttps, inexact, 0x20
    cmpw $1, saved
    jne fail
    check_x87_store fbstp, over_bcd, 1
    cmpl $0, saved
    jne fail
    cmpl $0xc0000000, saved+4
    jne fail
    cmpw $0xffff, saved+8
    jne fail

    mov $0x12345678, %eax
    movd %eax, %xmm7
    .byte 0x66, 0x0f, 0x78, 0xc7, 8, 8  /* extrq xmm7, 8, 8 */
    movd %xmm7, %eax
    cmp $0x56, %eax
    jne fail
    mov $4, %eax
    movd %eax, %xmm6
    .byte 0xf2, 0x0f, 0x78, 0xfe, 4, 4  /* insertq xmm7, xmm6, 4, 4 */
    movntss %xmm7, saved
    cmpl $0x46, saved
    jne fail
    mov $0x0808, %eax
    movd %eax, %xmm6
    mov $0x87654321, %eax
    movd %eax, %xmm7
    .byte 0x66, 0x0f, 0x79, 0xfe        /* extrq xmm7, xmm6 */
    movntsd %xmm7, saved
    cmpl $0x43, saved
    jne fail

    mov $1, %eax
    xor %edx, %edx                 /* ZF=1, OF=0 */
    stc
    adcx %edx, %eax
    jc fail
    jnz fail
    cmp $2, %eax
    jne fail

    mov $0x7fffffff, %ecx
    add $1, %ecx                   /* OF=1, CF=0 */
    mov $-1, %eax
    adox %edx, %eax
    jc fail
    jno fail
    test %eax, %eax
    jnz fail

    .macro check_random op, target
    mov $0x7fffffff, %ecx
    add $1, %ecx
    \op \target
    #ifdef __x86_64__
    pushfq
    pop %rcx
    #else
    pushfl
    pop %ecx
    #endif
    and $0x8d5, %ecx              /* OF, SF, ZF, AF, PF, CF */
    cmp $1, %ecx
    jne fail
    .endm

    mov $0x5a5a0000, %eax
    check_random rdrand, %ax
    and $0xffff0000, %eax
    cmp $0x5a5a0000, %eax
    jne fail
    mov $0x5a5a0000, %eax
    check_random rdseed, %ax
    and $0xffff0000, %eax
    cmp $0x5a5a0000, %eax
    jne fail
    check_random rdrand, %eax
    check_random rdseed, %eax
#ifdef __x86_64__
    check_random rdrand, %rax
    check_random rdseed, %rax
    mov $-1, %rax
    check_random rdseed, %eax
    shr $32, %rax
    jnz fail
#endif

    clflushopt saved
    clwb saved
    rdtscp

    movl $42, saved
    mov $5, %edx
    lock xadd %edx, saved
    cmp $42, %edx
    jne fail
    cmpl $47, saved
    jne fail

#ifdef __x86_64__
    rdpid %rcx
    mov $7, %eax
    xor %ecx, %ecx
    cpuid
    test $1, %ebx                  /* FSGSBASE */
    jz fail
    rdgsbase %r8
    lea saved(%rip), %rax
    wrgsbase %rax
    rdgsbase %r9
    cmp %rax, %r9
    jne fail
    movl $0x12345678, %gs:0
    wrgsbase %r8
    cmpl $0x12345678, saved(%rip)
    jne fail
    mov $7, %eax
    mov $1, %ecx
    cpuid
    test $0x80, %eax              /* CMPccXADD */
    jz fail
    mov $42, %eax
    mov $5, %edx
    mov %rax, saved(%rip)
    cmpzxadd %rdx, %rax, saved(%rip)
    cmp $42, %rax
    jne fail
    cmpq $47, saved(%rip)
    jne fail
    mov $60, %eax
    xor %edi, %edi
    syscall
#else
    rdpid %ecx
    lea saved, %eax
    .byte 0xf0, 0x82, 0x00, 1   /* lock add byte ptr [eax], 1 */
    cmpb $48, saved
    jne fail
    mov $23, %eax
    .byte 0x82, 0xc0, 9         /* add al, 9 */
    cmp $32, %eax
    jne fail
    mov %ds, pointer+4
    les pointer, %eax
    cmp $0x12345678, %eax
    jne fail
    lds pointer, %eax
    cmp $0x12345678, %eax
    jne fail
    .macro adjust op, input, flags_in, result, flags_out, mask
    mov $\input, %eax
    pushl $\flags_in
    popfl
    \op
    pushfl
    pop %edx
    and $\mask, %edx
    cmp $\flags_out, %edx
    jne fail
    cmp $\result, %eax
    jne fail
    .endm
    adjust daa,  0x1234129a, 2,    0x12341200, 0x55, 0xd5
    adjust das,  0x12341202, 0x12, 0x123412fc, 0x95, 0xd5
    adjust aaa,  0x123412fa, 2,    0x12341400, 0x11, 0x11
    adjust aas,  0x12341200, 0x12, 0x1234100a, 0x11, 0x11
    adjust aam,  0x12340547, 0x12, 0x12340701, 0,    0xc4
    adjust aad,  0x12340407, 0x12, 0x1234002f, 0,    0xc4
    adjust salc, 0x12340407, 3,    0x123404ff, 1,    1
    mov $-7, %eax
    bound %eax, bounds
    mov $1, %eax
    xor %ebx, %ebx
    int $0x80
#endif

fail:
#ifdef __x86_64__
    mov $60, %eax
    mov $1, %edi
    syscall
#else
    mov $1, %eax
    mov $1, %ebx
    int $0x80
#endif
.bss
.balign 64
saved: .skip 864
.data
pointer: .long 0x12345678
         .word 0
bounds:  .long -9, 7
.section .rodata
.balign 32
polynomial: .quad 3, 0x8000000000000000, -1, -1
legacy_product: .quad 0x8000000000000000, 0x43, -1, -1
vex_product: .quad 15, 0, 0, 0
coefficients: .quad 0x87, 5
    .byte 0
unaligned_coefficients: .quad 0x87, 5
over_i16: .tfloat 32767.5
over_i32: .tfloat 2147483647.5
under_i16: .tfloat -32769.5
inexact: .tfloat 1.5
over_bcd: .tfloat 999999999999999999.5
.section .note.GNU-stack,"",@progbits
