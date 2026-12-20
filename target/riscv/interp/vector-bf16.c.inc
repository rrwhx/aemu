/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * BF16 alternate-format vector operations from QEMU commit ec751ce6a6f.
 * Copyright (c) 2020 T-Head Semiconductor Co., Ltd. All rights reserved.
 */

static uint16_t bfloat16_rsub(uint16_t a, uint16_t b, float_status *s)
{
    return bfloat16_sub(b, a, s);
}

static uint32_t vfwadd16_bf16(uint16_t a, uint16_t b, float_status *s)
{
    return float32_add(bfloat16_to_float32(a, s),
                       bfloat16_to_float32(b, s), s);
}

static uint32_t vfwsub16_bf16(uint16_t a, uint16_t b, float_status *s)
{
    return float32_sub(bfloat16_to_float32(a, s),
                       bfloat16_to_float32(b, s), s);
}

static uint32_t vfwaddw16_bf16(uint32_t a, uint16_t b, float_status *s)
{
    return float32_add(a, bfloat16_to_float32(b, s), s);
}

static uint32_t vfwsubw16_bf16(uint32_t a, uint16_t b, float_status *s)
{
    return float32_sub(a, bfloat16_to_float32(b, s), s);
}

static uint32_t vfwmul16_bf16(uint16_t a, uint16_t b, float_status *s)
{
    return float32_mul(bfloat16_to_float32(a, s),
                       bfloat16_to_float32(b, s), s);
}

static uint16_t fmacc16_bf16(uint16_t a, uint16_t b, uint16_t d,
                             float_status *s)
{
    return bfloat16_muladd(a, b, d, 0, s);
}

static uint16_t fnmacc16_bf16(uint16_t a, uint16_t b, uint16_t d,
                              float_status *s)
{
    return bfloat16_muladd(a, b, d, float_muladd_negate_c |
                                    float_muladd_negate_product, s);
}

static uint16_t fmsac16_bf16(uint16_t a, uint16_t b, uint16_t d,
                             float_status *s)
{
    return bfloat16_muladd(a, b, d, float_muladd_negate_c, s);
}

static uint16_t fnmsac16_bf16(uint16_t a, uint16_t b, uint16_t d,
                              float_status *s)
{
    return bfloat16_muladd(a, b, d, float_muladd_negate_product, s);
}

static uint16_t fmadd16_bf16(uint16_t a, uint16_t b, uint16_t d,
                             float_status *s)
{
    return bfloat16_muladd(d, b, a, 0, s);
}

static uint16_t fnmadd16_bf16(uint16_t a, uint16_t b, uint16_t d,
                              float_status *s)
{
    return bfloat16_muladd(d, b, a, float_muladd_negate_c |
                                    float_muladd_negate_product, s);
}

static uint16_t fmsub16_bf16(uint16_t a, uint16_t b, uint16_t d,
                             float_status *s)
{
    return bfloat16_muladd(d, b, a, float_muladd_negate_c, s);
}

static uint16_t fnmsub16_bf16(uint16_t a, uint16_t b, uint16_t d,
                              float_status *s)
{
    return bfloat16_muladd(d, b, a, float_muladd_negate_product, s);
}

static uint32_t fwnmacc16_bf16(uint16_t a, uint16_t b, uint32_t d,
                               float_status *s)
{
    return float32_muladd(bfloat16_to_float32(a, s),
                          bfloat16_to_float32(b, s), d,
                          float_muladd_negate_c | float_muladd_negate_product,
                          s);
}

static uint32_t fwmsac16_bf16(uint16_t a, uint16_t b, uint32_t d,
                              float_status *s)
{
    return float32_muladd(bfloat16_to_float32(a, s),
                          bfloat16_to_float32(b, s), d,
                          float_muladd_negate_c, s);
}

static uint32_t fwnmsac16_bf16(uint16_t a, uint16_t b, uint32_t d,
                               float_status *s)
{
    return float32_muladd(bfloat16_to_float32(a, s),
                          bfloat16_to_float32(b, s), d,
                          float_muladd_negate_product, s);
}

static bfloat16 frsqrt7_h_bf16(bfloat16 f, float_status *s)
{
    int exp_size = 8, frac_size = 7;
    bool sign = bfloat16_is_neg(f);

    /*
     * frsqrt7(sNaN) = canonical NaN
     * frsqrt7(-inf) = canonical NaN
     * frsqrt7(-normal) = canonical NaN
     * frsqrt7(-subnormal) = canonical NaN
     */
    if (bfloat16_is_signaling_nan(f, s) ||
        (bfloat16_is_infinity(f) && sign) ||
        (bfloat16_is_normal(f) && sign) ||
        (bfloat16_is_zero_or_denormal(f) && !bfloat16_is_zero(f) && sign)) {
        float_raise(float_flag_invalid, s);
        return bfloat16_default_nan(s);
    }

    /* frsqrt7(qNaN) = canonical NaN */
    if (bfloat16_is_quiet_nan(f, s)) {
        return bfloat16_default_nan(s);
    }

    /* frsqrt7(+-0) = +-inf */
    if (bfloat16_is_zero(f)) {
        float_raise(float_flag_divbyzero, s);
        return bfloat16_set_sign(bfloat16_infinity, sign);
    }

    /* frsqrt7(+inf) = +0 */
    if (bfloat16_is_infinity(f) && !sign) {
        return bfloat16_set_sign(bfloat16_zero, sign);
    }

    /* +normal, +subnormal */
    return frsqrt7(f, exp_size, frac_size);
}

static bfloat16 frec7_h_bf16(bfloat16 f, float_status *s)
{
    int exp_size = 8, frac_size = 7;
    bool sign = bfloat16_is_neg(f);

    /* frec7(+-inf) = +-0 */
    if (bfloat16_is_infinity(f)) {
        return bfloat16_set_sign(bfloat16_zero, sign);
    }

    /* frec7(+-0) = +-inf */
    if (bfloat16_is_zero(f)) {
        float_raise(float_flag_divbyzero, s);
        return bfloat16_set_sign(bfloat16_infinity, sign);
    }

    /* frec7(sNaN) = canonical NaN */
    if (bfloat16_is_signaling_nan(f, s)) {
        float_raise(float_flag_invalid, s);
        return bfloat16_default_nan(s);
    }

    /* frec7(qNaN) = canonical NaN */
    if (bfloat16_is_quiet_nan(f, s)) {
        return bfloat16_default_nan(s);
    }

    /* +-normal, +-subnormal */
    return frec7(f, exp_size, frac_size, s);
}

static bool vmfne16_bf16(uint16_t a, uint16_t b, float_status *s)
{
    FloatRelation compare = bfloat16_compare_quiet(a, b, s);
    return compare != float_relation_equal;
}

static bool vmfgt16_bf16(uint16_t a, uint16_t b, float_status *s)
{
    FloatRelation compare = bfloat16_compare(a, b, s);
    return compare == float_relation_greater;
}

static bool vmfge16_bf16(uint16_t a, uint16_t b, float_status *s)
{
    FloatRelation compare = bfloat16_compare(a, b, s);
    return compare == float_relation_greater ||
           compare == float_relation_equal;
}

static target_ulong fclass_h_bf16(uint64_t frs1)
{
    bfloat16 f = frs1;
    bool sign = bfloat16_is_neg(f);

    if (bfloat16_is_infinity(f)) {
        return sign ? 1 << 0 : 1 << 7;
    } else if (bfloat16_is_zero(f)) {
        return sign ? 1 << 3 : 1 << 4;
    } else if (bfloat16_is_zero_or_denormal(f)) {
        return sign ? 1 << 2 : 1 << 5;
    } else if (bfloat16_is_any_nan(f)) {
        float_status s = { }; /* for snan_bit_is_one */
        return bfloat16_is_quiet_nan(f, &s) ? 1 << 9 : 1 << 8;
    } else {
        return sign ? 1 << 1 : 1 << 6;
    }
}

RVVCALL(OPFVV2, vfadd_vv_h_bf16, OP_UUU_H, H2, H2, H2, bfloat16_add)
GEN_VEXT_VV_ENV(vfadd_vv_h_bf16, 2)
RVVCALL(OPFVF2, vfadd_vf_h_bf16, OP_UUU_H, H2, H2, bfloat16_add)
GEN_VEXT_VF(vfadd_vf_h_bf16, 2)
RVVCALL(OPFVV2, vfsub_vv_h_bf16, OP_UUU_H, H2, H2, H2, bfloat16_sub)
GEN_VEXT_VV_ENV(vfsub_vv_h_bf16, 2)
RVVCALL(OPFVF2, vfsub_vf_h_bf16, OP_UUU_H, H2, H2, bfloat16_sub)
GEN_VEXT_VF(vfsub_vf_h_bf16, 2)
RVVCALL(OPFVF2, vfrsub_vf_h_bf16, OP_UUU_H, H2, H2, bfloat16_rsub)
GEN_VEXT_VF(vfrsub_vf_h_bf16, 2)
RVVCALL(OPFVV2, vfwadd_vv_h_bf16, WOP_UUU_H, H4, H2, H2, vfwadd16_bf16)
GEN_VEXT_VV_ENV(vfwadd_vv_h_bf16, 4)
RVVCALL(OPFVF2, vfwadd_vf_h_bf16, WOP_UUU_H, H4, H2, vfwadd16_bf16)
GEN_VEXT_VF(vfwadd_vf_h_bf16, 4)
RVVCALL(OPFVV2, vfwsub_vv_h_bf16, WOP_UUU_H, H4, H2, H2, vfwsub16_bf16)
GEN_VEXT_VV_ENV(vfwsub_vv_h_bf16, 4)
RVVCALL(OPFVF2, vfwsub_vf_h_bf16, WOP_UUU_H, H4, H2, vfwsub16_bf16)
GEN_VEXT_VF(vfwsub_vf_h_bf16, 4)
RVVCALL(OPFVV2, vfwadd_wv_h_bf16, WOP_WUUU_H, H4, H2, H2, vfwaddw16_bf16)
GEN_VEXT_VV_ENV(vfwadd_wv_h_bf16, 4)
RVVCALL(OPFVF2, vfwadd_wf_h_bf16, WOP_WUUU_H, H4, H2, vfwaddw16_bf16)
GEN_VEXT_VF(vfwadd_wf_h_bf16, 4)
RVVCALL(OPFVV2, vfwsub_wv_h_bf16, WOP_WUUU_H, H4, H2, H2, vfwsubw16_bf16)
GEN_VEXT_VV_ENV(vfwsub_wv_h_bf16, 4)
RVVCALL(OPFVF2, vfwsub_wf_h_bf16, WOP_WUUU_H, H4, H2, vfwsubw16_bf16)
GEN_VEXT_VF(vfwsub_wf_h_bf16, 4)
RVVCALL(OPFVV2, vfmul_vv_h_bf16, OP_UUU_H, H2, H2, H2, bfloat16_mul)
GEN_VEXT_VV_ENV(vfmul_vv_h_bf16, 2)
RVVCALL(OPFVF2, vfmul_vf_h_bf16, OP_UUU_H, H2, H2, bfloat16_mul)
GEN_VEXT_VF(vfmul_vf_h_bf16, 2)
RVVCALL(OPFVV2, vfwmul_vv_h_bf16, WOP_UUU_H, H4, H2, H2, vfwmul16_bf16)
GEN_VEXT_VV_ENV(vfwmul_vv_h_bf16, 4)
RVVCALL(OPFVF2, vfwmul_vf_h_bf16, WOP_UUU_H, H4, H2, vfwmul16_bf16)
GEN_VEXT_VF(vfwmul_vf_h_bf16, 4)
RVVCALL(OPFVV3, vfmacc_vv_h_bf16, OP_UUU_H, H2, H2, H2, fmacc16_bf16)
GEN_VEXT_VV_ENV(vfmacc_vv_h_bf16, 2)
RVVCALL(OPFVF3, vfmacc_vf_h_bf16, OP_UUU_H, H2, H2, fmacc16_bf16)
GEN_VEXT_VF(vfmacc_vf_h_bf16, 2)
RVVCALL(OPFVV3, vfnmacc_vv_h_bf16, OP_UUU_H, H2, H2, H2, fnmacc16_bf16)
GEN_VEXT_VV_ENV(vfnmacc_vv_h_bf16, 2)
RVVCALL(OPFVF3, vfnmacc_vf_h_bf16, OP_UUU_H, H2, H2, fnmacc16_bf16)
GEN_VEXT_VF(vfnmacc_vf_h_bf16, 2)
RVVCALL(OPFVV3, vfmsac_vv_h_bf16, OP_UUU_H, H2, H2, H2, fmsac16_bf16)
GEN_VEXT_VV_ENV(vfmsac_vv_h_bf16, 2)
RVVCALL(OPFVF3, vfmsac_vf_h_bf16, OP_UUU_H, H2, H2, fmsac16_bf16)
GEN_VEXT_VF(vfmsac_vf_h_bf16, 2)
RVVCALL(OPFVV3, vfnmsac_vv_h_bf16, OP_UUU_H, H2, H2, H2, fnmsac16_bf16)
GEN_VEXT_VV_ENV(vfnmsac_vv_h_bf16, 2)
RVVCALL(OPFVF3, vfnmsac_vf_h_bf16, OP_UUU_H, H2, H2, fnmsac16_bf16)
GEN_VEXT_VF(vfnmsac_vf_h_bf16, 2)
RVVCALL(OPFVV3, vfmadd_vv_h_bf16, OP_UUU_H, H2, H2, H2, fmadd16_bf16)
GEN_VEXT_VV_ENV(vfmadd_vv_h_bf16, 2)
RVVCALL(OPFVF3, vfmadd_vf_h_bf16, OP_UUU_H, H2, H2, fmadd16_bf16)
GEN_VEXT_VF(vfmadd_vf_h_bf16, 2)
RVVCALL(OPFVV3, vfnmadd_vv_h_bf16, OP_UUU_H, H2, H2, H2, fnmadd16_bf16)
GEN_VEXT_VV_ENV(vfnmadd_vv_h_bf16, 2)
RVVCALL(OPFVF3, vfnmadd_vf_h_bf16, OP_UUU_H, H2, H2, fnmadd16_bf16)
GEN_VEXT_VF(vfnmadd_vf_h_bf16, 2)
RVVCALL(OPFVV3, vfmsub_vv_h_bf16, OP_UUU_H, H2, H2, H2, fmsub16_bf16)
GEN_VEXT_VV_ENV(vfmsub_vv_h_bf16, 2)
RVVCALL(OPFVF3, vfmsub_vf_h_bf16, OP_UUU_H, H2, H2, fmsub16_bf16)
GEN_VEXT_VF(vfmsub_vf_h_bf16, 2)
RVVCALL(OPFVV3, vfnmsub_vv_h_bf16, OP_UUU_H, H2, H2, H2, fnmsub16_bf16)
GEN_VEXT_VV_ENV(vfnmsub_vv_h_bf16, 2)
RVVCALL(OPFVF3, vfnmsub_vf_h_bf16, OP_UUU_H, H2, H2, fnmsub16_bf16)
GEN_VEXT_VF(vfnmsub_vf_h_bf16, 2)
RVVCALL(OPFVV3, vfwnmacc_vv_h_bf16, WOP_UUU_H, H4, H2, H2, fwnmacc16_bf16)
GEN_VEXT_VV_ENV(vfwnmacc_vv_h_bf16, 4)
RVVCALL(OPFVF3, vfwnmacc_vf_h_bf16, WOP_UUU_H, H4, H2, fwnmacc16_bf16)
GEN_VEXT_VF(vfwnmacc_vf_h_bf16, 4)
RVVCALL(OPFVV3, vfwmsac_vv_h_bf16, WOP_UUU_H, H4, H2, H2, fwmsac16_bf16)
GEN_VEXT_VV_ENV(vfwmsac_vv_h_bf16, 4)
RVVCALL(OPFVF3, vfwmsac_vf_h_bf16, WOP_UUU_H, H4, H2, fwmsac16_bf16)
GEN_VEXT_VF(vfwmsac_vf_h_bf16, 4)
RVVCALL(OPFVV3, vfwnmsac_vv_h_bf16, WOP_UUU_H, H4, H2, H2, fwnmsac16_bf16)
GEN_VEXT_VV_ENV(vfwnmsac_vv_h_bf16, 4)
RVVCALL(OPFVF3, vfwnmsac_vf_h_bf16, WOP_UUU_H, H4, H2, fwnmsac16_bf16)
GEN_VEXT_VF(vfwnmsac_vf_h_bf16, 4)
RVVCALL(OPFVV1, vfrsqrt7_v_h_bf16, OP_UU_H, H2, H2, frsqrt7_h_bf16)
GEN_VEXT_V_ENV(vfrsqrt7_v_h_bf16, 2)
RVVCALL(OPFVV1, vfrec7_v_h_bf16, OP_UU_H, H2, H2, frec7_h_bf16)
GEN_VEXT_V_ENV(vfrec7_v_h_bf16, 2)
RVVCALL(OPFVV2, vfmin_vv_h_bf16, OP_UUU_H, H2, H2, H2, bfloat16_minimum_number)
GEN_VEXT_VV_ENV(vfmin_vv_h_bf16, 2)
RVVCALL(OPFVF2, vfmin_vf_h_bf16, OP_UUU_H, H2, H2, bfloat16_minimum_number)
GEN_VEXT_VF(vfmin_vf_h_bf16, 2)
RVVCALL(OPFVV2, vfmax_vv_h_bf16, OP_UUU_H, H2, H2, H2, bfloat16_maximum_number)
GEN_VEXT_VV_ENV(vfmax_vv_h_bf16, 2)
RVVCALL(OPFVF2, vfmax_vf_h_bf16, OP_UUU_H, H2, H2, bfloat16_maximum_number)
GEN_VEXT_VF(vfmax_vf_h_bf16, 2)
GEN_VEXT_CMP_VV_ENV(vmfeq_vv_h_bf16, uint16_t, H2, bfloat16_eq_quiet)
GEN_VEXT_CMP_VF(vmfeq_vf_h_bf16, uint16_t, H2, bfloat16_eq_quiet)
GEN_VEXT_CMP_VV_ENV(vmfne_vv_h_bf16, uint16_t, H2, vmfne16_bf16)
GEN_VEXT_CMP_VF(vmfne_vf_h_bf16, uint16_t, H2, vmfne16_bf16)
GEN_VEXT_CMP_VV_ENV(vmflt_vv_h_bf16, uint16_t, H2, bfloat16_lt)
GEN_VEXT_CMP_VF(vmflt_vf_h_bf16, uint16_t, H2, bfloat16_lt)
GEN_VEXT_CMP_VV_ENV(vmfle_vv_h_bf16, uint16_t, H2, bfloat16_le)
GEN_VEXT_CMP_VF(vmfle_vf_h_bf16, uint16_t, H2, bfloat16_le)
GEN_VEXT_CMP_VF(vmfgt_vf_h_bf16, uint16_t, H2, vmfgt16_bf16)
GEN_VEXT_CMP_VF(vmfge_vf_h_bf16, uint16_t, H2, vmfge16_bf16)
RVVCALL(OPIVV1, vfclass_v_h_bf16, OP_UU_H, H2, H2, fclass_h_bf16)
GEN_VEXT_V(vfclass_v_h_bf16, 2)
RVVCALL(OPFVV1, vfwcvt_f_xu_v_b_bf16, WOP_UU_B, H2, H1, uint8_to_bfloat16)
GEN_VEXT_V_ENV(vfwcvt_f_xu_v_b_bf16, 2)
RVVCALL(OPFVV1, vfwcvt_f_x_v_b_bf16, WOP_UU_B, H2, H1, int8_to_bfloat16)
GEN_VEXT_V_ENV(vfwcvt_f_x_v_b_bf16, 2)
RVVCALL(OPFVV1, vfncvt_xu_f_w_b_bf16, NOP_UU_B, H1, H2, bfloat16_to_uint8)
GEN_VEXT_V_ENV(vfncvt_xu_f_w_b_bf16, 1)
RVVCALL(OPFVV1, vfncvt_x_f_w_b_bf16, NOP_UU_B, H1, H2, bfloat16_to_int8)
GEN_VEXT_V_ENV(vfncvt_x_f_w_b_bf16, 1)
