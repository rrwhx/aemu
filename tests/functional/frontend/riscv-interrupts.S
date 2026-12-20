    .text
    .globl _start
_start:
    csrci mstatus, 8

#ifdef DUMP_CLOCK_ISA
    /* Emit the cycle counts of the same scalar/vector operations on two
       inputs, followed by the boot DTB. Python checks both clock modes. */
    li t0, 0x600
    csrs mstatus, t0
    .option push
    .option arch,+v,+zbc
    vsetivli t1, 2, e64, m1, ta, ma
    li t0, 0
    li t3, 0x10000000
    li s0, 2
clock_probe:
    vmv.v.x v1, t0
    rdcycle t1
    clmul t2, t0, t0
    vxor.vv v2, v1, v1
    rdcycle t4
    sub t4, t4, t1
    li t5, 8
1:  sb t4, (t3)
    srli t4, t4, 8
    addi t5, t5, -1
    bnez t5, 1b
    li t0, -1
    addi s0, s0, -1
    bnez s0, clock_probe
    .option pop
#elif defined(DUMP_SCALAR_MODEL)
    li t0, 0x10000
1:  addi t0, t0, -1
    bnez t0, 1b
check_state:
    li t3, 0x10000000
    csrr t0, misa
    srli t1, t0, 1              /* B and V, one byte each. */
    andi t1, t1, 1
    sb t1, (t3)
    srli t1, t0, 21
    andi t1, t1, 1
    sb t1, (t3)
    li t1, 8                    /* Sv39, Sv48, Sv57 and one reserved mode. */
1:  slli t0, t1, 60
    csrw satp, t0
    csrr t0, satp
    srli t0, t0, 60
    sb t0, (t3)
    addi t1, t1, 1
    li t0, 12
    bne t1, t0, 1b
    csrw satp, zero
    li t0, 1
    csrw pmpaddr7, t0
    csrr t1, pmpaddr7
    sb t1, (t3)
    csrw pmpaddr8, t0
    csrr t1, pmpaddr8
    sb t1, (t3)
    csrw pmpcfg2, t0             /* R with A=OFF in the ninth region. */
    csrr t1, pmpcfg2
    sb t1, (t3)
#endif
#if defined(DUMP_CLOCK_ISA) || defined(DUMP_SCALAR_MODEL)
    li t5, 0
    addi t0, a1, 4
    addi t1, a1, 8
1:  lbu t4, (t0)
    slli t5, t5, 8
    or t5, t5, t4
    addi t0, t0, 1
    bne t0, t1, 1b
1:  lbu t4, (a1)
    sb t4, (t3)
    addi a1, a1, 1
    addi t5, t5, -1
    bnez t5, 1b
    j poweroff
#endif
    /* Verify that the firmware's CPU description agrees with misa and RVV. */
    li s0, 'V'
    csrr t0, misa
#ifdef TEST_RV64GC
    li t1, (1 << 21) | (1 << 1)
    and t0, t0, t1
    bnez t0, report
    la t0, illegal
    csrw mtvec, t0
    li s1, 0
    li t0, 0x6600          /* Permit floating-point and vector state where supported. */
    csrs mstatus, t0
    .option push
    .option arch,+zba,+zbb,+zbs,+zfa,+zicboz,+v
    sh1add t0, zero, zero
    andn t0, zero, zero
    bset t0, zero, zero
    fli.d ft0, 1.0
    cbo.zero (sp)
    vsetivli t1, 4, e32, m1, ta, ma
    .option pop
    li t0, 6
    bne s1, t0, report
#else
    li t1, 1 << 21
    and t0, t0, t1
    beqz t0, report
    li t0, 0x600
    csrs mstatus, t0
    .option push
    .option arch,+v
    vsetivli t1, 4, e32, m1, ta, ma
    vmv.v.i v1, 7
    vmv.x.s t0, v1
    .option pop
    li t1, 7
    bne t0, t1, report
#endif

    /* Check the ISA string published in the FDT. */
    addi t0, a1, 4
    addi t1, a1, 8
    li t2, 0
1:
    lbu t3, 0(t0)
    slli t2, t2, 8
    or t2, t2, t3
    addi t0, t0, 1
    bne t0, t1, 1b

#ifdef TEST_RVA23
    /* Check the profile's base bit manipulation and the Zbc override. */
    li s0, 'B'
    csrr t0, misa
    andi t0, t0, 2
    beqz t0, report
    csrr t0, menvcfg
    li t0, 3
    .option push
    .option arch,+zbc
    clmul t0, t0, t0
    .option pop
    li t1, 5
    bne t0, t1, report
    addi t0, a1, 8
#endif
    la t3, isa_value
    la t4, isa_value_end
    sub t4, t4, t3
    add t2, t2, a1
    sub t2, t2, t4
2:
    bgtu t0, t2, report
    li t1, 0
3:
    add t5, t0, t1
    lbu t5, 0(t5)
    add t6, t3, t1
    lbu t6, 0(t6)
    bne t5, t6, 4f
    addi t1, t1, 1
    bne t1, t4, 3b
    j 5f
4:
    addi t0, t0, 1
    j 2b
5:

    /* Enable the UART in both PLIC contexts. Mask notification to S. */
    li s0, 'P'
    li t0, 0x0c000004
    li t1, 1
    sw t1, 0(t0)
    li t1, 2
    li t0, 0x0c002000
    sw t1, 0(t0)
    sw t1, 0x80(t0)
    li t3, 0x0c201000
    li t4, 7
    sw t4, 0(t3)

    li t2, 0x10000000
    sb t1, 1(t2)            /* THRE interrupts */
    li t4, 0xa00
    csrr t0, mip
    and t0, t0, t4
    li t5, 0x800           /* MEIP only */
    bne t0, t5, report
    lw t0, 4(t3)           /* Polling S claim ignores the threshold. */
    li t5, 1
    bne t0, t5, report
    csrr t0, mip
    and t0, t0, t4
    bnez t0, report
    sw zero, 0(t3)         /* Still claimed at the gateway. */
    lw t0, 4(t3)
    bnez t0, report
    sw t5, 4(t3)           /* Completion re-pends the asserted input. */
    csrr t0, mip
    and t0, t0, t4
    bne t0, t4, report
    lbu t0, 2(t2)          /* IIR read lowers the THRE interrupt line. */
    lw t0, 4(t3)           /* The queued request can still be claimed. */
    bne t0, t5, report
    sw t5, 4(t3)
    csrr t0, mip
    and t0, t0, t4
    bnez t0, report

    li s0, 'C'
    li t3, 0x02000000
    li t5, 1
    sw t5, 0(t3)
    lw t0, 0(t3)
    bne t0, t5, report
    csrr t0, mip
    andi t0, t0, 8
    beqz t0, report
    sw zero, 0(t3)
    csrr t0, mip
    andi t0, t0, 8
    bnez t0, report

    li t3, 0x02004000
    sw zero, 0(t3)
    ld t0, 0(t3)
    li t5, 0xffffffff00000000
    bne t0, t5, report
    csrr t0, mip
    andi t0, t0, 128
    bnez t0, report
    sw zero, 4(t3)
    csrr t0, mip
    andi t0, t0, 128
    beqz t0, report

    li t4, 0x0200bff8
    li t5, 0x300000000
    sd t5, 0(t4)
    lw t0, 4(t4)
    li t5, 3
    bne t0, t5, report
    rdtime t0
    addi t0, t0, 200
    sd t0, 0(t3)
    csrr t0, mip
    andi t0, t0, 128
    bnez t0, report
    li t0, 128
    csrw mie, t0
    wfi
    csrr t0, mip
    andi t0, t0, 128
    beqz t0, report
    li s0, 'K'

report:
    li t2, 0x10000000
    sb s0, 0(t2)
poweroff:
    li t0, 0x100d0014
    li t1, 0x3c00
    sw t1, 0(t0)
#ifdef TEST_RV64GC
    .balign 4
illegal:
    csrr t0, mcause
    li t1, 2
    bne t0, t1, report
    csrr t0, mepc
    addi t0, t0, 4
    csrw mepc, t0
    addi s1, s1, 1
    mret
#endif
    .section .rodata
isa_value:
#ifdef TEST_RV64GC
    .ascii "rv64imafdc_"
#else
    .ascii "rv64imafdcbv_"
#endif
    .ascii "zicntr_zicsr_zifencei_"
#ifdef TEST_RVA23
    .ascii "zbc_"
#endif
isa_value_end:
    .section .note.GNU-stack,"",@progbits
