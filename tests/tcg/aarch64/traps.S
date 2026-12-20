/* Minimal AArch64 Image. From EL1 enter EL0 and record each synchronous ESR
 * and preferred return PC at the lower-EL vector, then resume the guest. */
.text
.globl _start
_start:
    b start
    nop
    .quad 0x80000
    .quad image_end - _start
    .quad 0xa
    .quad 0,0,0
    .ascii "ARM\x64"
    .word 0
start:
    adr x0,vectors
    msr vbar_el1,x0
    mov x0,#(3 << 20)
    msr cpacr_el1,x0
    isb
    bl read_ttbr
    bl fp_add
    msr cpacr_el1,xzr
    msr cntkctl_el1,xzr
    mrs x0,sctlr_el1
    bic x0,x0,#(1 << 9)
    bic x0,x0,#(1 << 14)
    bic x0,x0,#(1 << 15)
    bic x0,x0,#(1 << 26)
    orr x0,x0,#2                // Strict data alignment
    orr x0,x0,#16               // SA0 stack alignment
    msr sctlr_el1,x0
    isb
    mov x0,#0x3c0
    msr spsr_el1,x0
    adr x0,user_exclusive
    msr elr_el1,x0
    mov x10,#0x09000000        // PL011
    adr x11,reservation
    ldxr x12,[x11]
    eret
user_exclusive:
    mov x12,#1
    stxr w13,x12,[x11]
    cbz w13,exclusive_fail
    ldr x12,[x11]
    cbnz x12,exclusive_fail
    b user
exclusive_fail:
    mov w1,#'!'
    strb w1,[x10]
user:
    svc #0x1234
    brk #0x9876
    bl read_ttbr
    mrs x4,fpcr
    bl fp_add
    mrs x5,cntpct_el0
    mrs x6,cntvct_el0
    mrs x7,cntfrq_el0
    mrs x8,ctr_el0
    msr daifset,#3
    mrs x2,daif
    dc zva,x2
    dc cvau,x2
    .inst 0
    .inst 0x0e605800           // Unallocated CNT arrangement with FP disabled
    .inst 0xfcc00000           // Unallocated vector load arrangement
    adr x9,_start
    add x9,x9,#1
    ldr x7,[x9]
    str x7,[x9]
    add x9,x9,#7               // Naturally aligned for LDR, not 16-byte aligned
    mov sp,x9
    ldr x0,[sp]
    svc #1

/* Revisit the same instruction PCs after changing EL and FP access. The
 * exception printer uses x30, so save the continuation across each trap. */
read_ttbr:
    mov x17,x30
    mrs x3,ttbr0_el1
    br x17
fp_add:
    mov x17,x30
    fadd d0,d1,d2
    br x17

.balign 2048
vectors:
.org vectors + 0x400
    mrs x14,esr_el1
    mrs x15,elr_el1
    adr x16,user
    sub x16,x15,x16
    mov x0,x14
    bl hex
    mov w1,#32
    strb w1,[x10]
    mov x0,x16
    bl hex
    mov w1,#10
    strb w1,[x10]
    lsr x1,x14,#26
    cmp x1,#0x15
    b.ne advance
    and w1,w14,#0xffff
    cmp w1,#1
    b.eq off
    eret
advance:
    add x15,x15,#4
    msr elr_el1,x15
    eret
hex:
    mov x3,#8
1:  ubfx w1,w0,#28,#4
    cmp w1,#10
    add w2,w1,#48
    add w1,w1,#87
    csel w1,w2,w1,lo
    strb w1,[x10]
    lsl w0,w0,#4
    subs x3,x3,#1
    b.ne 1b
    ret
off:
    mov w0,#0x84000000
    add w0,w0,#8
    hvc #0
.balign 8
reservation:
    .quad 0
image_end:
