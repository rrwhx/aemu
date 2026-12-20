/* AArch64 Image. The page below 0x401ff000 is EL0 normal RW memory.
 * Leave the following page unmapped to fault midway through a load. */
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
    mov x0,#0x300000
    msr cpacr_el1,x0
    adr x0,l1
    msr ttbr0_el1,x0
    mov x0,#25                  // 39-bit VA with 4 KiB pages; start at L1
    movk x0,#0x80,lsl #16       // Disable TTBR1 walks
    movk x0,#2,lsl #32          // 40-bit PA
    msr tcr_el1,x0
    mov x0,#255
    msr mair_el1,x0
    dsb sy
    isb
    mrs x0,sctlr_el1
    bic x0,x0,#2                // Permit unaligned SIMD in normal memory
    orr x0,x0,#1
    msr sctlr_el1,x0
    isb
    mov x0,#0x3c0
    msr spsr_el1,x0
    adr x0,user
    msr elr_el1,x0
    mov x10,#0x09000000         // PL011
    eret
user:
    mov x9,#0x401f0000
    movk x9,#0xeff8
    mov x17,#0x1234
    str x17,[x9]
    mov x11,#0x1111
    mov x12,#0x2222
    movi v0.16b,#0x5a
    mov x13,x9
    ldp x11,x12,[x13],#16       // First doubleword is naturally aligned
    ldr q0,[x13],#16
    sub x13,x9,#8
    ldpsw x11,x12,[x13,#12]!   // First word is naturally aligned
    svc #1
.balign 2048
vectors:
.org vectors + 0x400
    mrs x14,esr_el1
    lsr x0,x14,#26
    cmp x0,#0x15
    b.eq off
    mov x0,x14
    bl field
    mrs x15,elr_el1
    adr x16,user
    sub x0,x15,x16
    bl field
    mrs x0,far_el1
    bl field
    mov x0,x11
    bl field
    mov x0,x12
    bl field
    mov x0,x13
    bl field
    umov x0,v0.d[0]
    bl field
    umov x0,v0.d[1]
    bl field
    mov w1,#10
    strb w1,[x10]
    add x15,x15,#4
    msr elr_el1,x15
    eret
field:
    mov x3,#16
1:  lsr x1,x0,#60
    cmp w1,#10
    add w2,w1,#48
    add w1,w1,#87
    csel w1,w2,w1,lo
    strb w1,[x10]
    lsl x0,x0,#4
    subs x3,x3,#1
    b.ne 1b
    mov w1,#32
    strb w1,[x10]
    ret
off:
    mov w0,#0x84000000
    add w0,w0,#8
    hvc #0
.balign 4096
l1:
    .quad 0x701,l2 + 3          // EL1 device window, RAM table
.balign 4096
l2:
    .quad l3 + 3
.balign 4096
l3:
    .set pa,0x40000000
    .rept 510
    .quad pa + 0x7c3           // Read-only text and tables, AF, inner shareable
    .set pa,pa + 4096
    .endr
    .quad 0x401fe743,0          // EL0 RW page followed by a translation fault
image_end:
