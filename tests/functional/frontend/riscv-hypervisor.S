    .option arch, +h,+svinval,+v
    .option norvc
    .text
    .globl _start
_start:
    la t0, trap
    csrw mtvec, t0
    li s0, 0
    /* Permit S and VS accesses through PMP. */
    li t0, -1
    csrw pmpaddr0, t0
    li t0, 15
    csrw pmpcfg0, t0

    /* Sv39x4: GPA 0 and GPA 2 GiB alias the same physical gigapage. */
    la t0, root
    li t1, 0x200000df
    sd t1, 0(t0)
    sd t1, 16(t0)
    srli t1, t0, 12
    li t2, 8 << 60
    or t1, t1, t2
    csrw hgatp, t1
    hfence.gvma
    hfence.vvma
    sfence.w.inval
    sinval.vma x0, x0
    hinval.gvma x0, x0
    hinval.vvma x0, x0
    sfence.inval.ir
    la t0, datum
    li t1, 0x80000000
    sub t0, t0, t1
    li t1, 0x98765
    hsv.d t1, (t0)
    hlv.d t2, (t0)
    bne t1, t2, fail
    hlvx.wu t2, (t0)
    bne t1, t2, fail
    la t0, datum
    ld t2, (t0)
    bne t1, t2, fail
    li t0, 1 << 63
    csrs menvcfg, t0
    csrs henvcfg, t0
    li t0, 1000
    csrw htimedelta, t0
    rdtime t1
    csrw 0x24d, t1             /* vstimecmp */
    csrr t1, mip
    andi t1, t1, 64
    beqz t1, fail
    li t0, -1
    csrw 0x24d, t0
    csrr t1, mip
    andi t1, t1, 64
    bnez t1, fail

    li s0, 1
    li s1, 0
    li t0, 0x6600              /* Start with FP and vectors off in HS. */
    csrc mstatus, t0
    li t0, 0x2200              /* VS has both facilities in Initial state. */
    csrs vsstatus, t0
    la t0, guest
    csrw mepc, t0
    li t0, (1 << 39) | (1 << 11)
    csrs mstatus, t0
    mret
guest:
    li t0, 0x10000             /* Let the monitor install its VS-mode breakpoint. */
1:  addi t0, t0, -1
    bnez t0, 1b
check_state:
    la t0, datum
    li t1, 0x80000000
    sub t0, t0, t1
    ld t2, (t0)
    li t1, 0x98765
    bne t1, t2, fail
blocked_fp:
    fmv.d.x ft0, zero
blocked_vector:
    vsetvli t0, zero, e8, m1, tu, mu
    li t0, 2
    bne s1, t0, fail
    fmv.d.x ft0, zero
    vsetvli t0, zero, e8, m1, tu, mu
    vid.v v8
    li t3, 73
    ecall
    j fail
trap:
    beqz s0, fail
    csrr t0, mcause
    li t1, 2
    beq t0, t1, blocked
    li t1, 10                  /* ECALL from VS */
    bne t0, t1, fail
    li t1, 73
    bne t1, t3, fail
    csrr t0, htimedelta
    li t1, 1000
    bne t0, t1, fail
    csrr t0, 0x24d
    li t1, -1
    bne t0, t1, fail
    li t1, 0x6600              /* FP and vector writes dirty both contexts. */
    csrr t0, vsstatus
    and t0, t0, t1
    bne t0, t1, fail
    csrr t0, mstatus
    and t0, t0, t1
    bne t0, t1, fail
    li a0, 'K'
    j report
blocked:
    csrr t0, mepc
    la t1, blocked_fp
    beqz s1, 2f
    li t2, 1
    bne s1, t2, fail
    la t1, blocked_vector
    li t2, 0x2200
    csrs mstatus, t2
2:  bne t0, t1, fail
    addi s1, s1, 1
    addi t0, t0, 4
    csrw mepc, t0
    mret
fail:
    li a0, 'F'
report:
    li t0, 0x10000000
    sb a0, 0(t0)
#ifdef QEMU_VIRT
    li t0, 0x100000
    li t1, 0x5555
#else
    li t0, 0x100d0014
    li t1, 0x3c00
#endif
    sw t1, 0(t0)
1:  wfi
    j 1b
    .bss
    .balign 16384
root:
    .space 16384
datum:
    .space 8
    .section .note.GNU-stack,"",@progbits
