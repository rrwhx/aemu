/* Direct-boot test image. The monitor saves the guest during the loop. */
.text
.globl _start
_start:
    mov $1, %eax
    cpuid
    test $0x08000000, %ecx          /* OSXSAVE follows CR4. */
    jnz failed
    mov %cr4, %rax
    or $0x40200, %rax
    mov %rax, %cr4
    xor %ecx, %ecx
    xor %edx, %edx
    mov $7, %eax
    xsetbv
    vpcmpeqd %ymm15, %ymm15, %ymm15

    mov $50000, %ecx
1:  dec %ecx
    jnz 1b

    xgetbv
    cmp $7, %eax
    jne failed
    mov $1, %eax
    cpuid
    test $0x08000000, %ecx
    jz failed
    and $0x02000002, %ecx          /* AES-NI and PCLMULQDQ. */
    cmp $0x02000002, %ecx
    jne failed
    vpmovmskb %ymm15, %eax
    cmp $-1, %eax
    jne failed
    pxor %xmm0, %xmm0
    aesenclast %xmm0, %xmm0
    movd %xmm0, %eax
    cmp $0x63636363, %eax
    jne failed
    mov $3, %eax
    movd %eax, %xmm0
    pclmulqdq $0, %xmm0, %xmm0
    movd %xmm0, %eax
    cmp $5, %eax
    jne failed
    mov $'K', %al
    jmp done
failed:
    mov $'F', %al
done:
    mov $0x3f8, %dx
    outb %al, %dx
    mov $0x604, %dx
    mov $0x3400, %ax
    outw %ax, %dx
    hlt
.section .note.GNU-stack,"",@progbits
