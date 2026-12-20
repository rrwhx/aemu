/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* A64 widening floating-point, complex arithmetic and bfloat16 operations. */
#include "qemu/osdep.h"
#include "qemu/host-utils.h"
#include "fp.h"

uint64_t aarch64_rotate_complex_lane(const uint64_t* reg, unsigned pair,
                                     unsigned bits, unsigned rot, bool imag) {
    bool swap = rot & 1;
    bool negate = aarch64_complex_subtract(rot, imag);
    uint64_t value = lane(reg, pair + (imag ^ swap), bits);
    return value ^ ((uint64_t)negate << (bits - 1));
}

static bool complex_fp(DisasContext* ctx, unsigned rd, unsigned rn, unsigned rm,
                       unsigned esz, bool q, unsigned rot, int index, bool multiply) {
    if (!dc_isar_feature(aa64_fcma, ctx) || esz == 0 || (esz == 3 && !q) ||
        (esz == 1 && !dc_isar_feature(aa64_fp16, ctx))) {
        return false;
    }
    if (fp_traps(ctx)) {
        return true;
    }

    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = 8U << esz;
    unsigned count = (64U << q) / bits;
    uint64_t out[2] = {0};
    float_status s = aarch64_fp_lane_status(a, bits);

    for (unsigned i = 0; i < count; i++) {
        unsigned pair = i & ~1U;
        unsigned j = index < 0 ? pair : 2 * index;
        uint64_t m = aarch64_rotate_complex_lane(vreg(a, rm), j, bits, rot, i & 1);
        uint64_t value;
        if (multiply) {
            uint64_t n = lane(vreg(a, rn), pair + (rot & 1), bits);
            value = FP_LANE(bits, muladd, n, m, lane(vreg(a, rd), i, bits), 0, &s);
        } else {
            value = FP_LANE(bits, add, lane(vreg(a, rn), i, bits), m, &s);
        }
        set_lane(out, i, bits, value);
    }
    a64_write_v(a, rd, out[0], out[1]);
    aarch64_fp_accumulate_lanes(a, &s, bits);
    return true;
}

TRANS(FCADD_90, complex_fp(ctx, p->rd, p->rn, p->rm, p->esz, p->q, 1, -1, false))
TRANS(FCADD_270, complex_fp(ctx, p->rd, p->rn, p->rm, p->esz, p->q, 3, -1, false))
TRANS(FCMLA_v, complex_fp(ctx, p->rd, p->rn, p->rm, p->esz, p->q, p->rot, -1, true))
TRANS(FCMLA_vi, complex_fp(ctx, p->rd, p->rn, p->rm, p->esz, p->q, p->rot, p->idx, true))

/* Widen binary16 without changing signaling NaNs before the fused operation. */
static float32 widen_half(uint16_t half, bool flush) {
    uint32_t sign = (uint32_t)(half & 0x8000) << 16;
    unsigned exp = half >> 10 & 31;
    unsigned fraction = half & 1023;

    if (exp == 31) {
        exp = 255;
    } else if (exp) {
        exp += 112;
    } else if (fraction) {
        if (flush) {
            return sign;
        }
        unsigned shift = clz32(fraction) - 21;
        exp = 113 - shift;
        fraction = (fraction << shift) & 1023;
    }
    return sign | exp << 23 | fraction << 13;
}

float32 aarch64_fp_widening_mac(float32 acc, uint16_t n, uint16_t m, bool flush_half,
                                bool subtract, bool bfloat, float_status* s) {
    if (subtract) {
        n ^= 0x8000;
    }
    float32 x = bfloat ? (uint32_t)n << 16 : widen_half(n, flush_half);
    float32 y = bfloat ? (uint32_t)m << 16 : widen_half(m, flush_half);
    return float32_muladd(x, y, acc, 0, s);
}

static bool widening_mac(DisasContext* ctx, unsigned rd, unsigned rn, unsigned rm,
                         unsigned count, unsigned first, unsigned stride, int index,
                         bool subtract, bool bfloat) {
    if (!(bfloat ? dc_isar_feature(aa64_bf16, ctx) : dc_isar_feature(aa64_fhm, ctx))) {
        return false;
    }
    if (fp_traps(ctx)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    float_status s = aarch64_fp_status(a);
    bool flush = a->fpcr & (1U << 19);
    uint64_t out[2] = {0};

    for (unsigned i = 0; i < count; i++) {
        unsigned n = first + i * stride;
        unsigned m = index < 0 ? n : (unsigned)index;
        uint16_t x = lane(vreg(a, rn), n, 16), y = lane(vreg(a, rm), m, 16);
        float32 acc = lane(vreg(a, rd), i, 32);
        set_lane(out, i, 32, aarch64_fp_widening_mac(acc, x, y, flush, subtract, bfloat, &s));
    }
    a64_write_v(a, rd, out[0], out[1]);
    aarch64_fp_accumulate(a, &s);
    return true;
}

#define FHM(name, high, sub)                                               \
    TRANS(name##_v, widening_mac(ctx, p->rd, p->rn, p->rm, 2 << p->q,      \
                                 high ? 2 << p->q : 0, 1, -1, sub, false)) \
    TRANS(name##_vi, widening_mac(ctx, p->rd, p->rn, p->rm, 2 << p->q,     \
                                  high ? 2 << p->q : 0, 1, p->idx, sub, false))
FHM(FMLAL, false, false)
FHM(FMLSL, false, true)
FHM(FMLAL2, true, false)
FHM(FMLSL2, true, true)
#undef FHM

TRANS(BFMLAL_v, widening_mac(ctx, p->rd, p->rn, p->rm, 4, p->q, 2, -1, false, true))
TRANS(BFMLAL_vi, widening_mac(ctx, p->rd, p->rn, p->rm, 4, p->q, 2, p->idx, false, true))

static bool bfconvert(DisasContext* ctx, unsigned rd, unsigned rn, unsigned count, unsigned first) {
    if (!dc_isar_feature(aa64_bf16, ctx)) {
        return false;
    }
    if (!fp_traps(ctx)) {
        CPUArchState* a = cpu_env(ctx->cpu);
        float_status s = aarch64_fp_status(a);
        uint64_t words[2] = {first ? vreg(a, rd)[0] : 0, 0};

        for (unsigned i = 0; i < count; i++) {
            set_lane(words, first + i, 16, float32_to_bfloat16(lane(vreg(a, rn), i, 32), &s));
        }
        a64_write_v(a, rd, words[0], words[1]);
        aarch64_fp_accumulate(a, &s);
    }
    return true;
}

TRANS(BFCVT_s, bfconvert(ctx, p->rd, p->rn, 1, 0))
TRANS(BFCVTN_v, bfconvert(ctx, p->rd, p->rn, 4, p->q ? 4 : 0))

float_status aarch64_bfdot_status(const CPUArchState* a, bool extended) {
    float_status s = aarch64_fp_status(a);
    s.default_nan_mode = true;
    if (!extended) {
        s.flush_to_zero = s.flush_inputs_to_zero = true;
        s.float_rounding_mode = float_round_to_odd_inf;
    }
    return s;
}

float32 aarch64_bfdot_add(float32 acc, uint32_t n, uint32_t m, bool extended, float_status* s) {
    float32 result;

    if (extended) {
        result = bfloat16_dot2(n, m, s);
    } else {
        float32 first = float32_mul(n << 16, m << 16, s);
        float32 second = float32_mul(n & 0xffff0000u, m & 0xffff0000u, s);
        result = float32_add(first, second, s);
    }
    return float32_add(acc, result, s);
}

static bool bfdot(DisasContext* ctx, unsigned rd, unsigned rn, unsigned rm,
                  unsigned count, int index, bool matrix) {
    if (!dc_isar_feature(aa64_bf16, ctx)) {
        return false;
    }
    if (fp_traps(ctx)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    bool extended = a->fpcr & (1U << 13);
    float_status s = aarch64_bfdot_status(a, extended);
    uint64_t out[2] = {0};

    for (unsigned i = 0; i < count; i++) {
        unsigned n = matrix ? i & ~1 : i;
        unsigned m = matrix ? (i & 1) * 2 : index < 0 ? i
                                                      : (unsigned)index;
        float32 acc = lane(vreg(a, rd), i, 32);
        acc = aarch64_bfdot_add(acc, lane(vreg(a, rn), n, 32), lane(vreg(a, rm), m, 32), extended, &s);

        if (matrix) {
            acc = aarch64_bfdot_add(acc, lane(vreg(a, rn), n + 1, 32), lane(vreg(a, rm), m + 1, 32), extended, &s);
        }
        set_lane(out, i, 32, acc);
    }
    /* These operations leave FPSR unchanged in both BF16 modes. */
    a64_write_v(a, rd, out[0], out[1]);
    return true;
}

TRANS(BFDOT_v, bfdot(ctx, p->rd, p->rn, p->rm, 2 << p->q, -1, false))
TRANS(BFDOT_vi, bfdot(ctx, p->rd, p->rn, p->rm, 2 << p->q, p->idx, false))
TRANS(BFMMLA, bfdot(ctx, p->rd, p->rn, p->rm, 4, -1, true))

uint64_t aarch64_fp_abs_minmax(unsigned bits, bool minimum, uint64_t n, uint64_t m,
                               float_status* s) {
    uint64_t magnitude = ones(bits - 1);
    uint64_t value;

    if (!FP_LANE(bits, is_any_nan, n)) {
        n &= magnitude;
    }
    if (!FP_LANE(bits, is_any_nan, m)) {
        m &= magnitude;
    }
    aarch64_fp_binary(bits, minimum ? 5 : 4, n, m, s, &value);
    return value;
}

static bool absolute_minmax(DisasContext* ctx, arg_qrrr_e* p, bool minimum) {
    if (!dc_isar_feature(aa64_faminmax, ctx) || (p->esz == 3 && !p->q) ||
        (p->esz == 1 && !dc_isar_feature(aa64_fp16, ctx))) {
        return false;
    }
    if (!fp_traps(ctx)) {
        CPUArchState* a = cpu_env(ctx->cpu);
        unsigned bits = 8U << p->esz;
        uint64_t out[2] = {0};
        float_status s = aarch64_fp_status(a);

        s.flush_to_zero = s.flush_inputs_to_zero = false;
        for (unsigned i = 0; i < (64U << p->q) / bits; i++) {
            uint64_t n = lane(vreg(a, p->rn), i, bits);
            uint64_t m = lane(vreg(a, p->rm), i, bits);
            uint64_t value = aarch64_fp_abs_minmax(bits, minimum, n, m, &s);
            set_lane(out, i, bits, value);
        }
        a64_write_v(a, p->rd, out[0], out[1]);
        aarch64_fp_accumulate(a, &s);
    }
    return true;
}

TRANS(FAMAX, absolute_minmax(ctx, p, false))
TRANS(FAMIN, absolute_minmax(ctx, p, true))

bool trans_FSCALE(DisasContext* ctx, arg_FSCALE* p) {
    if (!dc_isar_feature(aa64_f8cvt, ctx) || (p->esz == 3 && !p->q)) {
        return false;
    }
    if (!fp_traps(ctx)) {
        CPUArchState* a = cpu_env(ctx->cpu);
        unsigned bits = 8U << p->esz;
        float_status s = aarch64_fp_lane_status(a, bits);
        uint64_t out[2] = {0};

        for (unsigned i = 0; i < (64U << p->q) / bits; i++) {
            uint64_t n = lane(vreg(a, p->rn), i, bits);
            uint64_t exponent = lane(vreg(a, p->rm), i, bits);
            set_lane(out, i, bits, aarch64_fp_scale(bits, n, exponent, &s));
        }
        a64_write_v(a, p->rd, out[0], out[1]);
        aarch64_fp_accumulate_lanes(a, &s, bits);
    }
    return true;
}

static float_status fp8_conversion_status(const CPUArchState* a) {
    float_status s = aarch64_fp_status(a);

    set_flush_to_zero(false, &s);
    set_flush_inputs_to_zero(false, &s);
    set_default_nan_mode(true, &s);
    set_float_rounding_mode(float_round_nearest_even, &s);
    s.e4m3_nan_is_snan = true;
    return s;
}

A64FP8Conversion aarch64_fp8_source(const CPUArchState* a, bool second, bool bfloat) {
    return (A64FP8Conversion){
        .status = fp8_conversion_status(a),
        .format = extract64(a->fpmr, second ? 3 : 0, 3),
        .scale = -(int)extract64(a->fpmr, second ? 32 : 16, bfloat ? 6 : 4),
    };
}

A64FP8Conversion aarch64_fp8_destination(const CPUArchState* a, bool half) {
    return (A64FP8Conversion){
        .status = fp8_conversion_status(a),
        .format = extract64(a->fpmr, 6, 3),
        .scale = sextract64(a->fpmr, 24, half ? 5 : 8),
        .saturate = a->fpmr & (1U << 15),
    };
}

void aarch64_fp8_accumulate(CPUArchState* a, float_status* s) {
    /* The conversion instructions leave FPSR.IDC alone. */
    set_float_exception_flags(get_float_exception_flags(s) & ~float_flag_input_denormal_used, s);
    aarch64_fp_accumulate(a, s);
}

static bool fp8_widen(DisasContext* ctx, arg_qrr_e* p, bool source2, bool bf16) {
    if (!dc_isar_feature(aa64_f8cvt, ctx)) {
        return false;
    }
    if (!fp_traps(ctx)) {
        CPUArchState* a = cpu_env(ctx->cpu);
        A64FP8Conversion conv = aarch64_fp8_source(a, source2, bf16);
        uint64_t out[2] = {0};

        for (unsigned i = 0; i < 8; i++) {
            uint8_t n = lane(vreg(a, p->rn), 8 * p->q + i, 8);
            uint16_t value = bf16 ? float8_to_bfloat16(n, conv.format, conv.scale, &conv.status) : float8_to_float16(n, conv.format, conv.scale, &conv.status);
            set_lane(out, i, 16, value);
        }
        a64_write_v(a, p->rd, out[0], out[1]);
        aarch64_fp8_accumulate(a, &conv.status);
    }
    return true;
}

static bool fp8_narrow(DisasContext* ctx, arg_qrrr_e* p, bool half) {
    if (!dc_isar_feature(aa64_f8cvt, ctx)) {
        return false;
    }
    if (!fp_traps(ctx)) {
        CPUArchState* a = cpu_env(ctx->cpu);
        A64FP8Conversion conv = aarch64_fp8_destination(a, half);
        unsigned count = half ? 4U << p->q : 4;
        bool high = !half && p->q;
        uint64_t out[2] = {high ? vreg(a, p->rd)[0] : 0, 0};

        for (unsigned reg = 0; reg < 2; reg++) {
            const uint64_t* v = vreg(a, reg ? p->rm : p->rn);
            for (unsigned i = 0; i < count; i++) {
                uint8_t value = half ? float16_to_float8(lane(v, i, 16), conv.format, conv.scale, conv.saturate, &conv.status) : float32_to_float8(lane(v, i, 32), conv.format, conv.scale, conv.saturate, &conv.status);
                set_lane(out, 8 * high + count * reg + i, 8, value);
            }
        }
        a64_write_v(a, p->rd, out[0], out[1]);
        aarch64_fp8_accumulate(a, &conv.status);
    }
    return true;
}

TRANS(F1CVTL, fp8_widen(ctx, p, false, false))
TRANS(F2CVTL, fp8_widen(ctx, p, true, false))
TRANS(BF1CVTL, fp8_widen(ctx, p, false, true))
TRANS(BF2CVTL, fp8_widen(ctx, p, true, true))
TRANS(FCVTN_bh, fp8_narrow(ctx, p, true))
TRANS(FCVTN_bs, fp8_narrow(ctx, p, false))

A64FP8Multiply aarch64_fp8_multiply_status(const CPUArchState* a, bool half) {
    A64FP8Multiply fp = {
        .status = fp8_conversion_status(a),
        .format_n = extract64(a->fpmr, 0, 3),
        .format_m = extract64(a->fpmr, 3, 3),
        .scale = -(int)extract64(a->fpmr, 16, half ? 4 : 7),
    };
    if (a->fpmr & (1U << 14)) {
        set_float_rounding_mode(float_round_nearest_even_max, &fp.status);
    }
    return fp;
}

bool aarch64_fp8_multiply(DisasContext* ctx, unsigned rd, unsigned rn, unsigned rm,
                          A64FP8Operation op, unsigned bytes, bool half,
                          unsigned select, int index) {
    bool enabled = op == A64_FP8_FMA ? dc_isar_feature(aa64_f8fma, ctx) : op == A64_FP8_DOT ? dc_isar_feature(aa64_f8dp, ctx)
                                                                                            : dc_isar_feature(aa64_f8mm, ctx);
    if (!enabled) {
        return false;
    }
    if (!fp_traps(ctx)) {
        CPUArchState* a = cpu_env(ctx->cpu);
        g_assert(bytes <= A64_SVE_MAX_VL);
        unsigned bits = half ? 16 : 32;
        A64FP8Multiply fp = aarch64_fp8_multiply_status(a, half);
        uint64_t out[A64_SVE_MAX_VL / sizeof(uint64_t)];
        memset(out, 0, MAX(bytes, 16));

        for (unsigned i = 0; i < bytes * 8 / bits; i++) {
            unsigned width, n_lane, m_lane;

            if (op == A64_FP8_FMA) {
                width = 8;
                n_lane = i * (bits / 8) + select;
                m_lane = n_lane;
            } else if (op == A64_FP8_DOT) {
                width = bits;
                n_lane = i;
                m_lane = i;
            } else {
                /* Each pair of source rows and columns produces a 2x2 tile. */
                unsigned base = (i / 4) * 2;
                width = bits * 2;
                n_lane = base + (i >> 1 & 1);
                m_lane = base + (i & 1);
            }
            if (index >= 0) {
                unsigned segment = 128 / width;
                m_lane = (m_lane & ~(segment - 1)) + index;
            }
            uint64_t n = lane(vreg(a, rn), n_lane, width);
            uint64_t m = lane(vreg(a, rm), m_lane, width);
            uint32_t acc = lane(vreg(a, rd), i, bits);
            set_lane(out, i, bits, float8_dotadd(n, m, width / 8, fp.format_n, fp.format_m, fp.scale, acc, half, &fp.status));
        }
        /* FP8 multiply instructions leave FPSR unchanged. */
        if (bytes <= 16) {
            a64_write_v(a, rd, out[0], out[1]);
        } else {
            memcpy(vreg_dest(a, rd), out, bytes);
        }
    }
    return true;
}

#define FP8_FMA_TRANS(name, half, index) \
    TRANS(name, aarch64_fp8_multiply(ctx, p->rd, p->rn, p->rm, A64_FP8_FMA, 16, half, p->idxn, index))
FP8_FMA_TRANS(FMLAL_hb_v, true, -1)
FP8_FMA_TRANS(FMLAL_hb_vi, true, p->idxm)
FP8_FMA_TRANS(FMLALL_sb_v, false, -1)
FP8_FMA_TRANS(FMLALL_sb_vi, false, p->idxm)
#undef FP8_FMA_TRANS

#define FP8_DOT_TRANS(name, half, index) \
    TRANS(name, aarch64_fp8_multiply(ctx, p->rd, p->rn, p->rm, A64_FP8_DOT, 8 << p->q, half, 0, index))
FP8_DOT_TRANS(FDOT_hb_v, true, -1)
FP8_DOT_TRANS(FDOT_hb_vi, true, p->idx)
FP8_DOT_TRANS(FDOT_sb_v, false, -1)
FP8_DOT_TRANS(FDOT_sb_vi, false, p->idx)
#undef FP8_DOT_TRANS

TRANS(FMMLA_hb, aarch64_fp8_multiply(ctx, p->rd, p->rn, p->rm, A64_FP8_MATRIX, 8 << p->q, true, 0, -1))
TRANS(FMMLA_sb, aarch64_fp8_multiply(ctx, p->rd, p->rn, p->rm, A64_FP8_MATRIX, 8 << p->q, false, 0, -1))

static bool convert_simd(DisasContext* ctx, arg_fcvt* p, bool to_float, bool uns,
                         FloatRoundMode rounding) {
    if (!dc_isar_feature(aa64_fprcvt, ctx) || p->esz == 0 ||
        (p->esz == 1 && !dc_isar_feature(aa64_fp16, ctx))) {
        return false;
    }
    if (!fp_traps(ctx)) {
        CPUArchState* a = cpu_env(ctx->cpu);
        unsigned fpbits = 8U << p->esz;
        unsigned intbits = p->sf ? 64 : 32;
        uint64_t source = vreg(a, p->rn)[0];
        float_status s = aarch64_fp_lane_status(a, fpbits);
        uint64_t result;

        if (to_float) {
            source = uns ? source & ones(intbits) : (uint64_t)sext(source, intbits);
            result = aarch64_int_to_fp(fpbits, source, uns, 0, &s);
        } else {
            result = aarch64_fp_to_int(fpbits, source, uns, intbits, rounding, 0, &s);
            result &= ones(intbits);
        }
        a64_write_v(a, p->rd, result, 0);
        aarch64_fp_accumulate_lanes(a, &s, fpbits);
    }
    return true;
}

TRANS(SCVTF_simd, convert_simd(ctx, p, true, false, float_round_nearest_even))
TRANS(UCVTF_simd, convert_simd(ctx, p, true, true, float_round_nearest_even))

#define FCVT_SIMD(name, rounding)                                             \
    TRANS(FCVT##name##S_g_simd, convert_simd(ctx, p, false, false, rounding)) \
    TRANS(FCVT##name##U_g_simd, convert_simd(ctx, p, false, true, rounding))
FCVT_SIMD(A, float_round_ties_away)
FCVT_SIMD(M, float_round_down)
FCVT_SIMD(N, float_round_nearest_even)
FCVT_SIMD(P, float_round_up)
FCVT_SIMD(Z, float_round_to_zero)
#undef FCVT_SIMD
