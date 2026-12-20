/* SPDX-License-Identifier: GPL-2.0-or-later */
    .arch armv9.4-a
    .text
    .globl _start
_start:
    b start
    nop
    .quad 0x80000, image_end - _start, 0xa, 0, 0, 0
    .ascii "ARM\x64"
    .word 0
start:
    adr x0, vectors
    msr vbar_el1, x0
    mrs x1, rndr
    cset w2, eq                   // A failed request must return zero.
    cbz w2, 1f
    cbnz x1, fail
1:  mrs x1, rndrrs
    adrp x9, buffer
    mov x10, #0x73
    mov x11, #12288
    setp [x9]!, x11!, x10
    setm [x9]!, x11!, x10
    sete [x9]!, x11!, x10
    cbnz x11, fail
    adrp x12, buffer
    sub x0, x9, x12
    cmp x0, #3, lsl #12
    b.ne fail
    mov w1, #0x53
    strb w1, [x12]
    mov x13, x12
    add x9, x12, #5
    mov x11, #8192
    cpyp [x9]!, [x13]!, x11!
    cpym [x9]!, [x13]!, x11!
    cpye [x9]!, [x13]!, x11!
    cbnz x11, fail
    ldrb w2, [x12, #5]
    cmp w2, w1
    b.ne fail
    ldrb w2, [x12, #10]
    cmp w2, w10
    b.ne fail
    // Deliberately supply the wrong implementation option to SETM.
    mov x11, #-16
    cmp x0, x0
    .inst 0x19ca4569              // setm [x9]!, x11!, x10
    b fail
    .balign 2048
vectors:
    .space 0x200
    mrs x0, esr_el1
    mov w1, #0x254b
    movk w1, #0x9f03, lsl #16   // EC_MOP, IL, SET, wrong option, option A
    cmp w0, w1
    b.ne fail
    mov w0, #'K'
    b report
fail:
    mov w0, #'F'
report:
    mov x8, #0x09000000
    strb w0, [x8]
    mov w0, #8
    movk w0, #0x8400, lsl #16
    hvc #0
    .balign 4096
buffer:
    .space 12288
image_end:
    .section .note.GNU-stack,"",%progbits
