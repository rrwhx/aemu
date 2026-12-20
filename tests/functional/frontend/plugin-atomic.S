/* Report one successful and one failed update of the same address. */
    .data
    .balign 16
slot:
    .quad 0, 0
    .text
    .global _start
_start:
#if defined(__aarch64__)
    adr x1, slot
    ldxr w0, [x1]
    mov w0, #42
    stxr w2, w0, [x1]
    stxr w2, w0, [x1]
    mov x8, #172
    svc 0
    mov x8, #93
    mov x0, #0
    svc 0
#elif defined(__riscv)
    .option norelax
    lla a1, slot
    lr.w a0, (a1)
    li a0, 42
    sc.w a2, a0, (a1)
    sc.w a2, a0, (a1)
    li a7, 172
    ecall
    li a7, 93
    li a0, 0
    ecall
#elif defined(__loongarch__)
    la.local $r5, slot
    ll.w $r4, $r5, 0
    addi.d $r4, $zero, 42
    sc.w $r4, $r5, 0
    sc.w $r4, $r5, 0
    addi.d $r11, $zero, 172
    syscall 0
    addi.d $r11, $zero, 93
    addi.d $r4, $zero, 0
    syscall 0
#else
    mov $slot, %edi
    xor %eax, %eax
    mov $42, %ebx
#ifdef __x86_64__
    xor %edx, %edx
    mov $17, %ecx
    lock cmpxchg16b (%rdi)
    jne fail
    lock cmpxchg16b (%rdi)
    je fail
    cmpq $42, (%rdi)
    jne fail
    cmpq $17, 8(%rdi)
    jne fail
    mov $39, %eax
    syscall
    mov $60, %eax
    xor %edi, %edi
    syscall
#else
    lock cmpxchg %ebx, (%edi)
    jne fail
    lock cmpxchg %ebx, (%edi)
    je fail
    mov $20, %eax
    int $0x80
    mov $1, %eax
    xor %ebx, %ebx
    int $0x80
#endif
fail:
    ud2
#endif
