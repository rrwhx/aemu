/* SPDX-License-Identifier: GPL-2.0-or-later */
    .equ PT, 0x13000
    .equ IDT, 0x14000
    .equ GDT, 0x15000
    .equ TSS, 0x16000
    .equ KERNEL_SP, 0x35000
    .equ USER_SP, 0x37000

    .macro gate vector, handler, options=0x8e00
    lea rax, [rip+\handler]
    mov word ptr [IDT+16*\vector], ax
    mov word ptr [IDT+16*\vector+2], 8
    mov word ptr [IDT+16*\vector+4], \options
    shr rax, 16
    mov word ptr [IDT+16*\vector+6], ax
    shr rax, 16
    mov dword ptr [IDT+16*\vector+8], eax
    mov dword ptr [IDT+16*\vector+12], 0
    .endm

    .macro prepare_ring3 protected_page
    cli
    cld
    mov r12, rsp
    mov esp, KERNEL_SP
    mov edi, 0x10000
    xor eax, eax
    mov ecx, 9*4096/8
    rep stosq
    mov qword ptr [0x10000], 0x11007
    mov qword ptr [0x11000], 0x12007
    mov qword ptr [0x12000], PT+7
    mov edi, PT
    mov eax, 7
    mov ecx, 512
1:  stosq
    add eax, 4096
    loop 1b
    and byte ptr [PT+8*(\protected_page/4096)], ~4
    and byte ptr [PT+8*((KERNEL_SP-4096)/4096)], ~4
    mov eax, 0x10000
    mov cr3, rax

    gate 6, ud
    gate 13, gp
    gate 14, unexpected
    push IDT
    pushw 4095
    lidt [rsp]
    add rsp, 10

    mov edi, GDT
    lea rsi, [rip+descriptors]
    mov ecx, 8
    rep movsq
    push GDT
    pushw 8*8-1
    lgdt [rsp]
    add rsp, 10
    push 0x10
    push KERNEL_SP
    push 2
    push 8
    lea rax, [rip+1f]
    push rax
    iretq
1:  mov qword ptr [TSS+4], KERNEL_SP
    mov word ptr [TSS+102], 104
    mov ax, 0x28
    ltr ax
    .endm

    .macro expect vector, recovery
    mov r14d, \vector
    lea r15, [rip+\recovery]
    .endm

    .macro enter_ring3 label, flags=2
    push 0x1b
    push USER_SP
    push \flags
    push 0x23
    lea rax, [rip+\label]
    push rax
    iretq
    .endm

    .macro ring3_traps
gp:
    cmp r14d, 13
    jne unexpected
    cmp qword ptr [rsp], 0
    jne unexpected
    add rsp, 8
    jmp resume
ud:
    cmp r14d, 6
    jne unexpected
resume:
    xor r14d, r14d
    mov qword ptr [rsp], r15
    iretq
unexpected:
    mov r11b, 'F'
    jmp finish
fail:
    mov r11b, 'F'
    mov ax, cs
    test al, 3
    jz finish
    int 0x80
finish:
    mov al, r11b
#ifdef TEST_ROM
    out 0xe9, al
    mov rsp, r12
    ret
#else
    mov dx, 0x3f8
    out dx, al
    mov dx, 0x604
    mov ax, 0x3400
    out dx, ax
    hlt
#endif
    .balign 8
descriptors:
    .quad 0,0x00209a0000000000,0x0000920000000000
    .quad 0x00cff2000000ffff,0x0020fa0000000000
    .quad 0x0000890160000067,0 /* 64-bit TSS descriptor, base 0x16000. */
    .quad 0x00cffa000000ffff /* Compatibility-mode code, selector 0x3b. */
    .endm
