/* Flat, single-CPU programs. Leave interrupts masked while recording
 * timer status before expiry, at expiry, and after reprogramming. */
.text
.globl _start
_start:
#if defined(__riscv)
    .option norvc
    li t0, 1 << 63
    csrs menvcfg, t0
    csrs 0x60a, t0         /* henvcfg.STCE */
    li t1, 5
    csrw 0x14d, t1         /* stimecmp */
    csrw 0x24d, t1         /* vstimecmp */
    .rept 42
    nop
    .endr
    csrr a0, mip           /* 49 instructions retired */
    csrr a1, mip           /* 50 instructions, time == 5 */
    li t1, 10
    csrw 0x14d, t1
    csrr a2, mip
    csrw 0x24d, t1
    csrr a3, mip
    csrw 0x14d, zero
    csrr a4, mip
    csrc menvcfg, t0
    csrr a5, mip
#elif defined(__aarch64__)
    mov x0, #5
    msr cntp_cval_el0, x0
    mov x0, #3            /* enabled but masked */
    msr cntp_ctl_el0, x0
    mrs x10, cntp_ctl_el0
    mrs x11, cntp_ctl_el0
    mov x0, #1            /* unmask without a GIC attached */
    msr cntp_ctl_el0, x0
    mrs x12, cntp_ctl_el0
    mov x0, #12
    msr cntp_cval_el0, x0
    mrs x13, cntp_ctl_el0
    mrs x14, cntp_ctl_el0
#elif defined(__loongarch__)
    addi.d $r4, $zero, 9  /* TCFG.EN, one-shot, eight ticks */
    csrwr $r4, 0x41
    .rept 6
    nop
    .endr
    csrrd $r10, 0x5
    csrrd $r11, 0x5
    addi.d $r4, $zero, 1
    csrwr $r4, 0x44       /* TICLR */
    csrrd $r12, 0x5
#endif
