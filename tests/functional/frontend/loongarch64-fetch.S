/* Put a valid instruction at an unaligned address. A fetch must fault
 * before decoding it, with the target address in both BADV and ERA. */
    .text
    .globl _start
_start:
#ifndef TEST_USER
    la.local $t0, exception
    csrwr   $t0, 0xc
    la.local $s1, finish
    li.w    $t0, 'F'
#endif
    la.local $s0, misaligned
    jirl    $zero, $s0, 0
    .byte   0
misaligned:
#ifdef TEST_USER
    li.w    $a0, 1
    li.w    $a7, 93
    syscall 0
#else
    jirl    $zero, $s1, 0
    .space  3
    .balign 4096
exception:
    li.w    $t0, 'F'
    csrrd   $t1, 5
    bstrpick.d $t1, $t1, 30, 16
    li.w    $t2, 8
    bne     $t1, $t2, finish
    csrrd   $t1, 7
    bne     $t1, $s0, finish
    csrrd   $t1, 6
    bne     $t1, $s0, finish
    li.w    $t0, 'K'
finish:
    li.d    $t1, 0x1fe001e0
    st.b    $t0, $t1, 0
    li.d    $t1, 0x100d0014
    li.w    $t0, 0x3c00
    st.w    $t0, $t1, 0
#endif
