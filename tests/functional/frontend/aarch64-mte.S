/* SPDX-License-Identifier: GPL-2.0-or-later */
    .arch armv8.5-a+memtag
    .text
    .globl _start
_start:
    sub sp, sp, #64
    mov x1, sp
    orr x2, x1, #(3 << 56)
    mov x0, #0
    gmi x3, x2, x0
    cmp x3, #8
    b.ne fail
    subps x3, x1, x2
    b.ne fail
    subp x3, x2, x1
    cbnz x3, fail
    irg x3, x2, xzr
    cmp x3, x1
    b.ne fail
    addg x3, x2, #16, #1
    subg x3, x3, #16, #1
    cmp x3, x1
    b.ne fail
    mov x4, #13
    mov x5, #27
    stgp x4, x5, [x1]
    stg x2, [x1]
    ldg x2, [x1]
    cmp x2, x1
    b.ne fail
    ldp x6, x7, [x1]
    cmp x4, x6
    b.ne fail
    cmp x5, x7
    b.ne fail
    st2g x2, [x1], #32
    stzg x2, [x1, #-16]!
    stz2g x2, [x1, #-16]!
    mov x6, sp
    cmp x1, x6
    b.ne fail
    ldp x6, x7, [x1]
    orr x6, x6, x7
    cbnz x6, fail
    msr tco, #1
    mrs x6, tco
    cbnz x6, fail
    mov x0, #0
    b done
fail:
    mov x0, #1
done:
    mov x8, #93
    svc #0
    .section .note.GNU-stack,"",%progbits
