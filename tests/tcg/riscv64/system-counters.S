    .text
    .globl _start
_start:
    la t0, trap
    csrw mtvec, t0

    /* WARL exposes only the fixed cycle and retirement inhibit bits. */
    li t0, -1
    csrw mcountinhibit, t0
    csrr t1, mcountinhibit
    li t0, 5
    bne t0, t1, fail

    li t0, 123
    csrw mcycle, t0
    csrw minstret, t0
    rdcycle t1
    rdinstret t2
    bne t1, t0, fail
    bne t2, t0, fail
    csrr t1, mcycle
    csrr t2, minstret
    bne t1, t0, fail
    bne t2, t0, fail

    /* The instruction clearing the inhibit bits retires under the old mask. */
    csrw mcountinhibit, zero
    rdinstret t1
    bne t1, t0, fail

    /* Writes take precedence over the increment for the writing instruction. */
    li t0, 256
    csrw minstret, t0
    rdinstret t1
    bne t1, t0, fail
    rdinstret t2
    addi t0, t0, 2
    bne t2, t0, fail

    /* Observe a cycle increment independently of the instret delta. */
    rdcycle t3
    rdcycle t4
    sub t4, t4, t3
    beqz t4, fail
    slli t4, t4, 1
    li t0, 456
    csrw mcycle, t0
    rdcycle t1
    bne t1, t0, fail
    csrr t2, mcycle
    add t0, t0, t4
    bne t2, t0, fail

    rdinstret t0
    csrsi mcountinhibit, 4
    rdinstret t1
    addi t0, t0, 2
    bne t1, t0, fail

    /* With -icount, MTIP changes when the instruction-driven time reaches MTIMECMP. */
    csrci mstatus, 8
    li t4, 0x02004000
    rdtime t3
    addi t3, t3, 32
    sd t3, 0(t4)
timer_wait:
    rdtime t0
    csrr t1, mip
    andi t1, t1, 0x80
    rdtime t2
    bltu t0, t3, timer_before_deadline
    beqz t1, fail
    j timer_done
timer_before_deadline:
    bgeu t2, t3, timer_wait
    bnez t1, fail
    j timer_wait
timer_done:
    li t0, -1
    sd t0, 0(t4)
    csrr t1, mip
    andi t1, t1, 0x80
    bnez t1, fail

    /* A probe of an unimplemented counter raises a guest exception. */
    li s0, 0
probe:
    csrr t0, mhpmcounter3
    beqz s0, fail
    la t1, success
    j report

    .balign 4
trap:
    csrr t0, mcause
    li t1, 2
    bne t0, t1, fail
    csrr t0, mepc
    la t1, probe
    bne t0, t1, fail
    addi t0, t0, 4
    csrw mepc, t0
    li s0, 1
    mret

fail:
    la t1, failure
report:
    li t0, 0x10000000
1:
    lbu t2, 0(t1)
    beqz t2, 2f
    sb t2, 0(t0)
    addi t1, t1, 1
    j 1b
2:
    li t0, 0x100d0014
    li t1, 0x3c00
    sw t1, 0(t0)

    .section .rodata
success:
    .asciz "AEMU_FIXED_COUNTERS_OK\n"
failure:
    .asciz "AEMU_FIXED_COUNTERS_FAILED\n"
