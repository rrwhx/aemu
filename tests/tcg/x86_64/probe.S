/* No libc or IFUNC dispatch: run the same architectural probes at each level. */
.text
.globl _start
_start:
    mov %cs, %eax
    lar %eax, %ecx
    jnz failed
    test $0x800, %ecx              /* executable code segment */
    jz failed
    lsl %eax, %ecx
    jnz failed
    cmp $-1, %ecx
    jne failed
    verr %ax
    jnz failed
    verw %ax
    jz failed
    mov %ss, %eax
    verw %ax
    jnz failed
    mov %ax, pointer+8(%rip)
    /* GNU as has no AT&T syntax for the REX.W forms. */
    .byte 0x48,0x0f,0xb2,0x0d      /* lss pointer(%rip), %rcx */
    .long pointer - . - 4
    cmp $0x42, %ecx
    jne failed
    movw $0, pointer+8(%rip)
    .byte 0x48,0x0f,0xb4,0x0d      /* lfs pointer(%rip), %rcx */
    .long pointer - . - 4
    .byte 0x48,0x0f,0xb5,0x0d      /* lgs pointer(%rip), %rcx */
    .long pointer - . - 4
    cmp $0x42, %ecx
    jne failed
    stmxcsr scratch(%rip)
    cmpl $0x1f80, scratch(%rip)
    jne failed
    ldmxcsr scratch(%rip)
    mov $0x29, %eax
    movnti %eax, scratch(%rip)
    sfence
    lfence
    mfence
    cmpl $0x29, scratch(%rip)
    jne failed
    fld1
    movq %mm0, %mm1
    emms
    mov $0x4658, %eax
    movd %eax, %xmm15
    fxsave64 saved(%rip)
    cmpb $0, saved+4(%rip)
    jne failed
    pxor %xmm15, %xmm15
    fxrstor64 saved(%rip)
    movd %xmm15, %eax
    cmp $0x4658, %eax
    jne failed
    fninit
    mov $1, %eax
    cpuid
    and $0x07808101, %edx          /* FPU, CX8, CMOV, MMX, FXSR, SSE, SSE2 */
    cmp $0x07808101, %edx
    jne failed
    mov %ecx, %r8d
    and $0x00982201, %ecx          /* SSE3, SSSE3, CX16, SSE4.1/4.2, POPCNT */
#if LEVEL >= 2
    cmp $0x00982201, %ecx
#else
    test %ecx, %ecx
#endif
    jne failed
#if LEVEL >= 2
    xor %eax, %eax
    mov $1, %edx
    crc32b %dl, %eax
    cmp $0xf26b8303, %eax
    jne failed
    fld1
    fisttpl scratch(%rip)
    cmpl $1, scratch(%rip)
    jne failed
    mov $0xf0, %eax
    popcnt %eax, %edx
    cmp $4, %edx
    jne failed
    xor %eax, %eax
    xor %edx, %edx
    mov $0x56, %ebx
    mov $0x78, %ecx
    lock cmpxchg16b pair(%rip)
    jnz failed
    cmpq $0x56, pair(%rip)
    jne failed
    cmpq $0x78, pair+8(%rip)
    jne failed
    xor %eax, %eax
    xor %edx, %edx
    mov $0x99, %ebx
    mov $0xaa, %ecx
    lock cmpxchg16b pair(%rip)
    jz failed
    cmp $0x56, %rax
    jne failed
    cmp $0x78, %rdx
    jne failed
    cmpq $0x56, pair(%rip)
    jne failed
    cmpq $0x78, pair+8(%rip)
    jne failed
#endif
    and $0x3c401000, %r8d          /* XSAVE, OSXSAVE, AVX, FMA, MOVBE, F16C */
#if LEVEL >= 3
    cmp $0x3c401000, %r8d
#else
    test %r8d, %r8d
#endif
    jne failed
    mov $0x80000001, %eax
    cpuid
    and $0x21, %ecx
#if LEVEL == 3
    mov $0x12345678, %eax
    movbe %eax, scratch(%rip)
    cmpl $0x78563412, scratch(%rip)
    jne failed
    movbe scratch(%rip), %edx
    cmp %eax, %edx
    jne failed
    lzcntq %rdx, %rax
    cmp $35, %eax
    jne failed
    mov $8, %eax
    mov $7, %edx
    mulx %rax, %rsi, %rdi
    test %rdi, %rdi
    jnz failed
    cmp $56, %rsi
    jne failed
    cmp $0x21, %ecx
    jne failed
    mov $0xc0, %eax
    tzcnt %eax, %edx
    jc failed
    cmp $6, %edx
    jne failed
    xor %edi, %edi
    lzcntq %rdi, %rdx
    jnc failed
    cmp $64, %rdx
    jne failed
    blsr %eax, %edx
    jc failed
    cmp $0x80, %edx
    jne failed
    blsmsk %eax, %edx
    jc failed
    cmp $0x7f, %edx
    jne failed
    blsi %eax, %edx
    jnc failed
    cmp $0x40, %edx
    jne failed
    mov $0x404, %esi
    bextr %rsi, %rax, %rdx
    cmp $12, %rdx
    jne failed
    mov $7, %esi
    bzhi %esi, %eax, %edx
    jc failed
    cmp $0x40, %edx
    jne failed
    mov $32, %esi
    bzhi %esi, %eax, %edx
    jnc failed
    cmp %eax, %edx
    jne failed
    mov $0x30, %esi
    andn %eax, %esi, %edx
    cmp %eax, %edx
    jne failed
    mov $0xa0, %esi
    pext %esi, %eax, %edx
    cmp $2, %edx
    jne failed
    pdep %esi, %edx, %edx
    cmp $0x80, %edx
    jne failed
    mov $35, %esi
    shlx %esi, %eax, %edx
    cmp $0x600, %edx
    jne failed
    shrx %esi, %eax, %edx
    cmp $0x18, %edx
    jne failed
    mov $-192, %rax
    sarx %rsi, %rax, %rdx
    cmp $-1, %rdx
    jne failed
    mov $0x12345678, %eax
    rorx $8, %eax, %edx
    cmp $0x78123456, %edx
#elif LEVEL == 2
    cmp $1, %ecx
#else
    test %ecx, %ecx
#endif
    jne failed
#if LEVEL == 3
    vstmxcsr scratch(%rip)
    vldmxcsr scratch(%rip)
    vpcmpeqd %ymm12, %ymm12, %ymm12
    vzeroupper
    vpmovmskb %ymm12, %eax
    cmp $0xffff, %eax
    jne failed
    vzeroall
    vpmovmskb %ymm12, %eax
    test %eax, %eax
    jne failed
    mov $7, %eax
    xor %ecx, %ecx
    cpuid
    and $0x128, %ebx               /* BMI1, AVX2, BMI2 */
    cmp $0x128, %ebx
    jne failed
    xor %ecx, %ecx
    xgetbv
    cmp $7, %eax
    jne failed
    test %edx, %edx
    jne failed
    mov $0xd, %eax
    xor %ecx, %ecx
    cpuid
    cmp $832, %ebx
    jne failed
    mov $0xd, %eax
    mov $2, %ecx
    cpuid
    cmp $256, %eax
    jne failed
    cmp $576, %ebx
    jne failed
    mov $7, %eax
    xor %edx, %edx
    vpcmpeqd %ymm12, %ymm12, %ymm12
    fld1
    xsave64 saved(%rip)
    vzeroall
    fninit
    xrstor64 saved(%rip)
    vpmovmskb %ymm12, %eax
    cmp $-1, %eax
    jne failed
    fistpl scratch(%rip)
    cmpl $1, scratch(%rip)
    jne failed
    /* Restore the initial YMM state without changing the legacy XMM lanes. */
    vpcmpeqd %ymm12, %ymm12, %ymm12
    movq $0, saved+512(%rip)
    mov $4, %eax
    xrstor64 saved(%rip)
    vpmovmskb %ymm12, %eax
    cmp $0xffff, %eax
    jne failed
    movdqu needle(%rip), %xmm1
    movdqu haystack(%rip), %xmm2
    mov $-1, %eax
    mov $6, %edx
    vpcmpestri $0x4c, %xmm2, %xmm1
    jnc failed
    cmp $5, %ecx
    jne failed
    /* Infinity times zero with a quiet NaN addend propagates that NaN. */
    ldmxcsr default_mxcsr(%rip)
    mov $0x7f800000, %eax
    movd %eax, %xmm1
    vxorps %xmm2, %xmm2, %xmm2
    mov $0x7fc01234, %eax
    movd %eax, %xmm3
    vfmadd132ss %xmm2, %xmm3, %xmm1
    movd %xmm1, %edx
    cmp %eax, %edx
    jne failed
    stmxcsr scratch(%rip)
    testl $1, scratch(%rip)
    jnz failed
#endif
    xor %edi, %edi
    jmp done
failed:
    mov $1, %edi
done:
    mov $60, %eax
    syscall
.bss
.balign 64
saved: .skip 832
scratch: .skip 8
.balign 16
pair: .skip 16
.data
pointer: .quad 0x42
         .word 0
#if LEVEL == 3
.section .rodata
default_mxcsr: .long 0x1f80
needle: .asciz "a"
        .zero 14
haystack: .asciz "banana"
          .zero 9
#endif
.section .note.GNU-stack,"",@progbits
