/* SPDX-License-Identifier: GPL-2.0-or-later */
    .intel_syntax noprefix
    .equ TILEDATA, 0x40000
    .equ AMX, 0x60000
    .equ SCALEDATA, 0x100000
#ifdef TEST_ACE
    .equ TILE_XSTATE, AMX | SCALEDATA
    .equ TILE_XSAVE_SIZE, 0x2b80
#else
    .equ TILE_XSTATE, AMX
    .equ TILE_XSAVE_SIZE, 0x2b00
#endif
    .equ TILE_PAYLOADS, TILE_XSTATE & ~0x20000
    .equ XFD, 0x1c4
    .equ XFD_ERR, 0x1c5

    .text
    .globl _start
_start:
#ifdef TEST_SYSTEM
    lea rsp, [rip+stack_top]
    mov rax, cr0
    and rax, ~12
    mov cr0, rax
    mov rax, cr4
    or rax, 0x40600
    mov cr4, rax
    xor ecx, ecx
    xor edx, edx
#ifdef TEST_AMX_AVX512
    mov eax, TILE_XSTATE | 0xe7
#else
    mov eax, AMX | 7
#endif
    xsetbv
#endif
    xor eax, eax
    cpuid
    cmp eax, 0x1e
    jb fail
    mov eax, 7
    xor ecx, ecx
    cpuid
    and edx, 3 << 24
    cmp edx, 3 << 24
    jne fail
    mov eax, 0xd
    xor ecx, ecx
    cpuid
    and eax, TILE_XSTATE
    cmp eax, TILE_XSTATE
    jne fail
    cmp ebx, TILE_XSAVE_SIZE
    jne fail
    cmp ecx, ebx
    jne fail
    mov eax, 0xd
    mov ecx, 1
    cpuid
    and eax, 20               /* XFD and XGETBV(1) */
    cmp eax, 20
    jne fail
    mov eax, 0xd
    mov ecx, 17
    cpuid
    cmp eax, 64
    jne fail
    cmp ebx, 0xac0
    jne fail
    cmp ecx, 2
    jne fail
    mov eax, 0xd
    mov ecx, 18
    cpuid
    cmp eax, 8192
    jne fail
    cmp ebx, 0xb00
    jne fail
    cmp ecx, 6
    jne fail
    mov eax, 0x1d
    mov ecx, 1
    cpuid
    cmp eax, 0x04002000
    jne fail
    cmp ebx, 0x00080040
    jne fail
    cmp ecx, 16
    jne fail
    mov eax, 0x1e
    xor ecx, ecx
    cpuid
    cmp ebx, 0x4010
    jne fail
#ifdef TEST_AMX_FP
    call check_tmul_features
#endif
#ifdef TEST_ACE
    call check_ace_features
#endif

#ifdef TEST_SYSTEM
    lea rax, [rip+nm_handler]
    mov word ptr [rip+idt+7*16], ax
    mov word ptr [rip+idt+7*16+2], cs
    mov word ptr [rip+idt+7*16+4], 0x8e00
    shr rax, 16
    mov word ptr [rip+idt+7*16+6], ax
    shr rax, 16
    mov dword ptr [rip+idt+7*16+8], eax
    lidt [rip+idtr]
    mov ecx, XFD
    mov eax, TILEDATA
    xor edx, edx
    wrmsr
#else
    /* Read the architecture's reported maximum signal frame size. */
    mov rcx, [rsp]
    lea rbx, [rsp+rcx*8+16]
1:  add rbx, 8
    cmp qword ptr [rbx-8], 0
    jne 1b
2:  cmp qword ptr [rbx], 51     /* AT_MINSIGSTKSZ */
    je 3f
    cmp qword ptr [rbx], 0
    je fail
    add rbx, 16
    jmp 2b
3:  mov rax, [rbx+8]
    cmp rax, TILE_XSAVE_SIZE
    jbe fail
    cmp rax, 16384
    ja fail
    mov [rip+large_stack_size], rax

    mov eax, 13                /* rt_sigaction(SIGILL, &action, NULL, 8) */
    mov edi, 4
    lea rsi, [rip+action]
    xor edx, edx
    mov r10d, 8
    syscall
    test rax, rax
    jnz fail

    mov edi, 0x1021            /* ARCH_GET_XCOMP_SUPP */
    call get_features
    and eax, TILE_XSTATE
    cmp eax, TILE_XSTATE
    jne fail
    mov edi, 0x1022            /* ARCH_GET_XCOMP_PERM */
    call get_features
    and eax, TILE_XSTATE
    cmp eax, 0x20000
    jne fail
    lea rdi, [rip+small_stack]
    call set_stack
    test rax, rax
    jnz fail
    call permit_tiledata
    cmp rax, -28              /* ENOSPC */
    jne fail
#endif

    lea rdi, [rip+config]
    .byte 0xc4,0xe2,0x78,0x49,0x07 /* ldtilecfg [rdi] */
    lea rdi, [rip+input]
    mov ecx, 8
blocked_load:
    .byte 0xc4,0xe2,0x7b,0x4b,0x04,0x0f /* tileloadd tmm0,[rdi+rcx] */
after_blocked_load:
    cmp dword ptr [rip+faults], 1
    jne fail
#ifdef TEST_SYSTEM
    mov ecx, XFD
    xor eax, eax
    xor edx, edx
    wrmsr
#else
    lea rdi, [rip+large_stack]
    call set_stack
    test rax, rax
    jnz fail
    call permit_tiledata
    test rax, rax
    jnz fail
    mov edi, 0x1022
    call get_features
    and eax, TILE_XSTATE
    cmp eax, TILE_XSTATE
    jne fail
    lea rdi, [rip+small_stack]
    call set_stack
    cmp rax, -12              /* ENOMEM */
    jne fail
    ud2                       /* Permission is granted; TILEDATA is still lazy. */
#endif
    lea rdi, [rip+input]
    mov ecx, 8
    .byte 0xc4,0xe2,0x7b,0x4b,0x04,0x0f /* tileloadd tmm0,[rdi+rcx] */
    mov ecx, 1
    xgetbv
    and eax, AMX
    cmp eax, AMX
    jne fail
#ifdef TEST_ACE
    lea rdi, [rip+ace_config]
    ldtilecfg [rdi]
    vmovdqu32 zmm18, [rip+ace_upper]
    vmovdqu32 zmm27, [rip+ace_lower]
    .byte 0x62,0x96,0xec,0x40,0x95,0xc3 /* bsrmovf bsr0,zmm18,zmm27 */
    .byte 0x62,0x93,0xfd,0x48,0x07,0xc3,0 /* tilemovrow tmm0,zmm27,0 */
    mov ecx, 1
    xgetbv
    and eax, TILE_XSTATE
    cmp eax, TILE_XSTATE
    jne fail
#endif
#ifdef TEST_SYSTEM
    mov ecx, XFD
    mov eax, TILEDATA
    xor edx, edx
    wrmsr
#ifdef TEST_ACE
    /* Keep the palette and payload live while the corresponding xstate bit is clear. */
    xor ecx, ecx
    mov eax, AMX | 0xe7
    xsetbv
#endif
    /* Allow the serial frontend to arm the checkpoint breakpoint. */
    mov ecx, 100000
1:  dec ecx
    jnz 1b
#else
    ud2
#endif
check_state:
#ifdef TEST_SYSTEM
    mov ecx, XFD_ERR
    rdmsr
    cmp eax, TILEDATA
    jne fail
    mov ecx, XFD
    rdmsr
    cmp eax, TILEDATA
    jne fail
    xor eax, eax
    wrmsr
#ifdef TEST_ACE
    xor ecx, ecx
    xgetbv
    test eax, SCALEDATA
    jnz fail
    or eax, SCALEDATA
    xsetbv
#endif
#else
    cmp dword ptr [rip+faults], 3
    jne fail
#endif
#ifdef TEST_ACE
    call check_ace_features
    lea rdi, [rip+output]
    .byte 0x62,0xf6,0x7f,0x48,0x95,0x07 /* bsrmovh [rdi],bsr0 */
    mov rax, [rip+ace_upper]
    cmp [rdi], rax
    jne fail
    .byte 0x62,0xf6,0x7e,0x48,0x95,0x07 /* bsrmovl [rdi],bsr0 */
    mov rax, [rip+ace_lower]
    cmp [rdi], rax
    jne fail
    .byte 0x62,0x63,0x7d,0x48,0x07,0xf8,0 /* tilemovrow zmm31,tmm0,0 */
    vmovdqu32 [rdi], zmm31
    cmp [rdi], rax
    jne fail
#else
    lea rdi, [rip+output]
    mov ecx, 8
    .byte 0xc4,0xe2,0x7a,0x4b,0x04,0x0f /* tilestored [rdi+rcx],tmm0 */
    mov rax, [rip+input]
    cmp [rip+output], rax
    jne fail
#endif
#ifdef TEST_AMX_FP
    call check_tmul_features   /* Also verify the feature bits after checkpoint restore. */
    lea rdi, [rip+config_tmul]
    .byte 0xc4,0xe2,0x78,0x49,0x07 /* ldtilecfg [rdi] */
    lea rdi, [rip+e4m3_ones]
    mov ecx, 4
    .byte 0xc4,0xe2,0x7b,0x4b,0x0c,0x0f /* tileloadd tmm1,[rdi+rcx] */
    .byte 0xc4,0xe2,0x7b,0x4a,0x14,0x0f /* tileloaddrs tmm2,[rdi+rcx] */
    lea rdi, [rip+output]
    .byte 0xc4,0xe5,0x69,0xfd,0xc1 /* tdphf8ps tmm0,tmm1,tmm2 */
    .byte 0xc4,0xe2,0x7a,0x4b,0x04,0x0f /* tilestored [rdi+rcx],tmm0 */
    cmp dword ptr [rip+output], 0x40800000
    jne fail
#endif
#ifdef TEST_AMX_AVX512
    .byte 0x62,0x63,0x7d,0x48,0x07,0xf8,0xf0 /* tilemovrow zmm31,tmm0,0xf0 */
    vmovdqu32 [rip+output], zmm31
    cmp dword ptr [rip+output], 0x40800000
    jne fail
    cmp dword ptr [rip+output+60], 0
    jne fail
#endif

#ifdef TEST_SYSTEM
    mov al, 'A'
    jmp halt
fail:
    mov al, 'F'
halt:
    mov dx, 0x3f8
    out dx, al
    mov dx, 0x604
    mov ax, 0x3400
    out dx, ax
    hlt

nm_handler:
    lea rax, [rip+blocked_load]
    cmp [rsp], rax
    jne fail
    lea rax, [rip+after_blocked_load]
    mov [rsp], rax
    inc dword ptr [rip+faults]
    iretq

    .section .rodata
idtr:
    .word 8*16-1
    .quad idt
    .bss
    .balign 16
idt:
    .skip 8*16
    .balign 16
    .skip 4096
stack_top:
#else
    xor edi, edi
    jmp exit
fail:
    mov edi, 1
exit:
    mov eax, 60
    syscall

get_features:
    mov eax, 158
    lea rsi, [rip+features]
    syscall
    test rax, rax
    jnz fail
    mov rax, [rip+features]
    ret
permit_tiledata:
    mov eax, 158
    mov edi, 0x1023
    mov esi, 18
    syscall
    ret
set_stack:
    mov eax, 131
    xor esi, esi
    syscall
    ret

handler:
    mov rax, [rdx+224]         /* uc_mcontext.fpstate */
    inc dword ptr [rip+faults]
    cmp dword ptr [rip+faults], 3
    je 1f
    test dword ptr [rax+472], TILE_PAYLOADS
    jnz fail
    lea rcx, [rip+blocked_load]
    cmp [rdx+168], rcx
    jne 2f
    lea rcx, [rip+after_blocked_load]
    mov [rdx+168], rcx
    ret
1:  mov ecx, [rax+512]
    and ecx, TILE_PAYLOADS
    cmp ecx, TILE_PAYLOADS
    jne fail
#ifdef TEST_ACE
    mov rcx, [rip+ace_lower]
    cmp [rax+0x2b00], rcx
    jne fail
    cmp [rax+0xb00], rcx
    jne fail
    mov rcx, [rip+ace_upper]
    cmp [rax+0x2b40], rcx
    jne fail
#else
    mov rcx, [rip+input]
    cmp [rax+0xb00], rcx
    jne fail
#endif
    lea rdi, [rip+output]
    .byte 0xc4,0xe2,0x79,0x49,0x07 /* sttilecfg [rdi] */
    cmp byte ptr [rdi], 0
    jne fail
2:  add qword ptr [rdx+168], 2 /* Skip UD2. */
    ret
restorer:
    mov eax, 15
    syscall
    jmp fail
    .section .data
    .balign 8
action:
    .quad handler, 0x0c000004, restorer, 0
small_stack:
    .quad altstack, 0, 4096
large_stack:
    .quad altstack, 0
large_stack_size:
    .quad 0
    .bss
    .balign 16
altstack:
    .skip 16384
features:
    .skip 8
#endif

#ifdef TEST_AMX_FP
    .text
check_tmul_features:
    mov eax, 7
    xor ecx, ecx
    cpuid
    cmp eax, 1
    jb fail
    test edx, 1 << 22         /* AMX_BF16 */
    jz fail
    mov eax, 7
    mov ecx, 1
    cpuid
    test eax, 1 << 21         /* AMX_FP16 */
    jz fail
    test edx, 1 << 8          /* AMX_COMPLEX */
    jz fail
    mov eax, 0x1e
    xor ecx, ecx
    cpuid
    cmp eax, 1
    jne fail
    mov eax, 0x1e
    mov ecx, 1
    cpuid
#ifdef TEST_AMX_AVX512
    and eax, 0x19f
    cmp eax, 0x19f           /* Include AMX-AVX512. */
#else
    and eax, 0x11f
    cmp eax, 0x11f
#endif
    jne fail
    ret

    .section .rodata
config_tmul:
    .byte 1
    .zero 15
    .word 4, 4, 4
    .zero 26
    .byte 1, 1, 1
    .zero 13
e4m3_ones:
    .long 0x38383838
#endif

#ifdef TEST_ACE
    .text
check_ace_features:
    mov eax, 7
    mov ecx, 1
    cpuid
    test ecx, 1 << 11
    jz fail
    mov eax, 0x1d
    xor ecx, ecx
    cpuid
    cmp eax, 2
    jne fail
    mov eax, 0x1d
    mov ecx, 2
    cpuid
    cmp eax, 1
    jne fail
    or ebx, ecx
    or ebx, edx
    jne fail
    mov eax, 0x0d
    mov ecx, 20
    cpuid
    cmp eax, 128
    jne fail
    cmp ebx, 0x2b00
    jne fail
    cmp ecx, 2
    jne fail
    mov eax, 0x24
    mov ecx, 1
    cpuid
    test ecx, 1 << 3
    jz fail
    vpternlogd zmm18, zmm18, zmm18, 0xff
    .byte 0x62,0x23,0x7c,0x48,0x3d,0xfa,0x08 /* vunpackb zmm31,zmm18,8 */
    vmovdqu32 [rip+output], zmm31
    cmp dword ptr [rip+output+60], 0x03030303
    jne fail
    ret

    .section .rodata
ace_config:
    .byte 2
    .zero 63
ace_upper:
    .fill 16, 4, 0x5a469273
ace_lower:
    .fill 16, 4, 0xa2cd2f4c
#endif

    .bss
    .balign 64
output:
    .skip 64
faults:
    .skip 4
    .section .rodata
config:
    .byte 1
    .zero 15
    .word 8
    .zero 30
    .byte 1
    .zero 15
input:
    .quad 0x123456789abcdef0
    .section .note.GNU-stack,"",@progbits
