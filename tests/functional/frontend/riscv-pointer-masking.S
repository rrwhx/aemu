    .option norvc
    .text
    .globl _start
_start:
    la t0, trap
    csrw mtvec, t0
    li s0, -1
    li t0, -1
    csrw pmpaddr0, t0
    li t0, 15
    csrw pmpcfg0, t0
    li s1, 0xabcd000000000000
    la s2, word
    or s1, s1, s2
    li s3, 3 << 32              /* PMLEN = 16 */
    csrw mseccfg, s3
    li s4, 73
    sd s4, (s1)
    ld t0, (s2)
    bne t0, s4, fail
#ifndef QEMU_VIRT
    li t0, 1 << 32              /* Reserved WARL encoding preserves the mask. */
    csrw mseccfg, t0
    csrr t1, mseccfg
    and t1, t1, s3
    bne t1, s3, fail
#endif
    csrw mseccfg, zero
    csrw senvcfg, s3
    li t0, 2 << 32              /* S-mode PMLEN = 7 */
    csrw menvcfg, t0
    li t1, 0xfc00000000000000
    or s5, t1, s2
    li t0, (1 << 17) | (1 << 11)
    csrs mstatus, t0            /* MPRV uses MPP=S for a tagged data load. */
    ld t1, (s5)
    csrc mstatus, t0
    bne t1, s4, fail
    la t1, user
    csrw mepc, t1
    mret
user:
    ld t1, (s1)
    bne t1, s4, fail_guest
    amoadd.d t1, s4, (s1)
    bne t1, s4, fail_guest
    ld t1, (s2)
    add t2, s4, s4
    bne t1, t2, fail_guest
    li s0, 8
fail_guest:
    ecall
trap:
    csrr t0, mcause
    bne s0, t0, fail
    li a0, 'K'
    j report
fail:
    li a0, 'F'
report:
    li t0, 0x10000000
    sb a0, (t0)
#ifdef QEMU_VIRT
    li t0, 0x100000
    li t1, 0x5555
#else
    li t0, 0x100d0014
    li t1, 0x3c00
#endif
    sw t1, (t0)
    .data
    .balign 8
word: .dword 0
    .section .note.GNU-stack,"",@progbits
