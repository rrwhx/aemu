/* SPDX-License-Identifier: GPL-2.0-or-later */
    .intel_syntax noprefix
    .text
    .globl _start
_start:
    xor eax, eax
    cpuid
    cmp eax, 7
    jb fail
    mov eax, 7
    xor ecx, ecx
    cpuid
    test ebx, 1
    jz fail
    test ecx, 1 << 22
    jz fail
    mov eax, 0x80000001
    cpuid
    test edx, 1 << 27
    jz fail
#ifdef TEST_SYSTEM
    mov rax, cr4
    or eax, 1 << 16
    mov cr4, rax
    mov ecx, 0xc0000103
    mov eax, 0xabc12345
    xor edx, edx
    wrmsr
#endif
    rdfsbase r8
    rdgsbase r9
    mov rax, 0x123489abcdef
    wrfsbase rax
    wrgsbase rax
    rdfsbase r10d
    rdgsbase r11d
    cmp r10, r11
    jne fail
    mov eax, 0x89abcdef
    cmp r10, rax
    jne fail
    wrfsbase r10d
    wrgsbase r11d
    rdfsbase r10
    rdgsbase r11
    cmp r10, rax
    jne fail
    cmp r11, rax
    jne fail
    lea rax, [rip+data]
    wrfsbase rax
    wrgsbase rax
#ifdef TEST_SYSTEM
    /* Allow the monitor to arm the checkpoint breakpoint. */
    mov ecx, 100000
1:  dec ecx
    jnz 1b
#endif
check_state:
    mov rax, 0x7654321012345678
    cmp qword ptr fs:[0], rax
    jne fail
    cmp qword ptr gs:[0], rax
    jne fail
    mov r10, -1
    rdpid r10
    mov r11d, r10d
    cmp r10, r11
    jne fail
    mov rcx, -1
    rdtscp
    mov r11d, ecx
    cmp rcx, r11
    jne fail
#ifdef TEST_SYSTEM
    cmp r10d, 0xabc12345
    jne fail
    cmp ecx, r10d
    jne fail
    mov ecx, 0xc0000103
    rdmsr
    test edx, edx
    jnz fail
    cmp eax, r10d
    jne fail
#endif
    wrfsbase r8
    wrgsbase r9
#ifdef TEST_ROM
    mov al, 'I'
    jmp finish
fail:
    mov al, 'F'
finish:
    out 0xe9, al
    ret
#elif defined(TEST_SYSTEM)
    mov al, 'I'
    jmp finish
fail:
    mov al, 'F'
finish:
    mov dx, 0x3f8
    out dx, al
    mov dx, 0x604
    mov ax, 0x3400
    out dx, ax
    hlt
#else
    xor edi, edi
    jmp finish
fail:
    mov edi, 1
finish:
    mov eax, 60
    syscall
#endif

    .balign 8
data:
    .quad 0x7654321012345678
    .section .note.GNU-stack,"",@progbits
