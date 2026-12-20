/* SPDX-License-Identifier: GPL-2.0-or-later */
    .intel_syntax noprefix
    .code32
    .equ GDT, 0x15000
    .equ IDT, 0x14000
    .equ TSS, 0x16000
    .equ BOOT_SP, 0x17000
    .equ KERNEL_SP, 0x35000
    .equ USER_SP, 0x37000
    .equ POINTER, 0x19000
    .equ STUB16, 0x8100
    .equ TARGET16, 0x8200

    .macro code_address reg, label
    lea \reg, [ebp+\label-_start]
    .endm

    .macro call_gate address, attributes, code
    mov word ptr [\address], ax
    mov word ptr [\address+2], \code
    mov word ptr [\address+4], \attributes
    shr eax, 16
    mov word ptr [\address+6], ax
    .endm

    .text
    .globl _start
_start:
    cli
    cld
    mov [BOOT_SP], esp
    mov esp, KERNEL_SP
    call 1f
1:  pop ebp
    sub ebp, 1b-_start
    mov edi, GDT
    code_address esi, descriptors
    mov ecx, 12
    rep movsd
    code_address eax, kernel_gate
    call_gate GDT+48, 0xec02, 8 /* 32-bit call gate with two parameters */
    mov eax, TARGET16
    call_gate GDT+56, 0xe400, 0x1b /* 16-bit call gate to a low address */
    code_address eax, same_level_jump
    call_gate GDT+64, 0xec00, 0x1b
    push GDT
    pushw 9*8-1
    lgdt [esp]
    add esp, 6

    code_address eax, finish
    call_gate IDT+8*0x80, 0xee00, 8
    push IDT
    pushw 4095
    lidt [esp]
    add esp, 6

    mov dword ptr [TSS+4], KERNEL_SP
    mov word ptr [TSS+8], 16
    mov ax, 0x28
    ltr ax
    push 0x23
    push USER_SP
    push 2
    push 0x1b
    code_address eax, user_entry
    push eax
    iret

user_entry:
    mov ax, ss
    mov ds, ax
    mov es, ax
    mov eax, -1
    sldt eax
    test eax, eax
    jnz fail
    mov eax, -1
    str eax
    cmp eax, 0x28
    jne fail
    smsw ax
    test ax, 1
    jz fail
    sgdt [POINTER]
    cmp dword ptr [POINTER+2], GDT
    jne fail
    sidt [POINTER]
    cmp dword ptr [POINTER+2], IDT
    jne fail
    mov ax, cs
    verr ax
    jnz fail
    verw ax
    jz fail
    lsl ecx, ax
    jnz fail
    cmp ecx, -1
    jne fail
    lar ecx, ax
    jnz fail
    test ecx, 1 << 11 /* Executable segment. */
    jz fail

    /* Execute direct far CALL from a RAM stub shared with the Bochs ROM. */
    code_address eax, same_level_call
    mov byte ptr [STUB16], 0x9a
    mov dword ptr [STUB16+1], eax
    mov word ptr [STUB16+5], cs
    mov byte ptr [STUB16+7], 0xc3
    mov eax, STUB16
    call eax
    cmp eax, 88
    jne fail

    mov word ptr [POINTER+4], 0x33
    push 73
    push 17
    .byte 0xff, 0x1d
    .long POINTER /* CALL m16:32 through selector 0x33 */
    cmp eax, 90
    jne fail
    cmp esp, USER_SP
    jne fail

    /* The 16-bit gate saves a 16-bit return IP while the caller stays in
       a 32-bit code segment. Put the continuation below 64 KiB. */
    mov word ptr [POINTER+4], 0x3b
    mov word ptr [STUB16], 0x1dff
    mov dword ptr [STUB16+2], POINTER
    mov byte ptr [STUB16+6], 0xc3
    mov byte ptr [TARGET16], 0xb8
    mov dword ptr [TARGET16+1], 89
    mov word ptr [TARGET16+5], 0xcb66 /* retfw */
    mov eax, STUB16
    call eax
    cmp eax, 89
    jne fail
    cmp esp, USER_SP
    jne fail

    mov word ptr [POINTER+4], 0x43
    .byte 0xff, 0x2d
    .long POINTER /* JMP m16:32 through a same-privilege call gate */
    jmp fail

same_level_call:
    mov eax, 88
    retf

kernel_gate:
    mov ax, cs
    cmp ax, 8
    jne fail_gate
    cmp dword ptr [esp+8], 17
    jne fail_gate
    cmp dword ptr [esp+12], 73
    jne fail_gate
    mov eax, 90
    retf 8
fail_gate:
    xor eax, eax
    retf 8

same_level_jump:
    cmp esp, USER_SP
    jne fail
    mov bl, 'L'
    int 0x80
fail:
    mov bl, 'F'
    int 0x80

finish:
#ifndef TEST_ROM
    cmp bl, 'L'
    jne print_result
    test dword ptr [esp+8], 1 << 17
    jnz from_vm86
    mov esi, offset vm86_guest
    mov edi, 0x10000
    mov ecx, vm86_end-vm86_guest
    rep movsb
    push 0x3400              /* GS, FS, DS, ES, SS, SP, EFLAGS, CS, IP */
    push 0x3300
    push 0x3200
    push 0x3100
    push 0x3000
    push 0x9000
    push 0x23002
    push 0x1000
    push 0
    iretd
from_vm86:
    cmp dword ptr [esp+4], 0x1000
    jne bad_vm86
    cmp dword ptr [esp+12], 0x9000
    jne bad_vm86
    cmp dword ptr [esp+16], 0x3000
    jne bad_vm86
    cmp dword ptr [esp+20], 0x3100
    jne bad_vm86
    cmp dword ptr [esp+24], 0x3200
    jne bad_vm86
    cmp dword ptr [esp+28], 0x3300
    jne bad_vm86
    cmp dword ptr [esp+32], 0x3400
    jne bad_vm86
    cmp word ptr [0x32010], 0x1234
    je print_result
bad_vm86:
    mov bl, 'F'
print_result:
#endif
    mov al, bl
#ifdef TEST_ROM
    out 0xe9, al
    mov esp, [BOOT_SP]
    ret
#else
    mov dx, 0x3f8
    out dx, al
    mov dx, 0x604
    mov ax, 0x3400
    out dx, ax
    hlt
#endif

#ifndef TEST_ROM
    .code16
vm86_guest:
    mov ax, 0x1234
    mov word ptr [0x10], ax
    push ax
    xor ax, ax
    pop ax
    cmp ax, 0x1234
    je 1f
    mov bl, 'F'
1:  int 0x80
vm86_end:
    .code32
#endif

    .balign 8
descriptors:
    .quad 0, 0x00cf9a000000ffff, 0x00cf92000000ffff
    .quad 0x00cffa000000ffff, 0x00cff2000000ffff, 0x0000890160000067
    .section .note.GNU-stack,"",@progbits
