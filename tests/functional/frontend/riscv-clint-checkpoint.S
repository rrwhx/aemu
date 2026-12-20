    .text
    .globl _start
_start:
    csrci mstatus, 8
    li s0, 0x0200bff8
    li s1, 0x02004000
    li s2, 0x02000000
    li s3, 0x300000000
    sd s3, 0(s0)
    li t0, 20000
    add s3, s3, t0
    sd s3, 0(s1)
    li t0, 1
    sw t0, 0(s2)
    li t0, 128
    csrw mie, t0
    wfi

    li a0, 'F'
    ld t0, 0(s1)
    bne t0, s3, report
    rdtime t0
    bltu t0, s3, report
    lw t0, 0(s2)
    li t1, 1
    bne t0, t1, report
    csrr t0, mip
    andi t0, t0, 136
    li t1, 136
    bne t0, t1, report
    li a0, 'K'
report:
    li t0, 0x10000000
    sb a0, 0(t0)
    li t0, 0x100d0014
    li t1, 0x3c00
    sw t1, 0(t0)
    .section .note.GNU-stack,"",@progbits
