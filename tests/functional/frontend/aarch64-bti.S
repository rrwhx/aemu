    .text
    .globl _start
_start:
    adr x0, landing
    blr x0
    adr x1, landing
    and x0, x1, #-4096
    mov x1, #4096
    mov x2, #5                 // mprotect(PROT_READ | PROT_EXEC)
    mov x8, #226
    svc #0
    cbnz x0, fail
    adr x0, ordinary
    blr x0
    mov x0, #0
    b exit
landing:
#ifdef WRONG_TYPE
    bti j
#else
    bti c
#endif
    ret
ordinary:
    ret
fail:
    mov x0, #1
exit:
    mov x8, #93
    svc #0
    .section .note.gnu.property,"a"
    .balign 8
    .long 4, 16, 5
    .asciz "GNU"
    .long 0xc0000000, 4, 1, 0
    .section .note.GNU-stack,"",%progbits
