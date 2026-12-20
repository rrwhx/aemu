/* Vector configuration, precise restart and fault-only-first memory access. */
    .option norelax
    .text
    .globl _start
_start:
    csrr t0, vlenb
    li t1, 16
    bltu t0, t1, fail
    vsetvli t2, zero, e8, mf4, tu, mu
    srli t1, t0, 2
    bne t2, t1, fail
    csrr t3, vl
    bne t3, t2, fail
    li t1, 3
    li t2, 16                      /* e32,m1 */
    vsetvl t3, t1, t2
    bne t3, t1, fail
    csrr t3, vtype
    bne t3, t2, fail

    /* All reserved vtype bits are checked, including XLEN-1. */
    li t1, 1
    slli t1, t1, 40
    vsetvl t2, t0, t1
    bnez t2, fail
    csrr t2, vtype
    li t1, 1
    slli t1, t1, 63
    bne t2, t1, fail

    vsetivli t0, 4, e16, m1, tu, mu
    li t1, 4
    bne t0, t1, fail
    li t1, 0x55
    vmv.v.x v8, t1
    vmv.v.i v12, 3
    csrwi vstart, 2
    vadd.vi v8, v12, 5
    csrr t1, vstart
    bnez t1, fail
    la t0, buffer
    vse16.v v8, (t0)
    ld t1, (t0)
    li t2, 0x0008000800550055
    bne t1, t2, fail

    /* Mark the following page inaccessible. Only two elements can be loaded
       from this unit-stride segment before the guard page suppresses a fault. */
    la a0, guard
    li a1, 4096
    li a2, 0
    li a7, 226  /* mprotect */
    ecall
    bnez a0, fail
    la t0, guard
    addi t0, t0, -8
    li t1, 0x1122334455667788
    sd t1, (t0)
    vsetivli t1, 4, e16, m1, tu, mu
    vlseg2e16ff.v v8, (t0)
    csrr t1, vl
    li t2, 2
    bne t1, t2, fail
    csrr t1, vstart
    bnez t1, fail
    la t0, buffer
    vsseg2e16.v v8, (t0)
    ld t1, (t0)
    li t2, 0x1122334455667788
    bne t1, t2, fail

    /* Element widths are independent from the indexed addresses. */
    vsetivli t0, 2, e32, m1, tu, mu
    la t0, buffer
    addi t3, t0, 64
    li t2, 4
    sh t2, (t3)
    vle8.v v16, (t3)
    vluxei8.v v12, (t0), v16
    vse32.v v12, (t0)
    ld t1, (t0)
    li t2, 0x5566778811223344
    bne t1, t2, fail

    /* Exercise every byte in an eight-register group, including vstart
       values beyond the default VLEN's writable range. */
    vsetvli t1, zero, e8, m8, tu, mu
    csrr t2, vlenb
    slli t2, t2, 3
    bne t1, t2, fail
    vmv.v.i v8, 7
    vmv.v.i v16, 9
    vmv.v.i v24, 5
    srli t2, t1, 1
    csrw vstart, t2
    vadd.vv v24, v8, v16
    csrr t3, vstart
    bnez t3, fail
    la t0, buffer
    vse8.v v24, (t0)
    add t1, t0, t1
    add t2, t0, t2
    li t4, 5
1:  lbu t3, (t0)
    bne t3, t4, fail
    addi t0, t0, 1
    bne t0, t2, 1b
    li t4, 16
2:  lbu t3, (t0)
    bne t3, t4, fail
    addi t0, t0, 1
    bne t0, t1, 2b
    li a0, 0
    j done
fail:
    li a0, 1
done:
    li a7, 93
    ecall

    .bss
    .balign 4096
buffer:
    .space 4096
guard:
    .space 4096
