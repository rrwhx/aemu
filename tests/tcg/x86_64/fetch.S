/* Exercise long-mode instruction fetch at the page and length boundaries. */
.text
.globl _start
_start:
    call split_imm
    cmp $0x12345678, %eax
    jne fail
    call length_15
    cmp $7, %eax
    jne fail

    cmpq $1, (%rsp)
    je last_byte_only
    mov 16(%rsp), %rax
    cmpb $'l', (%rax)
    je length_16
    /* The same immediate now extends into a readable, non-executable page. */
    lea split_imm+3(%rip), %rdi
    call remove_exec
    call split_imm
    jmp fail

last_byte_only:
    lea last_byte+1(%rip), %rdi
    call remove_exec
    call last_byte
    xor %edi, %edi
    jmp exit_guest

remove_exec:
    mov $4096, %esi
    mov $1, %edx                /* PROT_READ */
    mov $10, %eax               /* mprotect */
    syscall
    test %rax, %rax
    jnz fail
    ret
fail:
    mov $1, %edi
exit_guest:
    mov $60, %eax
    syscall

length_15:
    .rept 10
    .byte 0x2e
    .endr
    mov $7, %eax
    ret
length_16:
    .rept 11
    .byte 0x2e
    .endr
    mov $7, %eax
    jmp fail

.balign 4096
.skip 4095
last_byte:
    ret
.skip 4093
split_imm:
    mov $0x12345678, %eax
    ret
.section .note.GNU-stack,"",@progbits
