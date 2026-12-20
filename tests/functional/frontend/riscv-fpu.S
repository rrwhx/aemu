    .globl _start
_start:
    li t0, 0x3ff8000000000000
    fmv.d.x f0, t0
    li a0, 0
    li a7, 93
    ecall
    .section .note.GNU-stack,"",@progbits
