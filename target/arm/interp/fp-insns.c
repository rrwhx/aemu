/* A64 scalar floating point. Armv8-A uses IEEE status for both formats. */

#include "qemu/osdep.h"
#include "fp.h"

/* Immediate expansion shared by the scalar and Advanced SIMD handlers. */
uint64_t aarch64_fp_imm(unsigned imm, unsigned bits) {
    unsigned e = bits == 64 ? 11 : bits == 32 ? 8
                                              : 5;
    unsigned f = bits - e - 1;
    uint64_t exp = ((imm & 64) ? ones(e - 1) & ~3ULL : 1ULL << (e - 1)) | (imm >> 4 & 3);
    return ((uint64_t)(imm >> 7) << (e + f)) | (exp << f) | ((uint64_t)(imm & 15) << (f - 4));
}

float_status aarch64_fp_lane_status(const CPUArchState* a, unsigned bits) {
    float_status s = aarch64_fp_status(a);

    if (bits == 16) {
        s.flush_to_zero = s.flush_inputs_to_zero = (a->fpcr & (1U << 19)) != 0;
    }
    return s;
}

float_status aarch64_fp_status(const CPUArchState* a) {
    bool flush = a->fpcr & (1U << 24);
    return (float_status){
        .float_rounding_mode = aarch64_fp_rounding_mode(a->fpcr >> 22 & 3),
        .tininess_before_rounding = true,
        .ftz_before_rounding = float_ftz_before_rounding,
        .flush_to_zero = flush,
        .flush_inputs_to_zero = flush,
        .default_nan_mode = (a->fpcr >> 25) & 1,
        .default_nan_pattern = 0x40,
        .float_2nan_prop_rule = float_2nan_prop_s_ab,
        .float_3nan_prop_rule = float_3nan_prop_s_cab,
        .float_infzeronan_rule = float_infzeronan_dnan_if_qnan,
    };
}

void aarch64_fp_accumulate(CPUArchState* a, const float_status* s) {
    unsigned flags = s->float_exception_flags;
    a->fpsr |= flags & 31;
    if (flags & float_flag_input_denormal_flushed) {
        a->fpsr |= 1U << 7;
    }
    if (flags & float_flag_output_denormal_flushed) {
        a->fpsr |= 1U << 3;
    }
}

void aarch64_fp_accumulate_lanes(CPUArchState* a, float_status* s, unsigned bits) {
    if (bits == 16) {
        s->float_exception_flags &= ~float_flag_input_denormal_flushed;
    }
    aarch64_fp_accumulate(a, s);
}

A64_HANDLER(FJCVTZS) {
    if (!dc_isar_feature(aa64_jscvt, ctx)) {
        return false;
    }
    if (!fp_traps(ctx)) {
        CPUArchState* a = cpu_env(ctx->cpu);
        float64 value = vreg(a, p->rn)[0];
        float_status s = aarch64_fp_status(a);
        uint32_t result = float64_to_int32_modulo(value, float_round_to_zero, &s);
        bool exact = !(s.float_exception_flags &
                       (float_flag_inexact | float_flag_invalid | float_flag_input_denormal_flushed)) &&
                     value != UINT64_C(0x8000000000000000);

        putreg(a, p->rd, result, 32);
        set_nzcv(a, (exact ? Z_FLAG : 0));
        aarch64_fp_accumulate(a, &s);
    }
    return true;
}

uint64_t aarch64_fp_round_integral(unsigned bits, uint64_t value, bool exact, float_status* s) {
    unsigned saved_flags = s->float_exception_flags;
    uint64_t result = FP_LANE(bits, round_to_int, value, s);
    if (!exact) {
        s->float_exception_flags = saved_flags | (s->float_exception_flags & ~float_flag_inexact);
    }
    return result;
}

uint64_t aarch64_fp_round_range(unsigned bits, uint64_t value, unsigned intbits, float_status* s) {
    bool dbl = bits == 64;
    unsigned frac = dbl ? 52 : 23;
    uint64_t sign = UINT64_C(1) << (dbl ? 63 : 31);
    uint64_t limit = (uint64_t)((dbl ? 1022 : 126) + intbits) << frac;
    unsigned saved_flags = s->float_exception_flags;
    uint64_t result = FP_OP(dbl, round_to_int, value, s);

    if ((result & ~sign) < limit || result == (sign | limit)) {
        return result;
    }
    s->float_exception_flags = saved_flags | float_flag_invalid;
    return sign | limit;
}

static bool round_in_range(DisasContext* ctx, unsigned rd, unsigned rn,
                           unsigned esz, unsigned count, unsigned intbits, bool toward_zero) {
    if (!dc_isar_feature(aa64_frintts, ctx) || !count) {
        return false;
    }
    if (!fp_traps(ctx)) {
        CPUArchState* a = cpu_env(ctx->cpu);
        unsigned bits = 8U << esz;
        uint64_t result[2] = {0};
        float_status s = aarch64_fp_status(a);

        if (toward_zero) {
            s.float_rounding_mode = float_round_to_zero;
        }
        for (unsigned i = 0; i < count; i++) {
            uint64_t value = lane(vreg(a, rn), i, bits);

            set_lane(result, i, bits, aarch64_fp_round_range(bits, value, intbits, &s));
        }
        a64_write_v(a, rd, result[0], result[1]);
        aarch64_fp_accumulate(a, &s);
    }
    return true;
}

#define FRINT(name, bits, zero)                                               \
    TRANS(name##_s, round_in_range(ctx, p->rd, p->rn, p->esz, 1, bits, zero)) \
    TRANS(name##_v, (p->q || p->esz == 2) &&                                  \
                        round_in_range(ctx, p->rd, p->rn, p->esz, (8 << p->q) >> p->esz, bits, zero))

FRINT(FRINT32Z, 32, true)
FRINT(FRINT32X, 32, false)
FRINT(FRINT64Z, 64, true)
FRINT(FRINT64X, 64, false)
#undef FRINT

static unsigned fp_compare(unsigned bits, uint64_t n, uint64_t m, bool signal, float_status* s) {
    FloatRelation cmp =
        signal ? FP_LANE(bits, compare, n, m, s) : FP_LANE(bits, compare_quiet, n, m, s);
    static const unsigned nzcv[] = {8, 6, 2, 3};
    return nzcv[cmp + 1];
}

bool aarch64_fp_binary(unsigned bits, unsigned op, uint64_t n, uint64_t m, float_status* s,
                       uint64_t* out) {
    switch (op) {
    case 0:
        *out = FP_LANE(bits, mul, n, m, s);
        break;
    case 1:
        *out = FP_LANE(bits, div, n, m, s);
        break;
    case 2:
        *out = FP_LANE(bits, add, n, m, s);
        break;
    case 3:
        *out = FP_LANE(bits, sub, n, m, s);
        break;
    case 4:
        *out = FP_LANE(bits, max, n, m, s);
        break;
    case 5:
        *out = FP_LANE(bits, min, n, m, s);
        break;
    case 6:
        *out = FP_LANE(bits, maxnum, n, m, s);
        break;
    case 7:
        *out = FP_LANE(bits, minnum, n, m, s);
        break;
    case 8: /* FNMUL flips the sign of the rounded product. */
        *out = FP_LANE(bits, mul, n, m, s) ^ (UINT64_C(1) << (bits - 1));
        break;
    default:
        return false;
    }
    return true;
}

uint64_t aarch64_fp_scale(unsigned bits, uint64_t value, uint64_t exponent, float_status* s) {
    int64_t shift = sext(exponent, bits);
    return FP_LANE(bits, scalbn, value, MIN(MAX(shift, -0x10000), 0x10000), s);
}

bfloat16 aarch64_bfloat_binary(unsigned op, bfloat16 n, bfloat16 m, float_status* s) {
    switch (op) {
    case 0:
        return bfloat16_mul(n, m, s);
    case 2:
        return bfloat16_add(n, m, s);
    case 3:
        return bfloat16_sub(n, m, s);
    case 4:
        return bfloat16_max(n, m, s);
    case 5:
        return bfloat16_min(n, m, s);
    case 6:
        return bfloat16_maxnum(n, m, s);
    case 7:
        return bfloat16_minnum(n, m, s);
    case 10:
        return bfloat16_scalbn(n, sext(m, 16), s);
    default:
        g_assert_not_reached();
    }
}

uint64_t aarch64_fp_clamp(unsigned bits, bool bfloat, uint64_t value, uint64_t low,
                          uint64_t high, float_status* s) {
    /* Operand order controls which NaN is propagated. */
    if (bfloat) {
        return bfloat16_minnum(bfloat16_maxnum(low, value, s), high, s);
    }
    return FP_LANE(bits, minnum, FP_LANE(bits, maxnum, low, value, s), high, s);
}

uint64_t aarch64_fp_convert_precision(unsigned src, unsigned dst, uint64_t x,
                                      bool ieee, float_status* s) {
    uint64_t result;

    if (src == 16) {
        bool flush = s->flush_inputs_to_zero;
        s->flush_inputs_to_zero = false;
        result = dst == 32 ? float16_to_float32(x, ieee, s) : float16_to_float64(x, ieee, s);
        s->flush_inputs_to_zero = flush;
    } else if (dst == 16) {
        bool flush = s->flush_to_zero;
        s->flush_to_zero = false;
        result = src == 32 ? float32_to_float16(x, ieee, s) : float64_to_float16(x, ieee, s);
        s->flush_to_zero = flush;
    } else {
        result = src == 32 ? float32_to_float64(x, s) : float64_to_float32(x, s);
    }
    return result;
}

uint64_t aarch64_fp_mul_extended(unsigned bits, uint64_t n, uint64_t m, float_status* s) {
    n = FP_LANE(bits, squash_input_denormal, n, s);
    m = FP_LANE(bits, squash_input_denormal, m, s);
    if ((FP_LANE(bits, is_zero, n) && FP_LANE(bits, is_infinity, m)) ||
        (FP_LANE(bits, is_zero, m) && FP_LANE(bits, is_infinity, n))) {
        uint64_t sign = UINT64_C(1) << (bits - 1);
        uint64_t two = bits == 16 ? float16_two : bits == 64 ? float64_two
                                                             : float32_two;
        return ((n ^ m) & sign) | two;
    }
    return FP_LANE(bits, mul, n, m, s);
}

uint64_t aarch64_fp_reciprocal_step(unsigned bits, bool root, uint64_t n, uint64_t m, float_status* s) {
    bool dbl = bits == 64;
    uint64_t two = bits == 16 ? float16_two : dbl ? float64_two
                                                  : float32_two;
    n = FP_LANE(bits, squash_input_denormal, n, s);
    m = FP_LANE(bits, squash_input_denormal, m, s);
    if ((FP_LANE(bits, is_zero, n) && FP_LANE(bits, is_infinity, m)) ||
        (FP_LANE(bits, is_zero, m) && FP_LANE(bits, is_infinity, n))) {
        uint64_t one_and_half = bits == 16 ? float16_one_point_five : dbl ? float64_one_point_five
                                                                          : float32_one_point_five;
        return root ? one_and_half : two;
    }
    n ^= UINT64_C(1) << (bits - 1);
    if (root) {
        uint64_t three = bits == 16 ? float16_three : dbl ? float64_three
                                                          : float32_three;
        return FP_LANE(bits, muladd_scalbn, n, m, three, -1, 0, s);
    }
    return FP_LANE(bits, muladd, n, m, two, 0, s);
}

uint64_t aarch64_fp_reciprocal_exponent(unsigned bits, uint64_t x, float_status* s) {
    if (FP_LANE(bits, is_any_nan, x)) {
        return FP_LANE(bits, add, x, x, s);
    }
    x = FP_LANE(bits, squash_input_denormal, x, s);
    unsigned exp_bits = bits == 16 ? 5 : bits == 64 ? 11
                                                    : 8;
    uint64_t sign = UINT64_C(1) << (bits - 1);
    uint64_t exp_mask = (sign - 1) & ~ones(bits - exp_bits - 1);
    uint64_t exp = x & exp_mask;
    return (x & sign) | ((exp ? ~exp : ~(sign >> exp_bits)) & exp_mask);
}

uint64_t aarch64_fp_to_int(unsigned bits, uint64_t v, bool uns, unsigned width, FloatRoundMode rm,
                           int scale, float_status* s) {
    if (FP_LANE(bits, is_any_nan, v)) {
        float_raise(float_flag_invalid, s);
        return 0;
    }
    if (width == 16) {
        return uns ? float16_to_uint16_scalbn(v, rm, scale, s)
                   : float16_to_int16_scalbn(v, rm, scale, s);
    }
    if (width == 64) {
        if (uns) {
            return FP_LANE(bits, to_uint64_scalbn, v, rm, scale, s);
        }
        return FP_LANE(bits, to_int64_scalbn, v, rm, scale, s);
    }
    if (uns) {
        return FP_LANE(bits, to_uint32_scalbn, v, rm, scale, s);
    }
    return FP_LANE(bits, to_int32_scalbn, v, rm, scale, s);
}

uint64_t aarch64_int_to_fp(unsigned bits, uint64_t value, bool uns, int scale, float_status* s) {
    if (bits == 16) {
        return uns ? uint64_to_float16_scalbn(value, scale, s)
                   : int64_to_float16_scalbn(value, scale, s);
    }
    if (bits == 32) {
        return uns ? uint64_to_float32_scalbn(value, scale, s)
                   : int64_to_float32_scalbn(value, scale, s);
    }
    return uns ? uint64_to_float64_scalbn(value, scale, s)
               : int64_to_float64_scalbn(value, scale, s);
}

static bool scalar_fp(CPUArchState* a, uint32_t i) {
    unsigned rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31;
    unsigned type = i >> 22 & 3, width = 32U << (i >> 31);
    unsigned bits = type == 3 ? 16 : type == 1 ? 64
                                               : 32;
    uint64_t n = vreg(a, rn)[0], m = vreg(a, rm)[0], v;
    uint64_t sign = UINT64_C(1) << (bits - 1);
    float_status s = aarch64_fp_lane_status(a, bits);

    if ((i & 0xfffefc00) == 0x9eae0000) { /* FMOV Xd,Vn.D[1] and reverse */
        if (rm & 1) {
            a64_write_v(a, rd, vreg(a, rd)[0], reg(a, rn));
        } else {
            putreg(a, rd, vreg(a, rn)[1], 64);
        }
        return true;
    }
    if ((i & 0xff207c00) == 0x1e204000 && (i >> 17 & 15) == 1) {
        unsigned target = i >> 15 & 3;
        bool ieee = !(a->fpcr & (1U << 26));
        if (target == type || type == 2 || target == 2) {
            return false;
        }
        if (type == 3) {
            s = aarch64_fp_status(a);
        }
        unsigned dst = target == 3 ? 16 : 32U << target;
        v = aarch64_fp_convert_precision(bits, dst, n, ieee, &s);
    } else if (type == 2 || (type == 3 && !cpu_isar_feature(aa64_fp16, a))) {
        return false;
    } else if ((i & 0xff000000) == 0x1f000000) {
        uint64_t acc = vreg(a, i >> 10 & 31)[0];
        if (i & (1 << 21)) {
            acc ^= sign;
            n ^= sign;
        }
        if (i & (1 << 15)) {
            n ^= sign;
        }
        v = FP_LANE(bits, muladd, n, m, acc, 0, &s);
    } else if ((i & 0x7f20fc00) == 0x1e200000 || (i & 0x7f200000) == 0x1e000000) {
        bool fixed = !(i & (1 << 21));
        int scale = fixed ? 64 - (int)(i >> 10 & 63) : 0;
        if (scale > (int)width) {
            return false;
        }
        if (rm == 2 || rm == 3) {
            uint64_t gpr = reg(a, rn) & ones(width);
            if (rm == 2) {
                int64_t x = sext(gpr, width);
                v = aarch64_int_to_fp(bits, x, false, -scale, &s);
            } else {
                v = aarch64_int_to_fp(bits, gpr, true, -scale, &s);
            }
        } else if (!fixed && (rm == 6 || rm == 7) && (bits == 16 || bits == width)) {
            if (rm == 6) {
                putreg(a, rd, n & ones(bits), width);
                return true;
            }
            v = reg(a, rn) & ones(bits);
        } else {
            FloatRoundMode rounding;
            switch (rm & ~1U) {
            case 0:
                rounding = float_round_nearest_even;
                break;
            case 4:
                rounding = float_round_ties_away;
                break;
            case 8:
                rounding = float_round_up;
                break;
            case 16:
                rounding = float_round_down;
                break;
            case 24:
                rounding = float_round_to_zero;
                break;
            default:
                return false;
            }
            if (fixed && rounding != float_round_to_zero) {
                return false;
            }
            putreg(a, rd, aarch64_fp_to_int(bits, n, rm & 1, width, rounding, scale, &s), width);
            aarch64_fp_accumulate_lanes(a, &s, bits);
            return true;
        }
    } else if ((i & 0xff201fe0) == 0x1e201000) {
        v = aarch64_fp_imm(i >> 13 & 255, bits);
    } else if ((i & 0xff20fc07) == 0x1e202000 || (i & 0xff200c00) == 0x1e200400) {
        unsigned nzcv;
        if ((i & (1 << 10)) && !condition(a, i >> 12 & 15)) {
            nzcv = i & 15; /* FCCMP/FCCMPE, condition failed */
        } else {
            bool zero = !(i & (1 << 10)) && (i & 8);
            nzcv = fp_compare(bits, n, zero ? 0 : m, i & 16, &s);
        }
        set_nzcv(a, (uint64_t)nzcv << 28);
        aarch64_fp_accumulate_lanes(a, &s, bits);
        return true;
    } else if ((i & 0xff200c00) == 0x1e200800) {
        if (!aarch64_fp_binary(bits, i >> 12 & 15, n, m, &s, &v)) {
            return false;
        }
    } else if ((i & 0xff207c00) == 0x1e204000) {
        unsigned op = i >> 15 & 63;
        v = n & ones(bits);
        switch (op) {
        case 0:
            break;
        case 1:
            v &= ~sign;
            break;
        case 2:
            v ^= sign;
            break;
        case 3:
            v = FP_LANE(bits, sqrt, n, &s);
            break;
        case 8:
        case 9:
        case 10:
        case 11:
        case 12:
        case 14:
        case 15:
            if (op <= 11) {
                s.float_rounding_mode = aarch64_fp_rounding_mode(op - 8);
            } else if (op == 12) {
                s.float_rounding_mode = float_round_ties_away;
            }
            v = aarch64_fp_round_integral(bits, n, op == 14, &s);
            break;
        default:
            return false;
        }
    } else if ((i & 0xff200c00) == 0x1e200c00) {
        v = (condition(a, i >> 12 & 15) ? n : m) & ones(bits);
    } else {
        return false;
    }
    aarch64_fp_accumulate_lanes(a, &s, bits);
    a64_write_v(a, rd, v, 0);
    return true;
}

/* Validate reserved encodings before taking a disabled-FP trap. Only the
 * successful execution path may modify the architectural register file. */
static bool validate_fp(bool (*execute)(CPUArchState*, uint32_t), uint32_t insn) {
    CPUArchState discard = {0};
    return execute(&discard, insn);
}

bool aarch64_execute_fp(DisasContext* ctx, bool (*execute)(CPUArchState*, uint32_t)) {
    if (fp_traps(ctx)) {
        return validate_fp(execute, ctx->insn);
    }
    return execute(cpu_env(ctx->cpu), ctx->insn);
}

FP(FADD_s, scalar_fp)
FP(FSUB_s, scalar_fp)
FP(FDIV_s, scalar_fp)
FP(FMUL_s, scalar_fp)
FP(FNMUL_s, scalar_fp)
FP(FMAX_s, scalar_fp)
FP(FMIN_s, scalar_fp)
FP(FMAXNM_s, scalar_fp)
FP(FMINNM_s, scalar_fp)
FP(FCSEL, scalar_fp)
FP(FMADD, scalar_fp)
FP(FMSUB, scalar_fp)
FP(FNMADD, scalar_fp)
FP(FNMSUB, scalar_fp)
FP(SCVTF_g, scalar_fp)
FP(UCVTF_g, scalar_fp)
FP(FCVTZS_g, scalar_fp)
FP(FCVTZU_g, scalar_fp)
FP(FCVTNS_g, scalar_fp)
FP(FCVTNU_g, scalar_fp)
FP(FCVTPS_g, scalar_fp)
FP(FCVTPU_g, scalar_fp)
FP(FCVTMS_g, scalar_fp)
FP(FCVTMU_g, scalar_fp)
FP(FCVTAS_g, scalar_fp)
FP(FCVTAU_g, scalar_fp)
FP(FMOV_ws, scalar_fp)
FP(FMOV_sw, scalar_fp)
FP(FMOV_xd, scalar_fp)
FP(FMOV_dx, scalar_fp)
FP(FMOV_xh, scalar_fp)
FP(FMOV_hx, scalar_fp)
FP(FMOV_xu, scalar_fp)
FP(FMOV_ux, scalar_fp)
FP(FMOV_s, scalar_fp)
FP(FABS_s, scalar_fp)
FP(FNEG_s, scalar_fp)
FP(FSQRT_s, scalar_fp)
FP(FRINTN_s, scalar_fp)
FP(FRINTP_s, scalar_fp)
FP(FRINTM_s, scalar_fp)
FP(FRINTZ_s, scalar_fp)
FP(FRINTA_s, scalar_fp)
FP(FRINTX_s, scalar_fp)
FP(FRINTI_s, scalar_fp)
FP(FCVT_s_ds, scalar_fp)
FP(FCVT_s_hs, scalar_fp)
FP(FCVT_s_sd, scalar_fp)
FP(FCVT_s_hd, scalar_fp)
FP(FCVT_s_sh, scalar_fp)
FP(FCVT_s_dh, scalar_fp)
FP(FMOVI_s, scalar_fp)
FP(FCMP, scalar_fp)
FP(FCCMP, scalar_fp)
