/* One hart. Poll mip while exercising wired delivery and both IMSIC files
 * without firmware. Use CSR numbers for assemblers predating AIA. */
#define SISELECT 0x150
#define SIREG    0x151
#define STOPEI   0x15c
#define MISELECT 0x350
#define MIREG    0x351
#define MTOPEI   0x35c

    .macro check reg, value
        li t6, \value
        bne \reg, t6, report
    .endm

    .macro check_ext value
        csrr t4, mip
        li t5, 0xa00                /* MEIP and SEIP */
        and t4, t4, t5
        check t4, \value
    .endm

    .text
    .globl _start
_start:
    li s0, 'A'
    li s1, 0x10000000               /* NS16550 */
    li s2, 0x0d000000               /* S-APLIC */
    li s3, 0x0c000000               /* M-APLIC */
    la t0, report
    csrw mtvec, t0
    csrw mie, zero
    lw t0, 4(s3)
    check t0, 0x400                 /* UART delegated at reset */
    li t0, 6
    sw t0, 4(s2)                    /* Level high */
    li t1, 0x0d003000
    li t0, 7
    sw t0, 4(t1)                    /* Forward source 1 as EIID 7 */
    li t1, 0x0d002000
    li t0, 1
    sw t0, -0x124(t1)               /* SETIENUM */
    li t0, 0x100
    sw t0, 0(s2)
    li t0, 2
    sb t0, 1(s1)                    /* Assert THRE interrupt */
    li t0, 0x80
    csrw SISELECT, t0              /* EIP0 */
    csrr t1, SIREG
    check t1, 0x80
    check_ext 0
    csrr t0, STOPEI
    bnez t0, report

    li s0, 'B'
    li t0, 0xc0
    csrw SISELECT, t0              /* EIE0 */
    li t0, 0x81
    csrw SIREG, t0
    csrr t1, SIREG
    check t1, 0x80                  /* Identity 0 stays disabled */
    csrr t0, STOPEI
    check t0, 0x70007               /* Delivery gate does not affect TOPEI */
    check_ext 0
    li t0, 0x72
    csrw SISELECT, t0              /* EITHRESHOLD */
    csrwi SIREG, 7
    li t0, 0x70
    csrw SISELECT, t0              /* EIDELIVERY */
    csrwi SIREG, 1
    check_ext 0
    csrr t0, STOPEI
    bnez t0, report
    li t0, 0x72
    csrw SISELECT, t0
    csrwi SIREG, 8
    check_ext 0x200
    csrrw t0, STOPEI, zero
    check t0, 0x70007
    check_ext 0

    li s0, 'C'
    li t1, 0x0d002000
    li t0, 1
    sw t0, 0(t1)                    /* SETIPNUM_LE retriggers high THRE */
    check_ext 0x200
    lbu t2, 2(s1)                   /* Reading IIR deasserts THRE */
    csrrw t3, STOPEI, zero
    check t3, 0x70007
    sw t0, 0(t1)
    check_ext 0

    li s0, 'D'
    li t0, 0xc2
    csrw MISELECT, t0              /* EIE2 covers IDs 64..127 */
    csrwi MIREG, 2
    li t0, 0x70
    csrw MISELECT, t0
    csrwi MIREG, 1
    li t0, 1
    sw t0, 4(s3)                    /* Remove delegation, use Detached */
    lw t0, 4(s2)
    bnez t0, report
    li t1, 0x0c003000
    li t0, 65
    sw t0, 4(t1)
    li t1, 0x0c002000
    li t0, 1
    sw t0, -0x124(t1)
    sw t0, 0(t1)
    li t0, 0x100
    sw t0, 0(s3)
    check_ext 0x800
    csrrw t0, MTOPEI, zero
    check t0, 0x410041
    check_ext 0

    li s0, 'E'
    li t0, 0x24000000
    li t1, 0x41000000
    sw t1, 4(t0)                    /* Direct M-IMSIC SETEIPNUM_BE */
    li t0, 0x28000000
    li t1, 7
    sw t1, 0(t0)                    /* Direct S-IMSIC SETEIPNUM_LE */
    check_ext 0xa00
    csrrw t0, MTOPEI, zero
    check t0, 0x410041
    check_ext 0x200
    csrrw t0, STOPEI, zero
    check t0, 0x70007
    check_ext 0
    li s0, 'K'
    .balign 4
report:
    sb s0, 0(s1)
    li t0, 0x100d0014
    li t1, 0x3c00
    sw t1, 0(t0)
    .section .note.GNU-stack,"",@progbits
