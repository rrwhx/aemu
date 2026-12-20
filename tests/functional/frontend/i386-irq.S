    .text
    .globl _start
_start:
    cli
    mov $stack_end, %esp
    mov $timer_irq, %eax
    movw %ax, idt + 8 * 0x20
    movw $16, idt + 8 * 0x20 + 2
    movw $0x8e00, idt + 8 * 0x20 + 4
    shr $16, %eax
    movw %ax, idt + 8 * 0x20 + 6
    lidt idtr

    /* Remap the master PIC to vector 0x20 and unmask just the PIT. */
    mov $0x11, %al
    outb %al, $0x20
    mov $0x20, %al
    outb %al, $0x21
    mov $4, %al
    outb %al, $0x21
    mov $1, %al
    outb %al, $0x21
    mov $0xfe, %al
    outb %al, $0x21

    /* Arrange a pending one-shot IRQ before STI. */
    mov $0x30, %al
    outb %al, $0x43
    mov $1, %al
    outb %al, $0x40
    xor %eax, %eax
    outb %al, $0x40
    mov $8192, %ecx
1:  dec %ecx
    jnz 1b

    sti
    movb $1, marker
    hlt
    jmp fail
timer_irq:
    cmpb $1, marker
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

    .data
idtr:
    .short 8 * 256 - 1
    .long idt

    .bss
    .balign 8
idt:
    .space 8 * 256
marker:
    .byte 0
    .balign 16
    .space 4096
stack_end:
    .section .note.GNU-stack,"",@progbits
