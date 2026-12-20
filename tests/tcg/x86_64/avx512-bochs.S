/* SPDX-License-Identifier: GPL-2.0-or-later */
.text
.code16
    .globl start
start:
    cli
    xor %ax,%ax
    mov %ax,%ds
    mov %ax,%ss
    mov $0x8000,%sp
    mov $0x2003,%eax
    mov %eax,(0x1000)
    mov $0x3003,%eax
    mov %eax,(0x2000)
    mov $0x83,%eax
    mov %eax,(0x3000)
    lgdt %cs:gdt_pointer
    mov $0x40620,%eax
    mov %eax,%cr4
    mov $0x1000,%eax
    mov %eax,%cr3
    mov $0xc0000080,%ecx
    rdmsr
    or $0x100,%eax
    wrmsr
    mov %cr0,%eax
    and $~12,%eax
    or $0x80000001,%eax
    mov %eax,%cr0
    ljmpl $8,$(0xf0000+long_entry)
.balign 8
gdt:
    .quad 0,0x00209a0000000000,0x0000920000000000
gdt_pointer:
    .word gdt_pointer-gdt-1
    .long 0xf0000+gdt
.code64
long_entry:
    mov $16,%eax
    mov %eax,%ds
    mov %eax,%ss
    xor %ecx,%ecx
    xor %edx,%edx
    mov $0xe7,%eax
    .ifdef TEST_AMX
    /* The pinned Bochs also checks SCALEDATA for palette-1 AMX. */
    or $0x160000,%eax
    .endif
    .ifdef TEST_APX
    or $0x80000,%eax
    .endif
    xsetbv
    movabs $0x9cf15c7355a955a9,%rax
    kmovq %rax,%k1
    vmovdqu64 left(%rip),%zmm18
    vmovdqu64 right(%rip),%zmm27
    .include "avx512-cases.inc"
    lea shutdown(%rip),%rsi
    mov $8,%ecx
    mov $0x8900,%edx
    rep outsb
    hlt
seed_vectors:
    ldmxcsr initial_mxcsr(%rip)
    movabs $0xaabb001122334455,%r9
    mov $0x8000,%edi
    vmovdqu64 %zmm18,(%rdi)
    vmovdqu64 initial_receiver(%rip),%zmm31
    ret
print_zmm:
    mov $0x9000,%edi
    vmovdqu64 %zmm31,(%rdi)
    jmp print_result
seed_low_vector:
    call seed_vectors
    vmovdqu64 %zmm31,%zmm1
    vmovdqu64 %zmm18,%zmm2
    vmovdqu64 %zmm27,%zmm3
    ret
print_low_vector:
    mov $0x9000,%edi
    vmovdqu64 %zmm1,(%rdi)
    jmp print_result
seed_mask_pair:
    movabs $0xf888321987654321,%rax
    kmovq %rax,%k2
    movabs $0xffffeeeeeeeeffff,%rax
    kmovq %rax,%k3
    jmp seed_vectors
print_mask_pair:
    mov $0x9000,%edi
    xor %eax,%eax
    mov $8,%ecx
    rep stosq
    sub $64,%edi
    kmovq %k2,0(%rdi)
    kmovq %k3,8(%rdi)
    jmp print_result
seed_masks:
    ldmxcsr initial_mxcsr(%rip)
    movabs $0x9cf15c7355a955a9,%rax
    kmovq %rax,%k1
    movabs $0xf888321987654321,%rax
    kmovq %rax,%k2
    movabs $0xffffeeeeeeeeffff,%rax
    kmovq %rax,%k3
    movabs $0xaabb001122334455,%r9
    mov $0x8000,%edi
    .ifdef TEST_VECTOR_SEED
    vmovdqu64 %zmm18,(%rdi)
    .else
    movabs $0x7654321089abcdef,%rax
    mov %rax,(%rdi)
    .endif
    push $0x8d7
    popfq
    ret
print_masks:
    pushfq
    pop %rax
    and $0x8d5,%eax
    mov $0x9000,%edi
    kmovq %k3,0(%rdi)
    mov %rax,8(%rdi)
    mov %r9,16(%rdi)
    mov (0x8000),%rax
    mov %rax,24(%rdi)
    jmp print_result
print_store:
    mov $0x8000,%edi
print_result:
    stmxcsr 64(%rdi)
    mov $68,%ecx
    jmp print_bytes
seed_indexed:
    movabs $0x9cf15c7355a955a9,%rax
    kmovq %rax,%k1
    vmovdqu32 index_dwords(%rip),%zmm14
    vmovdqu64 index_qwords(%rip),%zmm13
    jmp seed_vectors
print_gather:
    mov $0x9000,%edi
    vmovdqu64 %zmm31,(%rdi)
    jmp print_indexed
print_scatter:
    mov $0x8000,%edi
print_indexed:
    stmxcsr 64(%rdi)
    kmovq %k1,68(%rdi)
    mov $76,%ecx
print_bytes:
    lea hex(%rip),%rsi
1:
    movzbl (%rdi),%ebx
    mov %ebx,%eax
    shr $4,%eax
    movb (%rsi,%rax),%al
    outb %al,$0xe9
    and $15,%ebx
    movb (%rsi,%rbx),%al
    outb %al,$0xe9
    inc %rdi
    loop 1b
    mov $10,%al
    outb %al,$0xe9
    ret
.balign 8
index_dwords:
    .long -1,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14
index_qwords:
    .quad -1,0,1,2,3,4,5,6
hex:
    .ascii "0123456789abcdef"
shutdown:
    .ascii "Shutdown"
.balign 64
.ifdef TEST_VECTOR_SEED
left:
    .incbin "vector-seed.bin",0,64
right:
    .incbin "vector-seed.bin",64,64
initial_mxcsr:
    .incbin "vector-seed.bin",128,4
.else
left:
    .set k,0
    .rept 8
    .quad 0x76543210fffffff0+(k % 3)
    .set k,k+1
    .endr
right:
    .quad 5,1,31,63,64,127,0xfffffedc87654327,0xfffffedc87654328
initial_mxcsr:
    .long 0x1f80
.endif
initial_receiver:
    .fill 64,1,0xcc
.org 0xfff0
.code16
    ljmp $0xf000,$start
.org 0x10000
