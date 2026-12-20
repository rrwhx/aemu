    .text
    .globl _start
    .option norvc
_start:
    csrci mstatus, 8
    la t0, illegal
    csrw mtvec, t0
    li s1, 0
    li t0, 0x6600            /* Enable FP and vector state. */
    csrs mstatus, t0
    la t0, data
    li t1, 3
    li t2, 9
    .option push
    .option arch,+zacas,+zabha,+zfh
    amocas.d t1, t2, (t0)
    amoadd.b t2, t1, (t0)
    fcvt.h.w ft0, t1
    .option pop
    csrr t1, 0x14d           /* stimecmp, even with STCE clear, in M mode */
#ifdef DISABLED
    li t0, 4
    bne s1, t0, fail
#else
    bnez s1, fail
    ld t2, 0(t0)
    li t3, 12
    bne t2, t3, fail
    li t1, 0x10000         /* Allow a running board to poll the monitor before arming. */
1:  addi t1, t1, -1
    bnez t1, 1b
    li t1, 1 << 63
    csrs menvcfg, t1
    csrw 0x14d, zero
    csrr t0, mip
    andi t0, t0, 32
    beqz t0, fail
    rdtime t0
    addi t0, t0, 512
    csrw 0x14d, t0
    li t2, 32
    csrw mie, t2
    csrr t1, mip
    and t1, t1, t2
    bnez t1, fail
check_state:
    wfi
    csrr t1, mip
    and t1, t1, t2
    beqz t1, fail
    rdtime t1
    bltu t1, t0, fail
    li t0, -1
    csrw 0x14d, t0
    csrr t1, mip
    and t1, t1, t2
    bnez t1, fail
#endif
    li a0, 'K'
    j report
illegal:
    csrr t3, mcause
    li t4, 2
    bne t3, t4, fail
    csrr t3, mepc
    addi t3, t3, 4
    csrw mepc, t3
    addi s1, s1, 1
    mret
fail:
    li a0, 'F'
report:
    li t0, 0x10000000
    sb a0, 0(t0)
    li t0, 0x100d0014
    li t1, 0x3c00
    sw t1, 0(t0)
    .data
    .balign 8
data:
    .dword 3
    .section .note.GNU-stack,"",@progbits
