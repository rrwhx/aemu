.text
.globl _start
_start:
#if LEVEL == 1
    popcnt %rax, %rax
#else
    vpaddd %ymm0, %ymm0, %ymm0
#endif
    mov $60, %eax
    xor %edi, %edi
    syscall
.section .note.GNU-stack,"",@progbits
