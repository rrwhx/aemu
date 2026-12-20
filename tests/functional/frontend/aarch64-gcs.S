/* SPDX-License-Identifier: GPL-2.0-or-later */
    .arch armv9.4-a+gcs
    .text
    .globl _start
_start:
    mov x8, #167
    mov x0, #75                 // PR_SET_SHADOW_STACK_STATUS
    mov x1, #7                 // ENABLE | WRITE | PUSH
    mov x2, #0
    mov x3, #0
    mov x4, #0
    svc #0
    cbnz x0, fail
    mov x16, #1
    chkfeat x16
    cbnz x16, fail
    mrs x19, gcspr_el0
    bl callee
after_call:
    mrs x0, gcspr_el0
    cmp x0, x19
    b.ne fail
    mov x1, #44
    gcspushm x1
    mrs x2, gcspr_el0
    mov x1, #48
    gcsstr x1, [x2]
    gcspopm x2
    cmp x2, x1
    b.ne fail
    mov x0, #0
    mov x1, #4096
    mov x2, #3                 // Allocate a stack with token and end marker.
    mov x8, #453
    svc #0
    tbnz x0, #63, fail
    add x20, x0, #4080
    gcsss1 x20
    gcsss2 x21
    mrs x0, gcspr_el0
    add x1, x20, #8
    cmp x0, x1
    b.ne fail
    gcsss1 x21
    gcsss2 x20
    mrs x0, gcspr_el0
    cmp x0, x19
    b.ne fail
    mov x0, #11
    adr x1, action
    mov x2, #0
    mov x3, #8
    mov x8, #134
    svc #0
    cbnz x0, fail
    bl corrupt_return
never:
    b fail
recover:
    mrs x0, gcspr_el0
    add x0, x0, #8             // The failed RET left the record unconsumed.
    cmp x0, x19
    b.ne fail
    gcspopm x0
    adr x1, never
    cmp x0, x1
    b.ne fail
    mov x0, #0
    b exit
callee:
    mrs x0, gcspr_el0
    ldr x1, [x0]
    cmp x1, x30
    b.ne fail
    ret
corrupt_return:
    adr x30, fail
    ret
handler:
    ldr w3, [x1, #8]
    cmp w3, #10                // SEGV_CPERR
    b.ne fail
    adr x3, recover
    str x3, [x2, #440]         // ucontext.uc_mcontext.pc
    ret
fail:
    mov x0, #1
exit:
    mov x8, #93
    svc #0
    .data
    .balign 8
action:
    .quad handler, 4, 0, 0
    .section .note.GNU-stack,"",%progbits
