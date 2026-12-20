    .text
    .globl _start

    .macro supervisor_data
    li t4, 3 << 11
    csrc mstatus, t4
    li t4, (1 << 17) | (1 << 11)    /* MPRV, MPP=S */
    csrs mstatus, t4
    .endm

    .macro expect_trap address, cause, resume
    mv s0, \address
    li s1, \cause
    la s2, \resume
    .endm

_start:
    la t0, trap
    csrw mtvec, t0

    /* Check the low bits and sign extension of the scalar arithmetic results. */
    li t1, 0x7fffffffffffffff
    li t2, 1
    addi t0, t1, 1
    li t3, 0x8000000000000000
    bne t0, t3, fail
    add t0, t1, t2
    bne t0, t3, fail
    sub t0, t3, t2
    bne t0, t1, fail
    mul t0, t3, t3
    bnez t0, fail
    li t1, 0x7fffffff
    li t3, -0x80000000
    addiw t0, t1, 1
    bne t0, t3, fail
    addw t0, t1, t2
    bne t0, t3, fail
    subw t0, t3, t2
    bne t0, t1, fail
    li t1, 0x40000000
    li t2, 2
    mulw t0, t1, t2
    bne t0, t3, fail
    slliw t0, t1, 1
    bne t0, t3, fail
    li t2, 1
    sllw t0, t1, t2
    bne t0, t3, fail

    /* Allow S-mode through a TOR rule, with a narrower NA4 rule first. */
    li s3, 0x83ff0000
    li s4, 0x12345678
    sw s4, 0(s3)
    addi s5, s3, 4
    srli t0, s5, 2
    csrw pmpaddr0, t0
    csrw pmpaddr1, zero          /* lower bound for entry 2 */
    li t0, 0x84000000 >> 2
    csrw pmpaddr2, t0
    li t0, (0xf << 16) | 0x10    /* TOR RWX, NA4 with no permissions */
    csrw pmpcfg0, t0
    sfence.vma

    expect_trap s5, 5, store_denied
    supervisor_data
    lw t0, 0(s3)
    bne t0, s4, fail
    lw t0, 0(s5)
    j fail
store_denied:
    expect_trap s5, 7, partial_load
    supervisor_data
    sw zero, 0(s5)
    j fail
partial_load:
    /* The higher-priority entry matches part of this aligned load. */
    expect_trap s3, 5, fetch_denied
    supervisor_data
    ld t0, 0(s3)
    j fail

fetch_denied:
    la t0, blocked_code
    srli t1, t0, 2
    csrw pmpaddr0, t1
    sfence.vma
    expect_trap t0, 1, walk_read_denied
    la t0, allowed_code
    csrw mepc, t0
    li t0, 3 << 11
    csrc mstatus, t0
    li t0, 1 << 11
    csrs mstatus, t0
    mret

walk_read_denied:
    /* A 1 GiB Sv39 leaf maps 0x80000000 to itself. Leave A and D clear. */
    li t0, 0x83ffd000
    addi s5, t0, 16
    li t1, (0x80000000 >> 2) | 7
    sd t1, 0(s5)
    srli t0, t0, 12
    li t1, 8 << 60
    or t0, t0, t1
    csrw satp, t0
    srli t0, s5, 2
    csrw pmpaddr0, t0
    li t0, (0xf << 16) | 0x18    /* Deny both read and update of the PTE. */
    csrw pmpcfg0, t0
    sfence.vma
    expect_trap s3, 5, walk_write_denied
    supervisor_data
    lw t0, 0(s3)
    j fail

walk_write_denied:
    li t0, (0xf << 16) | 0x19    /* Allow the read of the PTE, deny setting A. */
    csrw pmpcfg0, t0
    sfence.vma
    expect_trap s3, 5, walk_allowed
    supervisor_data
    lw t0, 0(s3)
    j fail

walk_allowed:
    ld t0, 0(s5)
    andi t0, t0, 0x40
    bnez t0, fail
    li t0, (0xf << 16) | 0x1b
    csrw pmpcfg0, t0
    sfence.vma
    supervisor_data
    lw t0, 0(s3)
    bne t0, s4, fail
    li t0, 1 << 17
    csrc mstatus, t0
    ld t0, 0(s5)
    andi t0, t0, 0x40
    beqz t0, fail
    /* M-mode fetch and MPRV supervisor loads use the same VA but different
     * physical pages. Map the code's 2 MiB region to RAM at 0x82000000. */
    li t0, 0x83ffd000
    li t1, (0x83ffe000 >> 2) | 1
    sd t1, 16(t0)                 /* Sv39 root entry for 0x80000000 */
    li t0, 0x83ffe000
    la s6, mprv_code
    srli t1, s6, 21
    andi t1, t1, 511
    slli t1, t1, 3
    add t0, t0, t1
    li t1, (0x82000000 >> 2) | 0xc7
    sd t1, 0(t0)
    li t0, 0x1fffff
    and t0, s6, t0
    li t1, 0x82000000
    add t0, t1, t0
    li s7, 0x12345678
    sw s7, 0(t0)
    sfence.vma
    lw s8, 0(s6)                  /* real instruction bytes in M mode */
    beq s8, s7, fail
    supervisor_data
    .balign 4
mprv_code:
    lw t1, 0(s6)                  /* data read must see the S-mode alias */
    bne t1, s7, fail              /* next instruction still comes from M mode */
    li t0, 1 << 17
    csrc mstatus, t0
    lw t1, 0(s6)
    bne t1, s8, fail
    la t1, passed
    j report

    .balign 8
allowed_code:
    /* Fetch an allowed S-mode instruction in the same page first. */
    j blocked_code
    .balign 4
blocked_code:
    ecall
    j fail

    .balign 4
trap:
    csrr t0, mcause
    bne t0, s1, fail
    csrr t0, mtval
    bne t0, s0, fail
    csrw mepc, s2
    li t0, 1 << 17
    csrc mstatus, t0
    li t0, 3 << 11
    csrs mstatus, t0
    mret

fail:
    li t0, 1 << 17
    csrc mstatus, t0
    la t1, failed
report:
    li t0, 0x10000000
1:
    lbu t2, 0(t1)
    beqz t2, 2f
    sb t2, 0(t0)
    addi t1, t1, 1
    j 1b
2:
    li t0, 0x100d0014
    li t1, 0x3c00
    sw t1, 0(t0)

    .section .rodata
passed:
    .asciz "AEMU_PMP_OK\n"
failed:
    .asciz "AEMU_PMP_FAILED\n"
