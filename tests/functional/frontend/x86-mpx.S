/* SPDX-License-Identifier: GPL-2.0-or-later */
    .intel_syntax noprefix
    .arch .mpx
#ifdef __x86_64__
#define AX rax
#define BX rbx
#define CX rcx
#define DI rdi
#define BOUNDS qword ptr
#define WIDTH 8
#else
#define AX eax
#define BX ebx
#define CX ecx
#define DI edi
#define BOUNDS dword ptr
#define WIDTH 4
#endif

    .equ BNDREGS, 1 << 3
    .equ BNDCSR, 1 << 4
#ifdef TEST_SYSTEM
    .equ state, 0x20000
    .equ directory, 0x21000
    .equ table, 0x22000
    .equ scratch, 0x24000
    .equ IDT, 0x25000
#endif

    .text
    .globl _start
_start:
    mov eax, 7
    xor ecx, ecx
    cpuid
    test ebx, 1 << 14
    jz unavailable
    mov eax, 0xd
    mov ecx, 3
    cpuid
    cmp eax, 64
    jne fail
    cmp ebx, 0x3c0
    jne fail
    mov eax, 0xd
    mov ecx, 4
    cpuid
    cmp eax, 64
    jne fail
    cmp ebx, 0x400
    jne fail

#ifdef TEST_SYSTEM
    cli
    mov r12, rsp
    mov esp, 0x35000
    lea rax, [rip+br]
    mov word ptr [IDT+16*5], ax
    mov word ptr [IDT+16*5+2], cs
    mov word ptr [IDT+16*5+4], 0x8e00
    shr rax, 16
    mov word ptr [IDT+16*5+6], ax
    shr rax, 16
    mov dword ptr [IDT+16*5+8], eax
    mov dword ptr [IDT+16*5+12], 0
    push IDT
    pushw 4095
    lidt [rsp]
    add rsp, 10
    mov rax, cr4
    or eax, 1 << 18
    mov cr4, rax
    mov eax, 1 | BNDREGS | BNDCSR
    xor ecx, ecx
    xor edx, edx
    xsetbv
    mov eax, OFFSET directory+3
    mov ecx, 0xd90
    wrmsr
    rdmsr
    cmp eax, OFFSET directory+3
    jne fail
#endif

    mov DI, OFFSET state
    mov dword ptr [DI+512], BNDCSR
    mov dword ptr [DI+1024], OFFSET directory+3
    mov eax, BNDCSR
    xor edx, edx
    xrstor [DI]

    mov AX, OFFSET table+1
    mov BX, OFFSET directory
    mov BOUNDS [BX], AX
    mov eax, 0x100
    bndmk bnd0, [AX+0xff]
    bndcl bnd0, AX
    bndcu bnd0, [AX+0xff]
    bndmov bnd1, bnd0
    mov DI, OFFSET scratch
    bndmov [DI], bnd1
    cmp BOUNDS [DI], 0x100
    jne fail
    cmp BOUNDS [DI+WIDTH], -0x200
    jne fail
    mov BOUNDS [DI+WIDTH], 0x1ff
    bndmov bnd2, [DI]
    bndcn bnd2, [AX+0xff]

    mov ebx, 0x600
    mov ecx, 0x1234
    .byte 0x0f,0x1b,0x04,0x8b /* bndstx [BX+CX*4],bnd0 ignores the scale. */
    bndldx bnd3, [BX+CX]
    bndmov [DI], bnd3
    cmp BOUNDS [DI], 0x100
    jne fail
    cmp BOUNDS [DI+WIDTH], -0x200
    jne fail
    inc ecx
    bndldx bnd3, [BX+CX]
    bndmov [DI], bnd3
    cmp BOUNDS [DI], 0
    jne fail
    cmp BOUNDS [DI+WIDTH], 0
    jne fail

#if defined(TEST_SYSTEM) && !defined(TEST_ROM)
    mov ecx, 100000
1:  dec ecx
    jnz 1b
#endif
check_state:
    mov DI, OFFSET state
    mov eax, BNDREGS | BNDCSR
    xor edx, edx
    xsave [DI]
    cmp dword ptr [DI+512], BNDREGS | BNDCSR
    jne fail
    cmp dword ptr [DI+0x3c0], 0x100
    jne fail
    cmp dword ptr [DI+0x3c8], -0x200
    jne fail
    cmp dword ptr [DI+0x400], OFFSET directory+3
    jne fail

#ifdef TEST_SYSTEM
    lea r15, [rip+lower_fault]
    mov eax, 0xff
    bndcl bnd0, rax
    jmp fail
lower_fault:
    lea r15, [rip+upper_fault]
    mov eax, 0x200
    bndcu bnd0, rax
    jmp fail
upper_fault:
    lea r15, [rip+noncomplement_fault]
    bndcn bnd2, rax
    jmp fail
noncomplement_fault:
    mov eax, BNDCSR
    xsave [DI]
    cmp qword ptr [DI+1032], 1
    jne fail
    lea r15, [rip+directory_fault]
    mov ebx, 0x100600
    bndldx bnd3, [rbx+rcx]
    jmp fail
directory_fault:
    mov eax, BNDCSR
    xsave [DI]
    cmp qword ptr [DI+1032], OFFSET directory+10
    jne fail
    mov eax, OFFSET directory+1
    mov ecx, 0xd90
    wrmsr
#endif
    mov dword ptr [DI+1024], OFFSET directory+1
    mov eax, BNDCSR
    xrstor [DI]

    xor eax, eax
    bnd jnz fail
    jmp 1f /* The short form preserves bounds even without a BND prefix. */
1:  bndmov [DI], bnd0
    cmp BOUNDS [DI], 0x100
    bnd jne fail
    bnd call bnd_return
    bndmov [DI], bnd0
    cmp BOUNDS [DI], 0x100
    bnd jne fail
    jz 1f
1:  bndmov [DI], bnd0
    cmp BOUNDS [DI], 0
    jne fail
    cmp BOUNDS [DI+WIDTH], 0
    jne fail
    jmp passed
bnd_return:
    bnd ret

#ifdef TEST_SYSTEM
br:
    mov qword ptr [rsp], r15
    iretq
#endif
unavailable:
    mov al, 'U'
    jmp finish
passed:
    mov al, 'B'
    jmp finish
fail:
    mov al, 'F'
finish:
#ifdef TEST_ROM
    out 0xe9, al
    mov rsp, r12
    ret
#elif defined(TEST_SYSTEM)
    mov dx, 0x3f8
    out dx, al
    mov dx, 0x604
    mov ax, 0x3400
    out dx, ax
    hlt
#else
    xor ebx, ebx
    cmp al, 'B'
    sete bl
    xor ebx, 1
#ifdef __x86_64__
    mov edi, ebx
    mov eax, 60
    syscall
#else
    mov eax, 1
    int 0x80
#endif
#endif

#ifndef TEST_SYSTEM
    .bss
    .balign 4096
state:
    .skip 4096
directory:
    .skip 4096
table:
    .skip 8192
scratch:
    .skip 64
#endif
    .section .note.GNU-stack,"",@progbits
