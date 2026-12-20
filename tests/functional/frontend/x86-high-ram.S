/* Check the E820 RAM split and use the first and last pages above 4 GiB. */
    .text
    .globl _start
_start:
    cmpb $4, 0x1e8(%esi)
    jne fail
    lea 0x2d0 + 2 * 20(%esi), %ebx
    cmpl $0x100000, 0(%ebx)
    jne fail
    cmpl $0xbff00000, 8(%ebx)
    jne fail
    cmpl $1, 16(%ebx)
    jne fail
    add $20, %ebx
    cmpl $0, 0(%ebx)
    jne fail
    cmpl $1, 4(%ebx)
    jne fail
    cmpl $1, 16(%ebx)
    jne fail

    /* The command line is the requested RAM size in GiB. */
    mov 0x228(%esi), %edi
    xor %eax, %eax
1:  movzbl (%edi), %ecx
    test %ecx, %ecx
    jz 2f
    imul $10, %eax, %eax
    lea -'0'(%eax, %ecx), %eax
    inc %edi
    jmp 1b
2:  sub $3, %eax
    mov %eax, %edx
    shl $30, %eax
    shr $2, %edx
    cmp %eax, 8(%ebx)
    jne fail
    cmp %edx, 12(%ebx)
    jne fail

    /* Map two 2 MiB pages in the MMIO hole's virtual address range. */
    movl $0x83, high_pd
    movl $1, high_pd + 4
    sub $0x200000, %eax
    sbb $0, %edx
    inc %edx
    or $0x83, %eax
    mov %eax, high_pd + 8
    mov %edx, high_pd + 12

#ifdef __x86_64__
    mov %cr3, %rax
    mov (%rax), %rax
    and $-4096, %rax
    cmpq $0, 24(%rax)
    jne fail
    lea high_pd(%rip), %rdx
    or $3, %rdx
    mov %rdx, 24(%rax)
#else
    movl $0x83, low_pd
    mov $low_pd + 1, %eax
    mov %eax, pdpt
    mov $high_pd + 1, %eax
    mov %eax, pdpt + 24
    mov %cr4, %eax
    or $32, %eax
    mov %eax, %cr4
    mov $pdpt, %eax
    mov %eax, %cr3
    mov %cr0, %eax
    or $0x80000000, %eax
    mov %eax, %cr0
#endif

    mov $0xc0000000, %edi
    movl $0x13579bdf, (%edi)
    movl $0x2468ace0, 0x3ffffc(%edi)
    /* Give the monitor a poll before the checkpoint breakpoint. */
    mov $10000, %ecx
3:  dec %ecx
    jnz 3b
    .globl check_high_ram
check_high_ram:
    cmpl $0x13579bdf, (%edi)
    jne fail
    cmpl $0x2468ace0, 0x3ffffc(%edi)
    jne fail
    mov $'K', %al
    jmp report
fail:
    mov $'F', %al
report:
    mov $0x3f8, %dx
    outb %al, %dx
    mov $0x604, %dx
    mov $0x3400, %ax
    outw %ax, %dx
    hlt

    .bss
    .balign 4096
high_pd:
    .skip 4096
#ifndef __x86_64__
low_pd:
    .skip 4096
pdpt:
    .skip 32
#endif
    .section .note.GNU-stack,"",@progbits
