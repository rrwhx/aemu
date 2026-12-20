    .text
    .globl _start

    .macro expect_reg offset, value
    ld.bu   $t1, $t0, \offset
    li.w    $t2, \value
    bne     $t1, $t2, fail
    .endm

    .macro expect_irq mask
    csrrd   $t1, 5
    andi    $t1, $t1, 0x80
    li.w    $t2, \mask
    bne     $t1, $t2, fail
    .endm

_start:
    li.w    $t1, 0x12045
    csrwr   $t1, 0x8c
    li.w    $t1, 0x67010
    csrwr   $t1, 0x8d
    li.w    $t1, 0x1354
    csrwr   $t1, 0x21e
    li.d    $t1, 0x1234567887654321
    csrwr   $t1, 0x201

    li.d    $t0, 0x1fe001e0
    li.w    $t1, 0x83
    st.b    $t1, $t0, 3
    li.w    $t1, 0x34
    st.b    $t1, $t0, 0
    li.w    $t1, 0x12
    st.b    $t1, $t0, 1
    li.w    $t1, 3
    st.b    $t1, $t0, 3
    li.w    $t1, 0x5a
    st.b    $t1, $t0, 7
    li.w    $t1, 1
    st.b    $t1, $t0, 2
    li.w    $t1, 0x10
    st.b    $t1, $t0, 4
    li.w    $t1, 3
    st.b    $t1, $t0, 1

    /* Move the receive FIFO cursor to index 15 before queuing A and B. */
    li.w    $t3, 15
1:
    st.b    $zero, $t0, 0
    ld.bu   $t1, $t0, 0
    addi.w  $t3, $t3, -1
    bnez    $t3, 1b
    li.w    $t1, 'A'
    st.b    $t1, $t0, 0
    li.w    $t1, 'B'
    st.b    $t1, $t0, 0
    li.w    $t1, 0x80
    csrwr   $t1, 4
    idle    0

    /* The restored LA664 exposes the same PRID, CPUNAME and capabilities. */
    cpucfg  $t1, $zero
    li.w    $t2, 0x0014d000
    bne     $t1, $t2, fail
    li.w    $t2, 0x20
    iocsrrd.d $t1, $t2
    li.d    $t2, 0x303030364133 /* 3A6000 */
    bne     $t1, $t2, fail
    li.w    $t2, 2
    cpucfg  $t1, $t2
    srli.w  $t1, $t1, 24
    andi    $t1, $t1, 1
    beqz    $t1, fail

    csrrd   $t1, 0x21e
    li.w    $t2, 0x1354
    bne     $t1, $t2, fail
    csrrd   $t1, 0x201
    li.d    $t2, 0x1234567887654321
    bne     $t1, $t2, fail

    expect_reg 3, 3
    expect_reg 4, 0x10
    expect_reg 7, 0x5a
    expect_reg 1, 3
    expect_irq 0x80
    expect_reg 2, 0xc4
    expect_reg 0, 'A'
    expect_reg 0, 'B'
    expect_reg 2, 0xc2
    expect_reg 2, 0xc1
    expect_irq 0

    li.w    $t1, 0x83
    st.b    $t1, $t0, 3
    expect_reg 0, 0x34
    expect_reg 1, 0x12
    li.w    $t1, 3
    st.b    $t1, $t0, 3
    st.b    $zero, $t0, 4
    li.w    $t1, 'O'
    st.b    $t1, $t0, 0
    li.w    $t1, 'K'
    st.b    $t1, $t0, 0
    b       poweroff

fail:
    st.b    $zero, $t0, 4
    li.w    $t1, 'F'
    st.b    $t1, $t0, 0
poweroff:
    li.d    $t0, 0x100d0014
    li.w    $t1, 0x3c00
    st.w    $t1, $t0, 0
