/* Fixed-width byte operations, destructive operands and high-lane clearing. */
    .text
    .globl _start
_start:
    mov w3, #3
again:
    adr x1, data
    ldr q0, [x1]
    movi v1.16b, #1
    add v0.16b, v0.16b, v1.16b
    cmlt v2.16b, v0.16b, #0
    sub v1.16b, v0.16b, v1.16b
    ldr q0, [x1]
    cmeq v0.16b, v0.16b, v1.16b
    uminv b0, v0.16b
    umov w0, v0.b[0]
    cmp w0, #255
    b.ne fail
    ldr q0, [x1, #16]
    eor v0.16b, v0.16b, v2.16b
    umaxv b0, v0.16b
    umov w0, v0.b[0]
    cbnz w0, fail

    movi v0.16b, #0xff
    add v0.8b, v0.8b, v0.8b
    umov x0, v0.d[1]
    cbnz x0, fail
    cmlt v0.8b, v0.8b, #0
    umov x0, v0.d[0]
    cmn x0, #1
    b.ne fail
    umov x0, v0.d[1]
    cbnz x0, fail
    /* Carry must stop at each element. Narrow and scalar forms zero
     * the high half, even with a destructive destination. */
    movi v0.16b, #0xff
    movi v1.8h, #1
    add v0.8h, v0.8h, v1.8h
    umaxv h0, v0.8h
    umov w0, v0.h[0]
    cbnz w0, fail
    movi v1.4s, #1
    sub v1.4s, v0.4s, v1.4s
    cmlt v1.2s, v1.2s, #0
    umov x0, v1.d[0]
    cmn x0, #1
    b.ne fail
    umov x0, v1.d[1]
    cbnz x0, fail
    cmeq v1.2d, v1.2d, v0.2d
    umov x0, v1.d[1]
    cmn x0, #1
    b.ne fail
    cmtst d1, d1, d1
    umov x0, v1.d[1]
    cbnz x0, fail
    subs w3, w3, #1
    b.ne again
    b exit
fail:
    mov w0, #1
exit:
    mov w8, #93
    svc #0
    .balign 16
data:
    .byte 0,1,127,128,254,255,126,127, 127,0,128,254,255,1,127,0
    .byte 0,0,255,255,255,0,0,255, 255,0,255,255,0,0,255,0
