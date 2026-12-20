/* Retrace the same LSX and LASX instructions with EUEN cleared. Cached
 * operands must not bypass the dynamic access check or count a fault. */
    .text
    .globl _start
_start:
    la.local $t0, exception
    csrwr   $t0, 0xc
    li.w    $t0, 7
    csrwr   $t0, 2
    li.w    $s0, 0
    li.w    $s1, 16
again:
    vhaddw.h.b  $vr2, $vr0, $vr1
    xvmaddwev.q.du.d $xr2, $xr2, $xr1
    bnez    $s0, check
    li.w    $s0, 1
    csrwr   $zero, 2
    b       again

check:
    li.w    $t0, 18
    bne     $s1, $t0, fail
    li.w    $t0, 'K'
    b       finish
fail:
    li.w    $t0, 'F'
finish:
    li.d    $t1, 0x1fe001e0
    st.b    $t0, $t1, 0
    li.d    $t1, 0x100d0014
    li.w    $t0, 0x3c00
    st.w    $t0, $t1, 0

    .balign 4096
exception:
    beqz    $s0, fail
    csrrd   $t0, 5
    bstrpick.d $t0, $t0, 21, 16
    bne     $t0, $s1, fail
    addi.w  $s1, $s1, 1
    csrrd   $t0, 6
    addi.d  $t0, $t0, 4
    csrwr   $t0, 6
    ertn
