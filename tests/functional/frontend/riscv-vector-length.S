    .option arch, +a,+v
    .option norvc
    .text
    .globl _start
_start:
    la t0, fail
    csrw mtvec, t0
    li t0, 0x2200              /* mstatus.FS and VS = Initial */
    csrs mstatus, t0
    vsetvli s0, zero, e8, m1, tu, mu
    vid.v v8
    li t0, 0x10000             /* Allow the monitor to set the breakpoint. */
1:  addi t0, t0, -1
    bnez t0, 1b
check_state:
    li t0, VLEN / 8
    bne s0, t0, fail
    csrr t1, vlenb
    bne t1, t0, fail
    addi t1, t0, -1
    vslidedown.vx v9, v8, t1
    vmv.x.s t2, v9
    bne t1, t2, fail
    /* With half-AVL enabled, ceil((VLMAX + 1) / 2) elements are active. */
    addi t1, t0, 1
    vsetvli t2, t1, e8, m1, tu, mu
    srli t0, t0, 1
    addi t0, t0, 1
    bne t2, t0, fail
    la t0, data
    addi t0, t0, 1            /* Zama16b keeps this word inside one granule. */
    li t2, 13
    amoadd.w t1, t2, (t0)
    bnez t1, fail
    lw t1, 0(t0)
    bne t1, t2, fail
    csrrw t1, 0x15, zero      /* Zkr seed: check ES16, not the entropy. */
    srli t1, t1, 30
    li t2, 2
    bne t1, t2, fail
    vsetivli zero, 1, e8, m1, tu, mu
    vmv.v.i v4, 5
    vmv.v.i v5, 2
    .insn r 0x57, 2, 0x2b, x6, x5, x4  /* vabd.vv v6, v4, v5 */
    vmv.x.s t0, v6
    li t1, 3
    bne t0, t1, fail
    li t0, 0x108              /* Zvfbfa: ALTFMT=1, SEW=16, LMUL=1 */
    li t1, 1
    vsetvl t2, t1, t0
    bne t2, t1, fail
    li t0, 0x3f80             /* bfloat16 1.0 */
    vmv.v.x v4, t0
    vfadd.vv v6, v4, v4
    vmv.x.s t1, v6
    li t0, 0x4000
    bne t0, t1, fail
    li a0, 'K'
    j report
    .balign 4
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
    .balign 16
data:
    .space 16
    .section .note.GNU-stack,"",@progbits
