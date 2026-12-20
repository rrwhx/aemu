    .option arch, rv64im_zicsr_zca_zcmp_zcmt
    .option norvc
    .text
    .globl _start
_start:
    la t0, fail
    csrw mtvec, t0
    la sp, stack_top
    li s0, 17
    li s1, 31
    la t0, jumps
    csrw 0x17, t0           /* jvt */
    li t0, 0x10000
1:  addi t0, t0, -1
    bnez t0, 1b
check_state:
    .option push
    .option arch, +zca,+zcmp,+zcmt
    cm.push {ra,s0-s1}, -32
    li s0, 0
    li s1, 0
    cm.pop {ra,s0-s1}, 32
    cm.mva01s s0,s1
    cm.jt 0
    .option pop
    j fail
from_table:
    li t0, 17
    bne a0, t0, fail
    li t0, 31
    bne a1, t0, fail
    .option arch, rv64im_zicsr_zfinx_zdinx_zhinx
    csrr t0, misa
    li t1, (1 << 3) | (1 << 5) | (1 << 21)
    and t0, t0, t1
    bnez t0, fail
    li t0, 0x3f800000
    fadd.s t1, t0, t0
    li t2, 0x40000000
    bne t1, t2, fail
    li t0, 0x3ff0000000000000
    fadd.d t1, t0, t0
    li t2, 0x4000000000000000
    bne t1, t2, fail
    li t0, 0x3c00
    fadd.h t1, t0, t0
    li t2, 0x4000
    bne t1, t2, fail
    fdiv.h t1, t0, zero
    csrr t1, fflags
    andi t1, t1, 8          /* Divide by zero sets DZ without an FP register file. */
    beqz t1, fail
    csrwi fflags, 0
    li t0, 0x7f800001       /* A signaling NaN sets NV and leaves mstatus.FS zero. */
    feq.s t1, t0, t0
    bnez t1, fail
    csrr t1, fflags
    li t2, 16
    bne t1, t2, fail
    csrr t0, mstatus
    li t1, 0x6000
    and t0, t0, t1
    bnez t0, fail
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
    .balign 64
jumps:
    .dword from_table
    .bss
    .balign 16
    .space 64
stack_top:
    .section .note.GNU-stack,"",@progbits
