.section .text.entry, "ax"
.globl _start
.globl poweroff
_start:
#if defined(__aarch64__)
    b 1f
    nop
    .quad 0x80000, stack_top - _start, 0xa
    .quad 0, 0, 0
    .ascii "ARM\x64"
    .word 0
1:  adr x1, stack_top
    mov sp, x1
    bl guest_main
poweroff:
    mov w0, #8
    movk w0, #0x8400, lsl #16
    hvc #0
#elif defined(__riscv)
    lla sp, stack_top
    call guest_main
poweroff:
    li t0, 0x100d0014
    li t1, 0x3c00
    sw t1, 0(t0)
#elif defined(__loongarch__)
    la.local $sp, stack_top
    bl guest_main
poweroff:
    li.d $t0, 0x100d0014
    li.w $t1, 0x3c00
    st.w $t1, $t0, 0
#else
    mov $stack_top, %esp
    call guest_main
poweroff:
    mov $0x604, %dx
    mov $0x3400, %ax
    outw %ax, %dx
#endif
.section .note.GNU-stack, "", %progbits
