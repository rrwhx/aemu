/* SPDX-License-Identifier: GPL-2.0-or-later
 * FLI encodings from QEMU target/riscv/tcg/insn_trans/trans_rvzfa.c.inc,
 * Copyright (c) 2023 Christoph Müllner, christoph.muellner@vrull.eu.
 * Arithmetic helpers operate on NaN-boxed register contents and accrue flags
 * in env->fp_status, including fused operations with a single rounding step.
 */

#include "qemu/osdep.h"
#include "data-access.h"
#include "insns.h"
#include "fpu/softfloat.h"

static const uint64_t fli_s_table[] = {
    0xffffffffbf800000,  /* -1.0 */
    0xffffffff00800000,  /* minimum positive normal */
    0xffffffff37800000,  /* 1.0 * 2^-16 */
    0xffffffff38000000,  /* 1.0 * 2^-15 */
    0xffffffff3b800000,  /* 1.0 * 2^-8  */
    0xffffffff3c000000,  /* 1.0 * 2^-7  */
    0xffffffff3d800000,  /* 1.0 * 2^-4  */
    0xffffffff3e000000,  /* 1.0 * 2^-3  */
    0xffffffff3e800000,  /* 0.25 */
    0xffffffff3ea00000,  /* 0.3125 */
    0xffffffff3ec00000,  /* 0.375 */
    0xffffffff3ee00000,  /* 0.4375 */
    0xffffffff3f000000,  /* 0.5 */
    0xffffffff3f200000,  /* 0.625 */
    0xffffffff3f400000,  /* 0.75 */
    0xffffffff3f600000,  /* 0.875 */
    0xffffffff3f800000,  /* 1.0 */
    0xffffffff3fa00000,  /* 1.25 */
    0xffffffff3fc00000,  /* 1.5 */
    0xffffffff3fe00000,  /* 1.75 */
    0xffffffff40000000,  /* 2.0 */
    0xffffffff40200000,  /* 2.5 */
    0xffffffff40400000,  /* 3 */
    0xffffffff40800000,  /* 4 */
    0xffffffff41000000,  /* 8 */
    0xffffffff41800000,  /* 16 */
    0xffffffff43000000,  /* 2^7 */
    0xffffffff43800000,  /* 2^8 */
    0xffffffff47000000,  /* 2^15 */
    0xffffffff47800000,  /* 2^16 */
    0xffffffff7f800000,  /* +inf */
    0xffffffff7fc00000,  /* Canonical NaN */
};

static const uint64_t fli_d_table[] = {
    0xbff0000000000000,  /* -1.0 */
    0x0010000000000000,  /* minimum positive normal */
    0x3ef0000000000000,  /* 1.0 * 2^-16 */
    0x3f00000000000000,  /* 1.0 * 2^-15 */
    0x3f70000000000000,  /* 1.0 * 2^-8  */
    0x3f80000000000000,  /* 1.0 * 2^-7  */
    0x3fb0000000000000,  /* 1.0 * 2^-4  */
    0x3fc0000000000000,  /* 1.0 * 2^-3  */
    0x3fd0000000000000,  /* 0.25 */
    0x3fd4000000000000,  /* 0.3125 */
    0x3fd8000000000000,  /* 0.375 */
    0x3fdc000000000000,  /* 0.4375 */
    0x3fe0000000000000,  /* 0.5 */
    0x3fe4000000000000,  /* 0.625 */
    0x3fe8000000000000,  /* 0.75 */
    0x3fec000000000000,  /* 0.875 */
    0x3ff0000000000000,  /* 1.0 */
    0x3ff4000000000000,  /* 1.25 */
    0x3ff8000000000000,  /* 1.5 */
    0x3ffc000000000000,  /* 1.75 */
    0x4000000000000000,  /* 2.0 */
    0x4004000000000000,  /* 2.5 */
    0x4008000000000000,  /* 3 */
    0x4010000000000000,  /* 4 */
    0x4020000000000000,  /* 8 */
    0x4030000000000000,  /* 16 */
    0x4060000000000000,  /* 2^7 */
    0x4070000000000000,  /* 2^8 */
    0x40e0000000000000,  /* 2^15 */
    0x40f0000000000000,  /* 2^16 */
    0x7ff0000000000000,  /* +inf */
    0x7ff8000000000000,  /* Canonical NaN */
};

static const uint16_t fli_h_table[] = {
    0xbc00, 0x0400, 0x0100, 0x0200, 0x1c00, 0x2000, 0x2c00, 0x3000,
    0x3400, 0x3500, 0x3600, 0x3700, 0x3800, 0x3900, 0x3a00, 0x3b00,
    0x3c00, 0x3d00, 0x3e00, 0x3f00, 0x4000, 0x4100, 0x4200, 0x4400,
    0x4800, 0x4c00, 0x5800, 0x5c00, 0x7800, 0x7c00, 0x7c00, 0x7e00,
};

#define FS1 get_fpr(env, a->rs1)
#define FS2 get_fpr(env, a->rs2)
#define FS3 get_fpr(env, a->rs3)

#define ZFA (riscv_cpu_cfg(env)->ext_zfa)
#define SINGLE riscv_has_fp_s(env)
#define DOUBLE riscv_has_fp_d(env)
#define SINGLE_FPR riscv_has_ext(env, RVF)
#define DOUBLE_FPR riscv_has_ext(env, RVD)
#define HALF_FPR (SINGLE_FPR && riscv_cpu_cfg(env)->ext_zfh)
#define HALF (HALF_FPR || riscv_cpu_cfg(env)->ext_zhinx)
#define HALF_MIN_FPR (SINGLE_FPR && (riscv_cpu_cfg(env)->ext_zfh || riscv_cpu_cfg(env)->ext_zfhmin))
#define HALF_MIN (HALF_MIN_FPR || riscv_cpu_cfg(env)->ext_zhinxmin)
#define HALF_TRANSFER (HALF_MIN_FPR || (SINGLE_FPR && riscv_cpu_cfg(env)->ext_zfbfmin))

#define FP_OP(NAME, CHECK, SETTER, ROUND, VALUE)     \
bool trans_##NAME(DisasContext *env, arg_##NAME *a)  \
{                                                    \
    REQUIRE_FP(env, CHECK);                          \
    ROUND;                                           \
    SETTER(env, a->rd, VALUE);                       \
    return true;                                     \
}

#define FP_HALF(NAME, SETTER, ROUND, VALUE) FP_OP(NAME, HALF, SETTER, ROUND, VALUE)
#define NO_ROUND ((void)0)
#define SET_RM gen_set_rm(env, a->rm)
#define FCMP(NAME, CHECK) FP_OP(NAME, CHECK, set_gpr, NO_ROUND, helper_##NAME(env, FS1, FS2))
#define FMINMAX(NAME, CHECK) FP_OP(NAME, CHECK, set_fpr, NO_ROUND, helper_##NAME(env, FS1, FS2))
#define FMA(NAME, CHECK) FP_OP(NAME, CHECK, set_fpr, SET_RM, helper_##NAME(env, FS1, FS2, FS3))
#define FP_UNARY(NAME, CHECK) FP_OP(NAME, CHECK, set_fpr, SET_RM, helper_##NAME(env, FS1))

FCMP(feq_s, SINGLE)
FCMP(feq_d, DOUBLE)
FCMP(flt_s, SINGLE)
FCMP(flt_d, DOUBLE)
FCMP(fle_s, SINGLE)
FCMP(fle_d, DOUBLE)
FCMP(fleq_s, ZFA && SINGLE_FPR)
FCMP(fleq_d, ZFA && DOUBLE_FPR)
FCMP(fltq_s, ZFA && SINGLE_FPR)
FCMP(fltq_d, ZFA && DOUBLE_FPR)
FMINMAX(fmin_s, SINGLE)
FMINMAX(fmin_d, DOUBLE)
FMINMAX(fmax_s, SINGLE)
FMINMAX(fmax_d, DOUBLE)
FMINMAX(fminm_s, ZFA && SINGLE_FPR)
FMINMAX(fminm_d, ZFA && DOUBLE_FPR)
FMINMAX(fmaxm_s, ZFA && SINGLE_FPR)
FMINMAX(fmaxm_d, ZFA && DOUBLE_FPR)
FMA(fmadd_s, SINGLE)
FMA(fmadd_d, DOUBLE)
FMA(fmsub_s, SINGLE)
FMA(fmsub_d, DOUBLE)
FMA(fnmadd_s, SINGLE)
FMA(fnmadd_d, DOUBLE)
FMA(fnmsub_s, SINGLE)
FMA(fnmsub_d, DOUBLE)
FP_UNARY(fround_s, ZFA && SINGLE_FPR)
FP_UNARY(fround_d, ZFA && DOUBLE_FPR)
FP_UNARY(froundnx_s, ZFA && SINGLE_FPR)
FP_UNARY(froundnx_d, ZFA && DOUBLE_FPR)
FP_UNARY(fsqrt_s, SINGLE)
FP_UNARY(fsqrt_d, DOUBLE)
FP_UNARY(fcvt_h_s, HALF_MIN)
FP_UNARY(fcvt_h_d, HALF_MIN && DOUBLE)
FP_UNARY(fcvt_s_h, HALF_MIN)
FP_UNARY(fcvt_d_h, HALF_MIN && DOUBLE)

FP_HALF(fclass_h, set_gpr, NO_ROUND, helper_fclass_h(env, FS1))
FP_OP(fli_h, ZFA && HALF_FPR, set_fpr, NO_ROUND, nanbox_h(env, fli_h_table[a->rs1]))
FMINMAX(fminm_h, ZFA && HALF_FPR)
FMINMAX(fmaxm_h, ZFA && HALF_FPR)
FCMP(fltq_h, ZFA && HALF_FPR)
FCMP(fleq_h, ZFA && HALF_FPR)
FP_UNARY(fround_h, ZFA && HALF_FPR)
FP_UNARY(froundnx_h, ZFA && HALF_FPR)

#define HALF_BINARY(NAME, ROUND) \
    FP_HALF(NAME, set_fpr, ROUND, helper_##NAME(env, FS1, FS2))
HALF_BINARY(fadd_h, SET_RM)
HALF_BINARY(fsub_h, SET_RM)
HALF_BINARY(fmul_h, SET_RM)
HALF_BINARY(fdiv_h, SET_RM)
HALF_BINARY(fmin_h, NO_ROUND)
HALF_BINARY(fmax_h, NO_ROUND)
#undef HALF_BINARY

FCMP(feq_h, HALF)
FCMP(flt_h, HALF)
FCMP(fle_h, HALF)
FMA(fmadd_h, HALF)
FMA(fmsub_h, HALF)
FMA(fnmsub_h, HALF)
FMA(fnmadd_h, HALF)
FP_UNARY(fsqrt_h, HALF)

#define HALF_TO_INT(NAME) FP_HALF(NAME, set_gpr, SET_RM, helper_##NAME(env, FS1))
HALF_TO_INT(fcvt_w_h)
HALF_TO_INT(fcvt_wu_h)
HALF_TO_INT(fcvt_l_h)
HALF_TO_INT(fcvt_lu_h)
#undef HALF_TO_INT

#define INT_TO_HALF(NAME, CONVERT) FP_HALF(NAME, set_fpr, SET_RM, \
    nanbox_h(env, CONVERT(RS1, &env->fp_status)))
INT_TO_HALF(fcvt_h_w, int32_to_float16)
INT_TO_HALF(fcvt_h_wu, uint32_to_float16)
INT_TO_HALF(fcvt_h_l, int64_to_float16)
INT_TO_HALF(fcvt_h_lu, uint64_to_float16)
#undef INT_TO_HALF

bool trans_fcvt_bf16_s(DisasContext *env, arg_fcvt_bf16_s *a)
{
    REQUIRE_FP(env, SINGLE_FPR && riscv_cpu_cfg(env)->ext_zfbfmin);
    SET_RM;
    float32 value = check_nanbox_s(env, FS1);
    set_fpr(env, a->rd, nanbox_h(env, float32_to_bfloat16(value, &env->fp_status)));
    return true;
}

bool trans_fcvt_s_bf16(DisasContext *env, arg_fcvt_s_bf16 *a)
{
    REQUIRE_FP(env, SINGLE_FPR && riscv_cpu_cfg(env)->ext_zfbfmin);
    SET_RM;
    bfloat16 value = check_nanbox_bf16(env, FS1);
    set_fpr(env, a->rd, nanbox_s(env, bfloat16_to_float32(value, &env->fp_status)));
    return true;
}

FP_OP(fclass_s, SINGLE, set_gpr, NO_ROUND, helper_fclass_s(env, FS1))
FP_OP(fclass_d, DOUBLE, set_gpr, NO_ROUND, helper_fclass_d(FS1))
FP_OP(fcvtmod_w_d, ZFA && DOUBLE_FPR, set_gpr, gen_set_rm(env, RISCV_FRM_RTZ), helper_fcvtmod_w_d(env, FS1))
FP_OP(fcvt_wu_s, SINGLE, set_gpr, SET_RM, helper_fcvt_wu_s(env, FS1))
FP_OP(fli_s, ZFA && SINGLE_FPR, set_fpr, NO_ROUND, fli_s_table[a->rs1])
FP_OP(fli_d, ZFA && DOUBLE_FPR, set_fpr, NO_ROUND, fli_d_table[a->rs1])
FP_OP(fmv_x_w, SINGLE_FPR, set_gpr, NO_ROUND, (int32_t)FS1)
FP_OP(fmv_x_h, HALF_TRANSFER, set_gpr, NO_ROUND, (int16_t)FS1)
FP_OP(fmv_h_x, HALF_TRANSFER, set_fpr, NO_ROUND, (UINT64_MAX << 16) | (uint16_t)RS1)
FP_OP(flh, HALF_TRANSFER, set_fpr, NO_ROUND, (UINT64_MAX << 16) | riscv_ld(env, get_address(env, a->rs1, a->imm), 2))

bool trans_fsh(DisasContext *env, arg_fsh *a)
{
    REQUIRE_FP(env, HALF_TRANSFER);
    riscv_st(env, get_address(env, a->rs1, a->imm), 2, FS2);
    return true;
}

/* Sign injection treats an improperly boxed operand as a canonical NaN. */
#define SIGN_H(v) check_nanbox_h(env, (v))
#define SIGN_S(v) check_nanbox_s(env, (v))
#define SIGN_MASK_H UINT64_C(0x8000)
#define SIGN_MASK_S UINT64_C(0x80000000)
#define SIGN_MASK_D (UINT64_C(1) << 63)
#define SIGN_COPY(a, b, mask) (((a) & ~(mask)) | ((b) & (mask)))
#define SIGN_NEG(a, b, mask) SIGN_COPY(a, ~(uint64_t)(b), mask)
#define SIGN_XOR(a, b, mask) ((a) ^ ((b) & (mask)))

#define SIGN_OP_H(NAME, OP) FP_HALF(NAME, set_fpr, NO_ROUND, \
    nanbox_h(env, OP(SIGN_H(FS1), SIGN_H(FS2), SIGN_MASK_H)))
#define SIGN_OP_S(NAME, OP) FP_OP(NAME, SINGLE, set_fpr, NO_ROUND, \
    nanbox_s(env, OP(SIGN_S(FS1), SIGN_S(FS2), SIGN_MASK_S)))
#define SIGN_OP_D(NAME, OP) FP_OP(NAME, DOUBLE, set_fpr, NO_ROUND, \
    OP(FS1, FS2, SIGN_MASK_D))

SIGN_OP_H(fsgnj_h, SIGN_COPY)
SIGN_OP_H(fsgnjn_h, SIGN_NEG)
SIGN_OP_H(fsgnjx_h, SIGN_XOR)
SIGN_OP_S(fsgnj_s, SIGN_COPY)
SIGN_OP_S(fsgnjn_s, SIGN_NEG)
SIGN_OP_S(fsgnjx_s, SIGN_XOR)
SIGN_OP_D(fsgnj_d, SIGN_COPY)
SIGN_OP_D(fsgnjn_d, SIGN_NEG)
SIGN_OP_D(fsgnjx_d, SIGN_XOR)
