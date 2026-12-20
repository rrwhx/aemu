#ifdef SYSTEM
    .arch armv9.2-a+sme2
#else
    .arch armv8.3-a
#endif
    .text
    .globl _start
_start:
#ifdef SYSTEM
    b start
    nop
    .quad 0x80000, image_end - _start, 0xa, 0, 0, 0
    .ascii "ARM\x64"
    .word 0
start:
    mov x0, #17
    mov x1, #23
    msr apgakeylo_el1, x0
    msr apgakeyhi_el1, x1
    msr apiakeylo_el1, x1
    msr apiakeyhi_el1, x0
    mrs x2, sctlr_el1
    orr x2, x2, #0xc0000000
    orr x2, x2, #(1 << 27)
    msr sctlr_el1, x2
    mov x2, #16
    msr tcr_el1, x2
    mov x2, #0x3330000
    msr cpacr_el1, x2
    mov x2, #3
    orr x2, x2, #(1 << 31)
    msr smcr_el1, x2
    isb
    smstart
    ptrue p0.b
    index z0.b, #0, #1
    mov w12, #0
    mova za0h.s[w12, 0], p0/m, z0.s
    // Keep a window for the monitor to install its breakpoint.
    mov x2, #0x10000
1:  subs x2, x2, #1
    b.ne 1b
check_state:
    rdsvl x3, #1
    cmp x3, #64
    b.ne fail
    lastb w4, p0, z0.b
    cmp w4, #63
    b.ne fail
    mova z4.s, p0/m, za0h.s[w12, 0]
    lastb w4, p0, z4.b
    cmp w4, #63
    b.ne fail
    smstop
#elif defined(TEST_PAC_CONTROL)
    mov x8, #167                 // prctl(PR_PAC_GET_ENABLED_KEYS)
    mov x0, #61
    mov x1, #0
    mov x2, #0
    mov x3, #0
    mov x4, #0
    svc #0
    cmp x0, #15
    b.ne fail
    mov x0, #54                  // Reset only the generic key.
    mov x1, #16
    svc #0
    cbnz x0, fail
    mov x0, #60                  // Disable APIA.
    mov x1, #1
    mov x2, #0
    svc #0
    cbnz x0, fail
    adr x1, value
    mov x2, x1
    paciza x2
    cmp x1, x2
    b.ne fail
    mov x0, #60
    mov x1, #1
    mov x2, #1
    svc #0
    cbnz x0, fail
#endif
    adr x1, value
    mov x2, x1
    pacia x2, x1
#ifdef BAD_AUTH
    eor x2, x2, #(1 << 50)
    autia x2, x1
    b fail
#elif defined(BAD_BRANCH)
    eor x2, x2, #(1 << 50)
    blraa x2, x1
    b fail
#endif
    mov x3, x2
    xpaci x3
    cmp x3, x1
    b.ne fail
    autia x2, x1
    cmp x2, x1
    b.ne fail
    mov x3, x1
    pacdb x3, x1
    autdb x3, x1
    cmp x3, x1
    b.ne fail
    pacdza x3
    ldraa x4, [x3]
    cmp x4, #73
    b.ne fail
    adr x5, subroutine
    pacib x5, x1
    blrab x5, x1
    mov x1, #29
    mov x2, #37
    pacga x3, x1, x2
    cbnz w3, fail
#ifdef SYSTEM
    mov x8, #0x09000000
    mov w4, #8
1:  strb w3, [x8]
    lsr x3, x3, #8
    subs w4, w4, #1
    b.ne 1b
#endif
    mov x0, #0
    b finish
subroutine:
    paciasp
    retaa
fail:
    mov x0, #1
finish:
#ifdef SYSTEM
    add w0, w0, #'K'
    mov x8, #0x09000000
    strb w0, [x8]
    mov w0, #8
    movk w0, #0x8400, lsl #16
    hvc #0
#else
    mov x8, #93
    svc #0
#endif
    .balign 8
value:
    .quad 73
image_end:
    .section .note.GNU-stack,"",%progbits
