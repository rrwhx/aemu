    .text
    .globl _start
_start:
    li.w    $t0, 10
1:  vhaddw.h.b $vr2, $vr0, $vr1
    addi.w  $t0, $t0, -1
    bnez    $t0, 1b
    li.w    $a0, 0
    li.w    $a7, 93
    syscall 0
