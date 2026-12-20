    .text
    .globl _start
_start:
    ld t0, 0(sp)
    li t1, 2
    bne t0, t1, probe
    ld t0, 16(sp)
    lbu t0, 0(t0)
    li t1, 'v'
    beq t0, t1, vector
    li t1, 'c'
    beq t0, t1, clmul_test
    .option push
    .option arch,+zba
    sh1add t0, zero, zero
    .option pop
    j success

vector:
    .option push
    .option arch,+v
    vsetivli t0, 4, e32, m1, ta, ma
    .option pop
    j success

clmul_test:
    .option push
    .option arch,+zbc
    clmul t0, zero, zero
    .option pop
    j success

probe:
    la a0, extensions
    li a1, 1
    li a2, 0
    li a3, 0
    li a4, 0
    li a7, 258             /* riscv_hwprobe */
    ecall
    bnez a0, fail
    la t0, extensions
    ld t0, 8(t0)
    andi t0, t0, 127       /* FD, C, V, Zba, Zbb, Zbs, Zicboz */
    li t1, 3              /* FD and C */
    bne t0, t1, fail

    addi t0, sp, 24       /* envp follows argc, argv[0] and NULL. */
1:
    ld t1, 0(t0)
    addi t0, t0, 8
    bnez t1, 1b
    li t2, 16             /* AT_HWCAP */
2:
    ld t1, 0(t0)
    beqz t1, fail
    addi t0, t0, 16
    bne t1, t2, 2b
    ld t1, -8(t0)
    li t2, 1 << 21        /* V */
    and t1, t1, t2
    bnez t1, fail

success:
    li a0, 0
    j exit
fail:
    li a0, 1
exit:
    li a7, 93
    ecall

    .data
    .balign 8
extensions:
    .dword 4, 0           /* RISCV_HWPROBE_KEY_IMA_EXT_0 */
    .section .note.GNU-stack,"",@progbits
