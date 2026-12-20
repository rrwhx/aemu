/* SPDX-License-Identifier: GPL-2.0-or-later */
    .intel_syntax noprefix
    .text

    .macro entry name, insn:vararg
audit_\name:
    \insn
    .size audit_\name, .-audit_\name
    .endm

    entry ldtilecfg, ldtilecfg [rip+config]
    entry sttilecfg, sttilecfg [rdi]
    lea rsi, [rip+left-4]
    mov r12d, 8
    entry tileloadd, tileloadd tmm1, [rsi+r12*2+4]
    lea rsi, [rip+right+16]
    mov rcx, -16
    entry tileloaddt1, tileloaddt1 tmm2, [rsi+rcx]

    lea rsi, [rip+initial]
    mov ecx, 16
    tileloadd tmm0, [rsi+rcx]
    entry tdpbssd, tdpbssd tmm0, tmm1, tmm2
    entry tilestored, tilestored [rdi+rcx+64], tmm0
    tileloadd tmm0, [rsi+rcx]
    entry tdpbsud, tdpbsud tmm0, tmm1, tmm2
    tilestored [rdi+rcx+96], tmm0
    tileloadd tmm0, [rsi+rcx]
    entry tdpbusd, tdpbusd tmm0, tmm1, tmm2
    tilestored [rdi+rcx+128], tmm0
    tileloadd tmm0, [rsi+rcx]
    entry tdpbuud, tdpbuud tmm0, tmm1, tmm2
    tilestored [rdi+rcx+160], tmm0
    entry tilezero, tilezero tmm0
    tilestored [rdi+rcx+192], tmm0
    entry tilerelease, tilerelease
    sttilecfg [rdi+224]

    .macro load_inputs lhs, rhs
    lea rsi, [rip+\lhs]
    tileloadd tmm1, [rsi+rcx]
    lea rsi, [rip+\rhs]
    tileloadd tmm2, [rsi+rcx]
    .endm
    .macro float_product offset, name, instruction, map5=0
    tileloadd tmm0, [rsi+rcx]
    entry \name, \instruction tmm0, tmm1, tmm2
    .if \map5
    /* Bochs consumes a spurious immediate after each VEX map 5 opcode. */
    nop
    .endif
    tilestored [rdi+rcx+\offset], tmm0
    .endm

    ldmxcsr [rip+mxcsr]
    ldtilecfg [rip+config]
    load_inputs bf16_left, bf16_right
    lea rsi, [rip+fp_initial]
    float_product 288, tdpbf16ps, tdpbf16ps
    load_inputs fp16_left, fp16_right
    lea rsi, [rip+fp_initial]
    float_product 320, tdpfp16ps, tdpfp16ps
    float_product 352, tcmmrlfp16ps, tcmmrlfp16ps
    float_product 384, tcmmimfp16ps, tcmmimfp16ps

    load_inputs fp8_left, fp8_right
    lea rsi, [rip+fp8_initial]
    float_product 416, tdpbf8ps, tdpbf8ps, 1
    float_product 448, tdpbhf8ps, tdpbhf8ps, 1
    float_product 480, tdphbf8ps, tdphbf8ps, 1
    float_product 512, tdphf8ps, tdphf8ps, 1
    stmxcsr [rdi+544]

    load_inputs complex_nans, fp16_right
    tilezero tmm0
    tcmmimfp16ps tmm0, tmm1, tmm2
    tilestored [rdi+rcx+548], tmm0

    load_inputs zeros, zeros
    lea rsi, [rip+negative_subnormal]
    tileloadd tmm0, [rsi+rcx]
    tdpfp16ps tmm0, tmm1, tmm2
    tilestored [rdi+rcx+580], tmm0

    load_inputs bf8_infinities, bf8_ones
    tilezero tmm0
    tdpbf8ps tmm0, tmm1, tmm2
    nop /* Bochs VEX map 5 length workaround. */
    tilestored [rdi+rcx+612], tmm0
    lea rsi, [rip+initial+4]
    entry tileloaddrs, tileloaddrs tmm0, [rsi+rcx-4]
    tilestored [rdi+rcx+644], tmm0
    lea rsi, [rip+initial+16]
    mov rcx, -16
    entry tileloaddrst1, tileloaddrst1 tmm0, [rsi+rcx]
    mov ecx, 16
    tilestored [rdi+rcx+676], tmm0
    call apx_moves
    call row_moves
    call ace_moves
    call ace_outer_products
    tilerelease
    ret

ace_moves:
    add rdi, 1800
    ldtilecfg [rip+ace_config]
    sttilecfg [rdi]
    vmovdqu32 zmm18, [rip+ace_a]
    vmovdqu32 zmm27, [rip+ace_b]
    mov r13d, 0x76543213
    /* Bochs reads the write destination from ModRM.R/M as well as the ZMM. */
    vmovdqa32 zmm7, zmm27
    /* TILEMOVROW tmm7, zmm7, r13d. */
    entry ace_tilemovrow_reg, .byte 0x62, 0xf2, 0x95, 0x48, 0x4a, 0xff
    vmovdqa32 zmm7, zmm18
    /* TILEMOVROW tmm7, zmm7, imm8. */
    entry ace_tilemovrow_imm, .byte 0x62, 0xf3, 0xfd, 0x48, 0x07, 0xff, 0xf9
    tilemovrow zmm31, tmm7, 3
    vmovdqu32 [rdi+64], zmm31
    tilemovrow zmm31, tmm7, 9
    vmovdqu32 [rdi+128], zmm31
    vmovdqa32 zmm7, zmm27
    /* TILEMOVCOL tmm7, zmm7, r13d. */
    entry ace_tilemovcol_reg, .byte 0x62, 0xf2, 0x95, 0x48, 0x4b, 0xff
    vmovdqa32 zmm7, zmm18
    /* TILEMOVCOL tmm7, zmm7, imm8. */
    entry ace_tilemovcol_imm, .byte 0x62, 0xf3, 0xfd, 0x48, 0x2f, 0xff, 0xf9
    tilemovrow zmm31, tmm7, 0
    vmovdqu32 [rdi+192], zmm31
    tilemovrow zmm31, tmm7, 15
    vmovdqu32 [rdi+256], zmm31
    tilemovrow zmm31, tmm7, 3
    vmovdqu32 [rdi+320], zmm31

    /* BSRINIT; BSRMOVL zmm31, bsr0. */
    entry bsrinit, .byte 0xc4, 0xe2, 0xfb, 0x49, 0xc0
    entry bsrmovl_read_reg, .byte 0x62, 0x96, 0x7e, 0x48, 0x95, 0xc7
    vmovdqu32 [rdi+384], zmm31
    /* BSRMOVF bsr0, zmm18, zmm27; BSRMOVH zmm31, bsr0. */
    entry bsrmovf_reg, .byte 0x62, 0x96, 0xec, 0x40, 0x95, 0xc3
    entry bsrmovh_read_reg, .byte 0x62, 0x96, 0x7f, 0x48, 0x95, 0xc7
    vmovdqu32 [rdi+448], zmm31
    /* BSRMOVL [rdi+512], bsr0. */
    entry bsrmovl_read_mem, .byte 0x62, 0xf6, 0x7e, 0x48, 0x95, 0x47, 8
    lea rsi, [rip+ace_a]
    /* BSRMOVF bsr0, zmm27, [rsi]. */
    entry bsrmovf_mem, .byte 0x62, 0xf6, 0xa4, 0x40, 0x95, 0x06
    /* BSRMOVH [rdi+576], bsr0; BSRMOVL zmm31, bsr0. */
    entry bsrmovh_read_mem, .byte 0x62, 0xf6, 0x7f, 0x48, 0x95, 0x47, 9
    .byte 0x62, 0x96, 0x7e, 0x48, 0x95, 0xc7
    vmovdqu32 [rdi+640], zmm31

    /* Replace the upper half from a register and the lower half from memory. */
    entry bsrmovh_write_reg, .byte 0x62, 0xb6, 0xff, 0x48, 0x95, 0xc2
    entry bsrmovl_write_mem, .byte 0x62, 0xf6, 0xfe, 0x48, 0x95, 0x46, 1
    .byte 0x62, 0xf6, 0x7f, 0x48, 0x95, 0x47, 11
    .byte 0x62, 0xf6, 0x7e, 0x48, 0x95, 0x47, 12
    /* Replace the upper half from memory and the lower half from a register. */
    entry bsrmovh_write_mem, .byte 0x62, 0xf6, 0xff, 0x48, 0x95, 0x46, 1
    entry bsrmovl_write_reg, .byte 0x62, 0xb6, 0xfe, 0x48, 0x95, 0xc2
    .byte 0x62, 0xf6, 0x7f, 0x48, 0x95, 0x47, 13
    .byte 0x62, 0xf6, 0x7e, 0x48, 0x95, 0x47, 14
    /* An explicit BSRINIT replaces both populated halves. */
    .byte 0xc4, 0xe2, 0xfb, 0x49, 0xc0
    .byte 0x62, 0xf6, 0x7f, 0x48, 0x95, 0x47, 15
    .byte 0x62, 0xf6, 0x7e, 0x48, 0x95, 0x47, 16
    sub rdi, 1800
    ret

    .balign 64
ace_config:
    .byte 2
    .zero 63
ace_a:
    .set scale, 0x12340000
    .rept 16
    .long scale
    .set scale, scale+1
    .endr
ace_b:
    .set scale, 0x56780000
    .rept 16
    .long scale
    .set scale, scale+1
    .endr

ace_outer_products:
    add rdi, 1800 + 17 * 64
    vmovdqu32 zmm18, [rip+top_i8_a]
    vmovdqu32 zmm27, [rip+top_i8_b]
    vpbroadcastd zmm7, [rip+top_i8_acc]
    .macro outer_result name, opcode, prefix, group=-1
    xor r13d, r13d
1:  /* TILEMOVROW tmm7, zmm7, r13d. */
    .byte 0x62, 0xf2, 0x95, 0x48, 0x4a, 0xff
    inc r13d
    cmp r13d, 16
    jne 1b
    .if \group < 0
    /* Unscaled outer product tmm7, zmm18, zmm27. */
    entry \name, .byte 0x62, 0xb2, (0x24 | \prefix), 0x40, \opcode, 0xfa
    .else
    /* Scaled outer product tmm7, zmm18, zmm27, imm8. */
    entry \name, .byte 0x62, 0xb3, (0x24 | \prefix), 0x40, \opcode, 0xfa, \group
    .endif
    xor r13d, r13d
2:  tilemovrow zmm31, tmm7, r13d
    vmovdqu32 [rdi], zmm31
    add rdi, 64
    inc r13d
    cmp r13d, 16
    jne 2b
    .endm
    outer_result top4bssd, 0x5e, 3
    outer_result top4bsud, 0x5e, 2
    outer_result top4busd, 0x5e, 1
    outer_result top4buud, 0x5e, 0
    vmovdqu32 zmm18, [rip+top_bf16_a]
    vmovdqu32 zmm27, [rip+top_bf16_b]
    vpbroadcastd zmm7, [rip+top_bf16_acc]
    outer_result top2bf16ps, 0x5c, 2
    vmovdqu32 zmm18, [rip+top_scale_a]
    vmovdqu32 zmm27, [rip+top_scale_b]
    /* Write the different A and B scale groups to bsr0. */
    .byte 0x62, 0x96, 0xec, 0x40, 0x95, 0xc3
    vmovdqu32 zmm18, [rip+top_i8_a]
    vmovdqu32 zmm27, [rip+top_i8_b]
    outer_result top4mxbssps, 0x8f, 3, 0x19 /* A=1, B=3. */
    vmovdqu32 zmm18, [rip+top_fp8_a]
    vmovdqu32 zmm27, [rip+top_fp8_b]
    outer_result top4mxbf8ps, 0x8d, 0, 0xec /* A=0, B=1, with ignored bits set. */
    outer_result top4mxbhf8ps, 0x8d, 3, 0x12 /* A=2, B=2. */
    outer_result top4mxhbf8ps, 0x8d, 2, 0x03 /* A=3, B=0. */
    outer_result top4mxhf8ps, 0x8d, 1, 0x19 /* A=1, B=3. */
    stmxcsr [rdi]
    sub rdi, 1800 + 17 * 64 + 10 * 1024
    ret

    .balign 64
top_i8_a:
    .set value, 0x807f02fb
    .rept 16
    .long value
    .set value, value+0x01020301
    .endr
top_i8_b:
    .set value, 0x76fd807f
    .rept 16
    .long value
    .set value, value-0x02010104
    .endr
top_i8_acc:
    .long 0x7ffffffe
top_bf16_acc:
    .long 0x3f800000
top_bf16_a:
    .short 0x3f80, 0x4000, 0x3f80, 0xbf80, 0x7f80, 0, 0x7fc2, 0x3f80
    .short 0x0080, 0, 0x0001, 0, 0x3f80, 0x8000, 0x7f80, 0xff80
    .short 0xc040, 0x3f00, 0x4000, 0x3f00, 0xbf80, 0xc000, 0x42a0, 0x4180
    .short 0x4980, 0xc080, 0x8000, 0, 0x4000, 0x3f00, 0x0001, 0x8001
top_bf16_b:
    .short 0x3f80, 0x3f80, 0, 0x4000, 0x7f80, 0, 0x3f80, 0xc000
    .short 0x3f80, 0xbf80, 0x7fc3, 0, 0x7f00, 0x3f80, 0x0080, 0xff80
    .short 0x4000, 0x3f80, 0x4000, 0x4040, 0xbf80, 0x4000, 0xc0a0, 0x4980
    .short 0x4200, 0x3f80, 0, 0x8000, 0x3f80, 0x3f00, 0x0001, 0x8001
top_scale_a:
    .set group_row, 0
    .rept 13
    .byte 127+(group_row & 3), 126+(group_row & 1), 127-(group_row & 3), 128+(group_row & 3)
    .set group_row, group_row+1
    .endr
    .long 0, 0xfefefefe, 0xffffffff
top_scale_b:
    .set group_col, 0
    .rept 13
    .byte 126-(group_col & 3), 127+(group_col & 1), 128-(group_col & 3), 127+(group_col & 3)
    .set group_col, group_col+1
    .endr
    .long 0, 0xfefefefe, 0xffffffff
top_fp8_a:
    .long 0x3c3801bc, 0x3c3cfc7c, 0x81003c7f, 0x7b7b7b7b
    .long 0x01010101, 0x3878b8f8, 0x7e80807e, 0x245abab8
    .long 0x3c380100, 0x00000000, 0xbcbc3c3c, 0xfe017f3f
    .long 0x75747574, 0x0f010a0b, 0x3c3c3c3c, 0x01018181
top_fp8_b:
    .long 0x3c3c3c3c, 0x3c3c0000, 0x3c3c003c, 0x7b7b7b7b
    .long 0x01010101, 0xb87a3878, 0x0f017e81, 0x24b85aba
    .long 0xff380100, 0x00000000, 0xbcbc3c3c, 0xfe017f3f
    .long 0x75747574, 0x0f010a0b, 0x3c3c3c3c, 0x81018101

apx_moves:
    mov eax, 7
    mov ecx, 1
    cpuid
    test edx, 1 << 21
    jz 1f
    lea r17, [rip+config+16]
    entry apx_ldtilecfg, ldtilecfg [r17-16]
    mov r16, rdi
    entry apx_sttilecfg, sttilecfg [r16+708]
    mov ecx, 16
    mov r20d, 16
    lea r18, [rip+initial+4]
    entry apx_tileloadd, tileloadd tmm0, [r18+r20-4]
    tilestored [rdi+rcx+772], tmm0
    lea r18, [rip+initial]
    entry apx_tileloaddt1, tileloaddt1 tmm0, [r18+r20]
    tilestored [rdi+rcx+804], tmm0
    entry apx_tileloaddrs, tileloaddrs tmm0, [r18+r20]
    tilestored [rdi+rcx+836], tmm0
    entry apx_tileloaddrst1, tileloaddrst1 tmm0, [r18+r20]
    entry apx_tilestored, tilestored [r16+r20+868], tmm0
1:  ret

row_moves:
    ldtilecfg [rip+row_config]
    lea rsi, [rip+row_data]
    mov ecx, 64
    tileloadd tmm7, [rsi+rcx]
    mov r13d, 0x123456f0       /* Ignore all but the low four selector bits. */
    .set dst_offset, 900
    .macro row_result name, instruction, selector
    entry \name, \instruction zmm31, tmm7, \selector
    vmovdqu32 [rdi+dst_offset], zmm31
    .set dst_offset, dst_offset+64
    .endm
    row_result tilemovrow_r, tilemovrow, r13d
    row_result tilemovrow_i, tilemovrow, 0xe1
    row_result tcvtrowd2ps_r, tcvtrowd2ps, r13d
    row_result tcvtrowd2ps_i, tcvtrowd2ps, 0xe1
    row_result tcvtrowps2bf16h_r, tcvtrowps2bf16h, r13d
    row_result tcvtrowps2bf16h_i, tcvtrowps2bf16h, 0xe1
    row_result tcvtrowps2bf16l_r, tcvtrowps2bf16l, r13d
    row_result tcvtrowps2bf16l_i, tcvtrowps2bf16l, 0xe1
    row_result tcvtrowps2phh_r, tcvtrowps2phh, r13d
    row_result tcvtrowps2phh_i, tcvtrowps2phh, 0xe1
    row_result tcvtrowps2phl_r, tcvtrowps2phl, r13d
    row_result tcvtrowps2phl_i, tcvtrowps2phl, 0xe1

    tilemovrow zmm31, tmm7, 0xf3
    vmovdqu32 [rdi+dst_offset], zmm31
    mov r13d, 0x76543213
    tcvtrowd2ps zmm31, tmm7, r13d
    vmovdqu32 [rdi+dst_offset+64], zmm31
    stmxcsr [rdi+dst_offset+128]
    ret

    .balign 64
config:
    .byte 1, 0
    .zero 14
    .word 12, 8, 12, 0, 0, 0, 0, 0
    .zero 16
    .byte 2, 2, 2, 0, 0, 0, 0, 0
    .zero 8
left:
    .byte 0x80, 0x7f, 0xfd, 0x12, 0xfa, 0x11, 0xd5, 0xf1
    .zero 8
    .byte 0x7b, 0x90, 0xff, 0x01, 0x26, 0x80, 0x44, 0x03
    .zero 8
right:
    /* The guest loads this matrix with a negative stride. */
    .byte 0xfe, 0x22, 0x33, 0xdd, 0xd7, 0xf4, 0x02, 0x23, 0x91, 0xf5, 0xbe, 0x47
    .zero 4
    .byte 0x01, 0xff, 0x80, 0xf0, 0xd9, 0x04, 0x10, 0x53, 0xea, 0xf2, 0x41, 0xca
    .zero 4
initial:
    .long 0xfffffff0, 0x7ffffffa, 0x80000000, 0
    .long 0, 0x12345678, 0xfedcba98, 0
mxcsr:
    .long 0x6000 /* Guest rounding toward zero with all exceptions unmasked. */
bf16_left:
    .word 0x4b80, 0x3f80, 0xcb80, 0, 0, 0, 0, 0
    .word 1, 0x0080, 0x3f80, 0x4000, 0, 0, 0, 0
bf16_right:
    .word 0x3f80, 0x3f80, 0x4000, 0xc040, 0x7e80, 0, 0, 0
    .word 0x3f80, 0x3f80, 0x3f80, 0x4000, 0, 0, 0, 0
fp16_left:
    .word 0x6c00, 0x3c00, 0xec00, 0, 0, 0, 0, 0
    .word 1, 0x4000, 0x8001, 0x4400, 0, 0, 0, 0
fp16_right:
    .word 0x6c00, 0x3c00, 0x4000, 0xc200, 0x3c00, 0, 0, 0
    .word 0x6c00, 0x3c00, 0x3c00, 0x4000, 0, 0, 0, 0
fp_initial:
    .long 0, 0x3f800000, 0, 0
    .long 0xbf800000, 0x3f800000, 0, 0
fp8_left:
    .byte 0x7b, 0x7b, 0x7b, 1, 0, 1, 0x81, 0x7b
    .zero 8
    .byte 0x7c, 0x3c, 0x3c, 0x40, 0x3c, 1, 0x81, 0x7b
    .zero 8
fp8_right:
    .byte 0x7b, 0x7b, 0x7b, 1, 0, 0x3c, 1, 0x81, 0x3c, 0x3c, 0, 0x3c
    .zero 4
    .byte 0, 1, 0x81, 0x7b, 0x3c, 0x3c, 1, 0x3c, 1, 1, 0x7f, 0
    .zero 4
fp8_initial:
    .long 0, 0x3f800000, 0x7fc98765, 0
    .long 0xbf800000, 0x3f800000, 0, 0
complex_nans:
    .word 0x7e10, 0x7e20, 0, 0, 0, 0, 0, 0
zeros:
    .zero 32
negative_subnormal:
    .long 0x80000001, 0, 0, 0
    .zero 16
bf8_infinities:
    .byte 0x7c, 0xfc, 0x7c, 0
    .zero 28
bf8_ones:
    .long 0x3c3c3c3c, 0x3c3c3c3c, 0x3c3c3c3c, 0
    .long 0x3c3c3c3c, 0x3c3c3c3c, 0x3c3c3c3c, 0
    .balign 64
row_config:
    .byte 1
    .zero 15
    .word 0, 0, 0, 0, 0, 0, 0, 44
    .zero 16
    .byte 0, 0, 0, 0, 0, 0, 0, 2
    .zero 8
row_data:
    .long 0x01000001, 0x01000003, 0xff000003, 0x80000000, 0x7fffffff, 0x7f800000
    .long 0xffc12345, 0x33800000, 1, 0x3f808000, 0x3f818000
    .zero 20
    .long 0xfeffffff, 0xfefffffd, 0x7fa12345, 0xff800000, 0x387fc000, 0x387fe000
    .long 0x80000001, 0x477fe000, 0x477ff000, 0x3f801000, 0x3f803000
    .zero 20
