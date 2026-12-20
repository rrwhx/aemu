    .text
    .globl _start
_start:
    b start
    nop
    .quad 0x80000
    .quad image_end - _start
    .quad 0xa
    .quad 0, 0, 0
    .ascii "ARM\x64"
    .word 0
start:
    adr x5, vectors
    msr vbar_el1,x5
    isb
    mov x1,#1
    mov x7,#0x10000
1:  subs x7,x7,#1
    b.ne 1b
probe:
    PROBE
    b .
    .balign 2048
vectors:
    .space 0x200
handler:
    mrs x3, elr_el1
    mrs x4, esr_el1
    b .
image_end:
