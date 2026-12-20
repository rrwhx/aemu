    .text
    .globl _start
    .option arch, +zicfilp,+zicfiss
_start:
    li a7, 167
    li a0, 81                 /* PR_SET_CFI, branch landing pads */
    li a1, 0
    li a2, 1
    li a3, 0
    li a4, 0
    ecall
    bnez a0, fail
    la a6, landing
    li t2, 0x21000
    jalr a6
    li a0, 75                 /* PR_SET_SHADOW_STACK_STATUS */
    li a1, 1
    li a2, 0
    ecall
    bnez a0, fail
    ssrdp s0
    beqz s0, fail
    li ra, 42
    sspush ra
    ssrdp a0
    addi t0, s0, -8
    bne a0, t0, fail
    ld t0, 0(a0)
    bne t0, ra, fail
    li t0, 43
    ssamoswap.d a1, t0, (a0)
    bne a1, ra, fail
    sspopchk t0
    ssrdp t1
    bne t1, s0, fail
    li a0, 11                 /* SIGSEGV: CFI software-check exception */
    la a1, action
    li a2, 0
    li a3, 8
    li a7, 134
    ecall
    bnez a0, fail
    la a6, missing_lpad
    jr a6
    .balign 4
missing_lpad:
    j fail
resume:
    ssrdp t1
    bne t1, s0, fail
    li a0, 0
    j exit
    .balign 4
handler:
    lpad 0
    lw t1, 8(a1)              /* si_code == SEGV_CPERR */
    li t3, 10
    bne t1, t3, fail
    ssrdp t1
    addi t3, s0, -8
    bne t1, t3, fail
    ld t3, 0(t1)              /* shadow-stack restore token */
    bne t3, s0, fail
    bne t0, ra, fail
    la t1, resume
    sd t1, 176(a2)            /* uc_mcontext.sc_regs.pc */
    ret
    .balign 4
landing:
    lpad 0x21
    ret
fail:
    li a0, 1
exit:
    li a7, 93
    ecall
    .data
    .balign 8
action:
    .dword handler, 4, 0      /* SA_SIGINFO, empty signal mask */
    .section .note.GNU-stack,"",@progbits
