    .option arch, +zicfiss,+zicbom
    .option norvc
    .text
    .globl _start
_start:
    la t0, trap
    csrw mtvec, t0
    li t0, -1
    csrw pmpaddr0, t0
    li t0, 15
    csrw pmpcfg0, t0
    csrw 0x011, zero           /* SSP is accessible in M even while SSE is clear. */
    li t0, 0x48
    csrs menvcfg, t0
    /* Run S-mode code from the identity gigapage. Map the same physical
       page at 0x1000, 0x2000 and 0x3000 with SS, RW and R permissions. */
    la t0, root
    li t1, 0x200000cf
    sd t1, 16(t0)
    la t1, level1
    srli t2, t1, 2
    ori t2, t2, 1
    sd t2, 0(t0)
    la t2, level0
    srli t3, t2, 2
    ori t3, t3, 1
    sd t3, 0(t1)
    la t3, data
    srli t3, t3, 2
    ori t4, t3, 0xc5
    sd t4, 8(t2)
    ori t4, t3, 0xc7
    sd t4, 16(t2)
    ori t4, t3, 0xc3
    sd t4, 24(t2)
    srli t0, t0, 12
    li t1, 8 << 60
    or t0, t0, t1
    csrw satp, t0
    sfence.vma
    li t0, 1 << 11
    csrs mstatus, t0
    la t0, supervisor
    csrw mepc, t0
    li s0, 0
    li s1, -1
    mret
supervisor:
    li s2, 0x1000
    addi t1, s2, 8
    csrw 0x011, t1
    li ra, 73
    sspush ra
    ld t0, (s2)
    bne t0, ra, fail_guest
    li s1, 7                    /* Ordinary store to warmed SS mapping. */
    sd zero, (s2)
    li s1, 7
    cbo.clean (s2)
    sspopchk ra
    li s2, 0x2000
    addi t1, s2, 8
    csrw 0x011, t1
    li s1, 7                    /* Shadow store to ordinary writable page. */
    sspush ra
    li s2, 0x3000
    csrw 0x011, s2
    li s1, 15                   /* Shadow read of a COW page is a store page fault. */
    sspopchk ra
    csrw satp, zero
    sfence.vma
    la s2, data
    addi t1, s2, 8
    csrw 0x011, t1
    li s1, 7                    /* No shadow pages in Bare mode. */
    sspush ra
    li s1, 9
    ecall
fail_guest:
    li s1, -1
    ecall
trap:
    csrr t0, mcause
    bne t0, s1, fail
    li t1, 9
    beq t0, t1, done
    csrr t0, mtval
    bne t0, s2, fail
    addi s0, s0, 1
    li s1, -1
    csrr t0, mepc
    addi t0, t0, 4
    csrw mepc, t0
    mret
done:
    li t0, 5
    bne t0, s0, fail
    li a0, 'K'
    j report
fail:
    li a0, 'F'
report:
    li t0, 0x10000000
    sb a0, (t0)
#ifdef QEMU_VIRT
    li t0, 0x100000
    li t1, 0x5555
#else
    li t0, 0x100d0014
    li t1, 0x3c00
#endif
    sw t1, (t0)
    .bss
    .balign 4096
root:   .space 4096
level1: .space 4096
level0: .space 4096
data:   .space 4096
    .section .note.GNU-stack,"",@progbits
