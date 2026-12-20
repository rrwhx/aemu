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

    .macro record reg
    mrs x5, \reg
    str x5, [x9], #8
    .endm

start:
    mov x19, x0                  // Boot DTB.
    mov x7, #0x10000             // Allow console polling before read_cpu.
1:  subs x7, x7, #1
    b.ne 1b
    mov x1, #2                   // L2 data or unified cache.
    msr csselr_el1, x1
    isb

read_cpu:
    adr x9, cpu_regs
    record midr_el1
    record ctr_el0
    record id_aa64isar0_el1
    record clidr_el1
    record csselr_el1
    record ccsidr_el1
    msr csselr_el1, xzr           // L1 data cache.
    isb
    record ccsidr_el1
    mov x1, #1                   // L1 instruction cache.
    msr csselr_el1, x1
    isb
    record ccsidr_el1
    record id_aa64pfr0_el1
    record id_aa64isar1_el1

    mrs x5, id_aa64isar0_el1
    tbz x5, #21, report          // Older models lack LSE.
    bl check_extensions
    mrs x5, id_aa64pfr0_el1
    tbz x5, #32, check_lse2
    .arch armv8.2-a+sve
    mov x5, #0x330000            // CPACR_EL1.FPEN and ZEN.
    msr cpacr_el1, x5
    isb
    adr x9, vector_regs
    record id_aa64zfr0_el1
    mov x5, #15                  // Request all 16 quadwords.
    msr zcr_el1, x5
    isb
read_vector:
    record zcr_el1
    ptrue p0.b
    cntp x5, p0, p0.b
    str x5, [x9]

check_lse2:
    mrs x5, id_aa64mmfr2_el1
    tbz x5, #32, report
    adr x5, vectors
    msr vbar_el1, x5
    adr x5, l1
    msr ttbr0_el1, x5
    mov x5, #25                  // 39-bit VA, 4 KiB pages.
    movk x5, #0x80, lsl #16
    msr tcr_el1, x5
    mov x5, #0xff00              // Attr0 Device, Attr1 Normal WB.
    msr mair_el1, x5
    dsb sy
    isb
    mrs x6, sctlr_el1
    bic x6, x6, #2
    orr x6, x6, #1
    msr sctlr_el1, x6
    isb
    adr x9, atomic_results
    adr x1, atomic_words
    stp xzr, xzr, [x1]
    stp xzr, xzr, [x1, #16]
    add x2, x1, #1               // An unaligned exclusive within one granule.
    ldxr x3, [x2]
    add x3, x3, #75
    stxr w4, x3, [x2]
    ldar x5, [x2]
    str x5, [x9], #8
    mrs x6, sctlr_el1
    orr x7, x6, #(1 << 6)        // nAA allows LDAR to cross a granule.
    msr sctlr_el1, x7
    isb
    mov w3, #1
    strb w3, [x1, #16]
    add x2, x1, #15
    ldar x5, [x2]
    str x5, [x9]
    mov x7, #0
    add x2, x1, #1
    mov x5, #0x40000000
    add x2, x2, x5               // Device alias of the same RAM.
    ldar x5, [x2]
    str x7, [x9, #8]
    msr sctlr_el1, x6
    isb

report:
    mov x8, #0x09000000          // PL011 data register.
    adr x9, cpu_regs
    mov w10, #cpu_regs_end - cpu_regs
    bl serial_write
    mov x9, x19
    ldr w10, [x9, #4]             // FDT totalsize is big endian.
    rev w10, w10
    bl serial_write

    mov w0, #8
    movk w0, #0x8400, lsl #16
    hvc #0                       // PSCI SYSTEM_OFF.

    .arch armv8.4-a+fp16
check_extensions:
    mov x1, #0x300000            // CPACR_EL1.FPEN.
    msr cpacr_el1, x1
    isb
    adr x1, atomic_words
    mov x2, #5
    mov x3, #9
    stp x2, x3, [x1]
    mov x4, #7
    ldaddal x4, x5, [x1]
    str x5, [x9], #8
    ldapr x5, [x1]
    str x5, [x9], #8
    mov x2, #12
    mov x4, #21
    mov x5, #34
    caspal x2, x3, x4, x5, [x1]
    stp x2, x3, [x9], #16
    ldp x2, x3, [x1]
    stp x2, x3, [x9], #16
    fmov h0, #1.5
    fadd h0, h0, h0
    umov w5, v0.h[0]
    str x5, [x9], #8
    movi v0.4s, #0
    movi v1.16b, #2
    mrs x5, id_aa64isar0_el1
    tbz x5, #44, 1f             // Cortex-A75 has LSE and RDM without DotProd.
    sdot v0.4s, v1.16b, v1.16b
1:
    umov w5, v0.s[0]
    str x5, [x9], #8
    movi v0.4s, #0
    movi v1.4s, #0x40, lsl #24
    sqrdmlah v0.4s, v1.4s, v1.4s
    umov w5, v0.s[0]
    str x5, [x9]
    ret

serial_write:
    ldrb w11, [x9], #1
    str w11, [x8]
    subs w10, w10, #1
    b.ne serial_write
    ret

    .balign 8
cpu_regs:
    .space 19 * 8
vector_regs:
    .space 3 * 8
atomic_results:
    .space 3 * 8
cpu_regs_end:
    .balign 16
atomic_words:
    .space 32
    .balign 2048
vectors:
    .org vectors + 0x200         // Synchronous exception at EL1h.
    mrs x7, esr_el1
    and x7, x7, #0x3f
    mrs x5, elr_el1
    add x5, x5, #4
    msr elr_el1, x5
    eret

    .balign 4096
l1:
    .quad 0x701, 0x40000705, 0x40000701   // MMIO, normal RAM, Device alias.
image_end:
    .section .note.GNU-stack,"",%progbits
