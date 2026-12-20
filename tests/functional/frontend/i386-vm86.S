/* SPDX-License-Identifier: GPL-2.0-or-later */
    .text
    .globl _start
    .code32
_start:
    mov $166, %eax
    xor %ebx, %ebx
    int $0x80                   /* VM86_PLUS_INSTALL_CHECK */
    test %eax, %eax
    jne fail
    mov $1, %ebx
    xor %ecx, %ecx
    mov $166, %eax
    int $0x80
    cmp $-14, %eax
    jne fail
    movl $(0x1000+guest-_start), frame+48
    movl $0x1000, frame+52
    movl $2, frame+56
    movl $5, frame+92
    movl $0x1234, frame+24
    mov $frame, %ecx
    mov $166, %eax
    int $0x80
    cmp $0x306, %eax            /* VM86_TRAP for INT3 */
    jne fail
    cmpl $0x1235, frame+24
    jne fail
    cmpl $(0x1000+after_int3-_start), frame+48
    jne fail
    movb $0x20, frame+97        /* reflect #GP to the monitor */
#ifdef TEST_VM86OLD
    mov $frame, %ebx
    mov $113, %eax
#else
    mov $166, %eax
#endif
    int $0x80
    cmp $0xd02, %eax
    jne fail
    xor %ebx, %ebx
    jmp exit
fail:
    mov $1, %ebx
exit:
    mov $1, %eax
    int $0x80

    .code16
guest:
    inc %ax
    int3
after_int3:
    hlt
    .bss
    .balign 4
frame:
    .space 196
    .section .note.GNU-stack,"",@progbits
