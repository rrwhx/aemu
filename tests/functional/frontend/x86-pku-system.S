/* SPDX-License-Identifier: GPL-2.0-or-later */
    .intel_syntax noprefix
    .equ PT, 0x13000
    .equ IDT, 0x14000
    .equ KEYED, 0x18000
    .equ STATE, 0x20000

    .macro gate vector, handler
    lea rax, [rip+\handler]
    mov word ptr [IDT+16*\vector], ax
    mov word ptr [IDT+16*\vector+2], cs
    mov word ptr [IDT+16*\vector+4], 0x8e00
    shr rax, 16
    mov word ptr [IDT+16*\vector+6], ax
    shr rax, 16
    mov dword ptr [IDT+16*\vector+8], eax
    mov dword ptr [IDT+16*\vector+12], 0
    .endm

    .macro expect handler, recovery, error=0
    lea r15, [rip+\recovery]
    mov r14d, \handler
    mov r13d, \error
    .endm

    .macro write_pkru value
    xor ecx, ecx
    xor edx, edx
    mov eax, \value
    wrpkru
    .endm

    .text
    .globl _start
_start:
    cli
    cld
    mov r12, rsp
    mov esp, 0x35000
    mov eax, 7
    xor ecx, ecx
    cpuid
    and ecx, 0x18
    cmp ecx, 8
    jne fail

    mov edi, 0x10000
    xor eax, eax
    mov ecx, 4*4096/8
    rep stosq
    mov qword ptr [0x10000], 0x11007
    mov qword ptr [0x11000], 0x12007
    mov qword ptr [0x12000], PT+7
    mov edi, PT
    mov eax, 3
    mov ecx, 512
1:  stosq
    add eax, 4096
    loop 1b
    movabs rax, (1 << 59) | KEYED | 7
    mov qword ptr [PT+8*(KEYED/4096)], rax
    mov eax, 0x10000
    mov cr3, rax

    gate 6, ud
    gate 13, gp
    gate 14, pf
    push IDT
    pushw 4095
    lidt [rsp]
    add rsp, 10

    expect 6, pke_disabled
    xor ecx, ecx
    rdpkru
    jmp fail
pke_disabled:
    expect 6, write_disabled
    xor edx, edx
    wrpkru
    jmp fail
write_disabled:
    mov rax, cr4
    and eax, ~(1 << 18)
    or eax, 1 << 22
    mov cr4, rax
    write_pkru 0x40000000
    mov rax, -1
    mov rdx, -1
    rdpkru
    cmp rax, 0x40000000
    jne fail
    test rdx, rdx
    jnz fail
    mov eax, 7
    cpuid
    and ecx, 0x18
    cmp ecx, 0x18
    jne fail

    expect 6, lock_rejected
    .byte 0xf0,0x0f,0x01,0xee /* LOCK RDPKRU */
    jmp fail
lock_rejected:
    expect 13, bad_read
    mov ecx, 1
    rdpkru
    jmp fail
bad_read:
    expect 13, bad_write_ecx
    xor edx, edx
    wrpkru
    jmp fail
bad_write_ecx:
    expect 13, bad_write_edx
    xor ecx, ecx
    mov edx, 1
    wrpkru
    jmp fail
bad_write_edx:
    xor ecx, ecx
    rdpkru
    cmp eax, 0x40000000
    jne fail

    mov rax, cr0
    or eax, 1 << 16
    mov cr0, rax
    mov byte ptr [KEYED], 0xc3
    mov bl, byte ptr [KEYED]
    write_pkru 8
    cmp byte ptr [KEYED], 0xc3
    jne fail
    expect 14, write_denied, 0x23
    mov byte ptr [KEYED], 0xc3
    jmp fail
write_denied:
    and byte ptr [PT+8*(KEYED/4096)], ~2
    invlpg [KEYED]
    expect 14, write_read_only, 0x23
    mov byte ptr [KEYED], 0xc3
    jmp fail
write_read_only:
    or byte ptr [PT+8*(KEYED/4096)], 2
    invlpg [KEYED]
    mov rax, cr0
    and eax, ~(1 << 16)
    mov cr0, rax
    mov byte ptr [KEYED], 0xc3
    write_pkru 4
    expect 14, read_denied, 0x21
    mov bl, byte ptr [KEYED]
    jmp fail
read_denied:
    mov eax, KEYED
    call rax
    and byte ptr [0x10000], ~4
    invlpg [KEYED]
    cmp byte ptr [KEYED], 0xc3
    jne fail
    or byte ptr [0x10000], 4
    invlpg [KEYED]
    mov rax, cr4
    and eax, ~(1 << 22)
    mov cr4, rax
    cmp byte ptr [KEYED], 0xc3
    jne fail
    or eax, (1 << 22) | (1 << 18)
    mov cr4, rax
    mov eax, 1 | (1 << 9)
    xor edx, edx
    xor ecx, ecx
    xsetbv
    mov eax, 1 << 9
    xsave [STATE]
    cmp qword ptr [STATE+512], 1 << 9
    jne fail
    cmp dword ptr [STATE+0xa80], 4
    jne fail
    xsavec [STATE]
    movabs rbx, (1 << 63) | (1 << 9)
    cmp qword ptr [STATE+520], rbx
    jne fail
    cmp dword ptr [STATE+576], 4
    jne fail
    write_pkru 0
    mov eax, 1 << 9
    xrstor [STATE]
#ifndef TEST_ROM
    mov ecx, 100000
1:  dec ecx
    jnz 1b
#endif
check_state:
    xor ecx, ecx
    rdpkru
    cmp eax, 4
    jne fail
    expect 14, restored_key, 0x21
    mov bl, byte ptr [KEYED]
    jmp fail
restored_key:
    mov qword ptr [STATE+512], 0
    mov eax, 1 << 9
    xor edx, edx
    xrstor [STATE]
    rdpkru
    test eax, eax
    jnz fail
    cmp byte ptr [KEYED], 0xc3
    jne fail

    /* PKRU comes first and leaves the next component misaligned. */
    mov eax, 0xd
    xor ecx, ecx
    cpuid
    test eax, 1 << 17
    jz passed
    and eax, 1 << 20
    or eax, 1 | (1 << 9) | (3 << 17)
    xor edx, edx
    xor ecx, ecx
    xsetbv
    lea rdi, [rip+tile_config]
    .byte 0xc4,0xe2,0x78,0x49,0x07 /* ldtilecfg [rdi] */
    mov edi, STATE+128
    mov dword ptr [rdi], 0x12345678
    xor ecx, ecx
    .byte 0xc4,0xe2,0x7b,0x4b,0x04,0x0f /* tileloadd tmm0,[rdi+rcx] */
    write_pkru 8
    mov dword ptr [STATE+584], -1
    mov dword ptr [STATE+704], -1
    mov eax, (1 << 9) | (3 << 17)
    xsavec [STATE]
    cmp dword ptr [STATE+576], 8
    jne fail
    cmp dword ptr [STATE+584], -1
    jne fail
    cmp byte ptr [STATE+640], 1
    jne fail
    cmp dword ptr [STATE+704], 0x12345678
    jne fail
passed:
    mov al, 'P'
    jmp finish

pf:
    cmp r14d, 14
    jne fail
    mov rax, cr2
    cmp rax, KEYED
    jne fail
    jmp with_error
gp:
    cmp r14d, 13
    jne fail
with_error:
    cmp qword ptr [rsp], r13
    jne fail
    add rsp, 8
    jmp resume
ud:
    cmp r14d, 6
    jne fail
resume:
    xor r14d, r14d
    mov qword ptr [rsp], r15
    iretq

fail:
    mov al, 'F'
finish:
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
    .balign 64
tile_config:
    .byte 1
    .zero 15
    .word 4
    .zero 30
    .byte 1
    .zero 15
    .section .note.GNU-stack,"",@progbits
