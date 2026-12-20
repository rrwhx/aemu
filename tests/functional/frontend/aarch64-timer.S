    .text
    .globl _start
_start:
    b start
    nop
    .quad 0x80000
    .quad image_end - _start
    .quad 0xa
    .quad 0, 0, 0
    .ascii "ARM\x64"
    .word 0
start:
    msr daifset, #2
    mov x1, #0x08000000  // GIC distributor
    mov x2, #0x08010000  // GIC CPU interface
    mov w3, #1
    str w3, [x1]
    str w3, [x2]
    mov w4, #255
    str w4, [x2, #4]
    mov w4, #(1 << 27) | (1 << 30)
    str w4, [x1, #0x100]

    // The PPIs wake WFI even while PSTATE.I masks exception entry.
    mov x4, #1000
    msr cntv_tval_el0, x4
    msr cntv_ctl_el0, x3
    wfi
    ldr w5, [x2, #0xc]
    cmp w5, #27
    b.ne fail
    msr cntv_ctl_el0, xzr
    str w5, [x2, #0x10]

    msr cntp_tval_el0, x4
    msr cntp_ctl_el0, x3
    wfi
    ldr w5, [x2, #0xc]
    cmp w5, #30
    b.ne fail
    mov w3, #'K'
    b report
fail:
    mov w3, #'F'
report:
    mov x4, #0x09000000
    str w3, [x4]
    mov w0, #8
    movk w0, #0x8400, lsl #16
    hvc #0
image_end:
    .section .note.GNU-stack,"",%progbits
