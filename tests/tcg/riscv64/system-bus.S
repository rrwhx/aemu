    .text
    .globl _start
_start:
    la t0, trap
    csrw mtvec, t0

    /* Keep only the fixed DTB window from the legacy boot layout. */
    li t0, 0x40000000
    lwu t1, 0(t0)
    li t2, 0xedfe0dd0           /* FDT magic read as little-endian. */
    bne t1, t2, fail
    li s0, 0x40010000
    li s1, 5
    la s2, ram_end_probe
    lbu t0, 0(s0)
    j fail
ram_end_probe:
    /* The test machine has 64 MiB of RAM starting at 0x80000000. */
    li s0, 0x88000000
    li s1, 5
    la s2, store_probe
    lbu t0, 0(s0)
    j fail
store_probe:
    li s1, 7
    la s2, fetch_probe
    sb zero, 0(s0)
    j fail
fetch_probe:
    li s1, 1
    la s2, split_store_probe
    jr s0
split_store_probe:
    /* The first four bytes are in RAM and the next four are unmapped. */
    li s3, 0x83fffffc
    li s4, 0x11223344
    sw s4, 0(s3)
    li s0, 0x84000000
    li s1, 7
    la s2, check_split_store
    sd zero, 0(s3)
    j fail
check_split_store:
    lw t0, 0(s3)
    bne t0, s4, fail
    /* The second physical fragment of a split store overlaps the reserved
     * word. Writing the same bytes isolates reservation invalidation from CAS. */
    li s3, 0x83ffe000
    sw zero, 0(s3)
    lr.w t0, (s3)
    sd zero, -4(s3)
    sc.w t1, zero, (s3)
    beqz t1, fail
width_probe:
    /* PLIC registers require a 32-bit access. */
    li s0, 0x0c000000
    li s1, 5
    la s2, split_device_probe
    lbu t0, 0(s0)
    j fail

split_device_probe:
    /* This PLIC context contains two registers followed by a hole. */
    li s3, 0x0c200000
    li s4, 7
    sw s4, 0(s3)
    addi s0, s3, 8
    li s1, 7
    la s2, check_split_device
    .insn i 0x0f, 2, zero, s3, 4  /* cbo.zero (s3) */
    j fail
check_split_device:
    lw t0, 0(s3)
    bne t0, s4, fail

    /* A later element outside physical RAM shortens VL without a trap. */
    li t0, (3 << 9)               /* mstatus.VS = Dirty */
    csrs mstatus, t0
    li s3, 0x83fffff8
    li t0, 0x1122334455667788
    sd t0, 0(s3)
    vsetivli zero, 3, e32, m1, tu, mu
    vle32ff.v v8, (s3)
    csrr t0, vl
    li t1, 2
    bne t0, t1, fail
    csrr t0, vstart
    bnez t0, fail
    vmv.x.s t0, v8
    li t1, 0x55667788
    bne t0, t1, fail

    /* Element zero still reports a load access fault. */
    li s0, 0x84000000
    li s1, 5
    la s2, vector_mmio_probe
    vsetivli zero, 2, e32, m1, tu, mu
    vle32ff.v v8, (s0)
    j fail

vector_mmio_probe:
    /* Adjacent virtual pages resolve to RAM and a readable PLIC register. */
    li t0, 0x83ffc000
    li t1, (0x83ffd000 >> 2) | 1
    sd t1, 8(t0)
    li t0, 0x83ffd000
    li t1, (0x83ffe000 >> 2) | 1
    sd t1, 0(t0)
    li t0, 0x83ffe000
    li t1, (0x83fff000 >> 2) | 0x43
    sd t1, 0(t0)
    li t1, (0x0c000000 >> 2) | 0x43
    sd t1, 8(t0)
    li t0, -1
    csrw pmpaddr0, t0
    li t0, 0xf                  /* TOR, RWX */
    csrw pmpcfg0, t0
    li t0, (8 << 60) | (0x83ffc000 >> 12)
    csrw satp, t0
    sfence.vma
    li t0, (3 << 11)            /* Clear MPP. */
    csrc mstatus, t0
    li t0, (1 << 17) | (1 << 11) /* MPRV with MPP=S */
    csrs mstatus, t0
    li t1, 0x40000ffc
    vsetivli zero, 2, e32, m1, tu, mu
    vle32ff.v v8, (t1)
    csrc mstatus, t0
    csrr t0, vl
    li t1, 1
    bne t0, t1, fail
    vmv.x.s t0, v8
    li t1, 0x11223344
    bne t0, t1, fail
    j success

    .balign 4
trap:
    csrr t0, mcause
    bne t0, s1, fail
    csrr t0, mtval
    bne t0, s0, fail
    csrw mepc, s2
    mret

success:
    la t1, passed
    j report
fail:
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
    .asciz "AEMU_BUS_FAULTS_OK\n"
failed:
    .asciz "AEMU_BUS_FAULTS_FAILED\n"
