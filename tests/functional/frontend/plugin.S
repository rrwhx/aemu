/* Keep the loop and all its operands identical on every execution. */
    .data
    .balign 8
slot:
    .quad 0
    .text
    .global _start
_start:
#if defined(__aarch64__)
    .arch armv8.1-a
    b start
    nop
    .quad 0x80000
    .quad image_end - _start
    .quad 0xa
    .quad 0, 0, 0
    .ascii "ARM\x64"
    .word 0
start:
    adr x1, slot
    mov x3, #-1
1:  mov x0, #42
    str w0, [x1]
    ldr w2, [x1]
    ldadd w0, w2, [x1]
    add w4, w3, w3
    lsl w5, w3, #1
    add w6, wsp, #0
    mrs x7, nzcv
    cbnz w4, 1b
image_end:
#elif defined(__riscv)
    .option norelax
    .option rvc
    lla a1, slot
    li a3, -1
1:  li a0, 42
    sw a0, 0(a1)
    lw a2, 0(a1)
    amoadd.w a2, a0, (a1)
    addw a4, a3, a3
    slliw a5, a3, 1
    j 1b
#elif defined(__loongarch__)
    la.local $r5, slot
    addi.d $r7, $zero, -1
1:  addi.d $r4, $zero, 42
    st.w $r4, $r5, 0
    ld.w $r6, $r5, 0
    amadd.w $r6, $r4, $r5
    add.w $r8, $r7, $r7
    slli.w $r9, $r7, 1
    b 1b
#else
    mov $slot, %ecx
1:
#ifdef __x86_64__
    movabs $42, %rax
#else
    mov $42, %eax
#endif
    mov $0x12, %ah
    mov $0, %ah
    mov %eax, (%ecx)
    mov (%ecx), %edx
    lock xadd %eax, (%ecx)
    jmp 1b
#endif
