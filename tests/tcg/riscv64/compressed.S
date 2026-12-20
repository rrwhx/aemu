/* Zcb and Zcmop, including encodings shared with optional extensions. */
.option norelax
.text
.globl _start
_start:
    la s0, data
    c.lbu a1, 1(s0)
    li t0, 0xfe
    bne a1, t0, fail
    c.lhu a0, 2(s0)
    li t0, 0xff80
    bne a0, t0, fail
    c.lh a0, 2(s0)
    li t0, -128
    bne a0, t0, fail
    c.sb a0, 0(s0)
    lbu a1, 0(s0)
    li t0, 0x80
    bne a1, t0, fail
    c.sh a0, 0(s0)
    lhu a1, 0(s0)
    li t0, 0xff80
    bne a1, t0, fail
    c.zext.b a0
    li t0, 128
    bne a0, t0, fail
    c.sext.b a0
    li t0, -128
    bne a0, t0, fail
    c.zext.h a0
    li t0, 0xff80
    bne a0, t0, fail
    c.sext.h a0
    li t0, -128
    bne a0, t0, fail
    c.zext.w a0
    li t0, 0xffffff80
    bne a0, t0, fail
    c.not a0
    not t0, t0
    bne a0, t0, fail
    li a1, -3
    c.mul a0, a1
    mul t0, t0, a1
    bne a0, t0, fail
    .irp n,1,3,5,7,9,11,13,15
    c.mop.\n
    .endr
    .word 0xcdc04573 /* MOP.R.28 / SSRDP a0 */
    bnez a0, fail
    li a7, 93
    ecall
fail:
    li a0, 1
    li a7, 93
    ecall
.data
.balign 4
data: .byte 0xca, 0xfe, 0x80, 0xff
