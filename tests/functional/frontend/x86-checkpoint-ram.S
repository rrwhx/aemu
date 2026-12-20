    .text
    .globl _start
_start:
    /* Replace the firmware's ACPI page with a sparse checkpoint zero page. */
    cld
    xor %eax, %eax
    mov $0xe0000, %edi
    mov $1024, %ecx
    rep stosl

    /* Allow the console poll to pause the guest both before and after restore. */
    mov $50000, %ecx
1:  dec %ecx
    jnz 1b
    mov $0x604, %dx
    mov $0x3400, %ax
    outw %ax, %dx
    hlt
    .section .note.GNU-stack,"",@progbits
