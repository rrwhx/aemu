#include "qemu/osdep.h"
#include "sse2.h"

/* SSE uses MXCSR independently of the x87 control and status words.
 * Accumulate exceptions in a temporary status, then commit the result only
 * if no unmasked SIMD exception was raised. */
float_status x86_sse_status(uint32_t mxcsr) {
    static const FloatRoundMode modes[] = {float_round_nearest_even, float_round_down,
                                           float_round_up, float_round_to_zero};
    float_status s = {0};
    set_float_2nan_prop_rule(float_2nan_prop_ab, &s);
    set_float_3nan_prop_rule(float_3nan_prop_abc, &s);
    set_float_infzeronan_rule(float_infzeronan_dnan_never |
                                  float_infzeronan_suppress_invalid,
                              &s);
    set_float_default_nan_pattern(0xc0, &s);
    set_float_rounding_mode(modes[mxcsr >> 13 & 3], &s);
    set_flush_inputs_to_zero(!!(mxcsr & 0x40), &s);
    set_flush_to_zero(!!(mxcsr & 0x8000), &s);
    set_float_ftz_detection(float_ftz_after_rounding, &s);
    return s;
}

unsigned x86_sse_raised(const float_status* s) {
    unsigned f = get_float_exception_flags(s);
    return ((f & float_flag_invalid) ? 1 : 0) | ((f & float_flag_input_denormal_used) ? 2 : 0) |
           ((f & float_flag_divbyzero) ? 4 : 0) | ((f & float_flag_overflow) ? 8 : 0) |
           ((f & (float_flag_underflow | float_flag_output_denormal_flushed)) ? 16 : 0) |
           ((f & (float_flag_inexact | float_flag_output_denormal_flushed)) ? 32 : 0);
}

void x86_sse_exceptions(CPUState* cpu, const float_status* s) {
    unsigned raised = x86_sse_raised(s);
    cpu_env(cpu)->mxcsr |= raised;
    if (raised & ~(cpu_env(cpu)->mxcsr >> 7)) {
        x86_fault(cpu, (cpu_env(cpu)->cr[4] & (1 << 10)) ? 19 : 6, 0);
    }
}

uint16_t x86_bf16_from_f32(uint32_t value) {
    unsigned exponent = (value >> 23) & 255;
    if (!exponent) {
        return (value >> 16) & 0x8000;
    }
    if (exponent == 255) {
        return (value >> 16) | ((value & 0x7fffff) ? 0x40 : 0);
    }
    return (value + 0x7fff + ((value >> 16) & 1)) >> 16;
}

void x86_sse_compare_flags(CPUState* cpu, uint64_t left, uint64_t right,
                           unsigned lane, bool quiet, bool sae, bool enhanced, bool bf16) {
    CPUArchState* a = cpu_env(cpu);
    float_status status = bf16 ? x86_bf16_status() : lane == 2 ? x86_fp16_status(a->mxcsr)
                                                               : x86_sse_status(a->mxcsr);
    FloatRelation relation;
    if (bf16) {
        relation = bfloat16_compare_quiet(left, right, &status);
    } else if (lane == 2) {
        relation = quiet ? float16_compare_quiet(left, right, &status) : float16_compare(left, right, &status);
    } else if (lane == 8) {
        relation = quiet ? float64_compare_quiet(left, right, &status) : float64_compare(left, right, &status);
    } else {
        relation = quiet ? float32_compare_quiet(left, right, &status) : float32_compare(left, right, &status);
    }
    if (!sae && !bf16) {
        x86_sse_exceptions(cpu, &status);
    }
    unsigned flags = 0;
    switch (relation) {
    case float_relation_equal:
        flags = enhanced ? OF | SF | ZF : ZF;
        break;
    case float_relation_less:
        flags = enhanced ? OF | CF : CF;
        break;
    case float_relation_unordered:
        flags = enhanced ? OF | SF | PF | CF : ZF | PF | CF;
        break;
    case float_relation_greater:
        break;
    }
    x86_set_cc(a, flags);
}

float_status x86_bf16_status(void) {
    /* AVX10.2 BF16 uses RNE, DAZ and FTZ with no MXCSR exception updates. */
    return x86_sse_status(0x9fc0);
}

float_status x86_fp16_status(uint32_t mxcsr) {
    /* FP16 arithmetic ignores both DAZ and FTZ. */
    return x86_sse_status(mxcsr & ~0x8040);
}

static unsigned fp_fraction_bits(unsigned lane) {
    return lane == 2 ? 10 : lane == 4 ? 23
                                      : 52;
}

static unsigned fp_exponent_bias(unsigned lane) {
    return lane == 2 ? 15 : lane == 4 ? 127
                                      : 1023;
}

static uint64_t fp_scalbn(uint64_t value, int shift, unsigned lane, float_status* status) {
    return lane == 2 ? float16_scalbn(value, shift, status) : lane == 4 ? float32_scalbn(value, shift, status)
                                                                        : float64_scalbn(value, shift, status);
}

static uint64_t fp_default_nan(unsigned lane, float_status* status) {
    return lane == 2 ? float16_default_nan(status) : lane == 4 ? float32_default_nan(status)
                                                               : float64_default_nan(status);
}

unsigned x86_fpclass(uint64_t value, unsigned lane, bool daz) {
    unsigned frac_bits = fp_fraction_bits(lane);
    uint64_t sign = UINT64_C(1) << (8 * lane - 1);
    uint64_t infinity = (uint64_t)(2 * fp_exponent_bias(lane) + 1) << frac_bits;
    uint64_t abs = value & ~sign;
    bool negative = value & sign;
    if (abs > infinity) {
        return abs & (UINT64_C(1) << (frac_bits - 1)) ? 0x01 : 0x80;
    }
    if (abs == infinity) {
        return negative ? 0x10 : 0x08;
    }
    if (abs < (UINT64_C(1) << frac_bits)) {
        if (!abs || daz) {
            return negative ? 0x04 : 0x02;
        }
        return 0x20 | (negative ? 0x40 : 0);
    }
    return negative ? 0x40 : 0;
}

uint64_t x86_getexp(uint64_t value, unsigned lane, float_status* status) {
    unsigned frac_bits = fp_fraction_bits(lane);
    uint64_t sign = UINT64_C(1) << (8 * lane - 1);
    uint64_t infinity = (uint64_t)(2 * fp_exponent_bias(lane) + 1) << frac_bits;
    uint64_t abs = value & ~sign;
    if (abs >= infinity) {
        if (abs == infinity) {
            return infinity;
        }
        return fp_scalbn(value, 0, lane, status);
    }
    int exponent = abs >> frac_bits;
    if (!exponent) {
        if (!abs || get_flush_inputs_to_zero(status)) {
            return infinity | sign;
        }
        float_raise(float_flag_input_denormal_used, status);
        exponent = 1 + (63 - clz64(abs)) - (int)frac_bits;
    }
    exponent -= fp_exponent_bias(lane);
    return lane == 2 ? int32_to_float16(exponent, status) : lane == 4 ? int32_to_float32(exponent, status)
                                                                      : int32_to_float64(exponent, status);
}

uint64_t x86_getmant(uint64_t value, unsigned lane, unsigned control, float_status* status) {
    unsigned frac_bits = fp_fraction_bits(lane);
    int bias = fp_exponent_bias(lane);
    uint64_t sign = value & (UINT64_C(1) << (8 * lane - 1));
    uint64_t infinity = (uint64_t)(2 * bias + 1) << frac_bits;
    uint64_t fraction_mask = (UINT64_C(1) << frac_bits) - 1;
    uint64_t abs = value ^ sign;
    uint64_t fraction = abs & fraction_mask;
    int exponent = abs >> frac_bits;
    uint64_t result_sign = control & 4 ? 0 : sign;

    if (abs > infinity) {
        return fp_scalbn(value, 0, lane, status);
    }
    if (!exponent && (!fraction || get_flush_inputs_to_zero(status))) {
        return result_sign | ((uint64_t)bias << frac_bits);
    }
    if (sign && (control & 8)) {
        float_raise(float_flag_invalid, status);
        return fp_default_nan(lane, status);
    }
    if (abs == infinity) {
        return result_sign | ((uint64_t)bias << frac_bits);
    }
    if (!exponent) {
        float_raise(float_flag_input_denormal_used, status);
        int shift = (int)frac_bits - (63 - clz64(fraction));
        fraction = (fraction << shift) & fraction_mask;
        exponent = 1 - shift;
    }

    unsigned interval = control & 3;
    bool halve = interval == 1 ? (exponent - bias) & 1 : interval == 2 || (interval == 3 && (fraction >> (frac_bits - 1)));
    return result_sign | ((uint64_t)(bias - halve) << frac_bits) | fraction;
}

uint64_t x86_fixupimm(uint64_t dst, uint64_t input, uint32_t table, bool wide,
                      unsigned control, float_status* status) {
    unsigned frac_bits = wide ? 52 : 23;
    uint64_t sign_mask = UINT64_C(1) << (wide ? 63 : 31);
    uint64_t sign = input & sign_mask, abs = input ^ sign;
    uint64_t infinity = wide ? float64_infinity : float32_infinity;
    uint64_t one = wide ? float64_one : float32_one;
    uint64_t quiet_bit = UINT64_C(1) << (frac_bits - 1);
    if (abs < (UINT64_C(1) << frac_bits) && get_flush_inputs_to_zero(status)) {
        abs = 0;
        input = sign;
    }

    unsigned token;
    if (abs > infinity) {
        token = abs & quiet_bit ? 0 : 1;
    } else if (abs == infinity) {
        token = sign ? 4 : 5;
    } else if (!abs) {
        token = 2;
    } else if (input == one) {
        token = 3;
    } else {
        token = sign ? 6 : 7;
    }

    static const uint8_t invalid_on[] = {0, 0x10, 2, 8, 0x20, 0x80, 0x40, 0};
    static const uint8_t divzero_on[] = {0, 0, 1, 4, 0, 0, 0, 0};
    if (control & invalid_on[token]) {
        float_raise(float_flag_invalid, status);
    }
    if (control & divzero_on[token]) {
        float_raise(float_flag_divbyzero, status);
    }

    switch ((table >> (token * 4)) & 15) {
    case 0:
        return dst;
    case 1:
        return input;
    case 2:
        return input | infinity | quiet_bit;
    case 3:
        return wide ? float64_default_nan(status) : float32_default_nan(status);
    case 4:
        return infinity | sign_mask;
    case 5:
        return infinity;
    case 6:
        return infinity | sign;
    case 7:
        return sign_mask;
    case 8:
        return 0;
    case 9:
        return one | sign_mask;
    case 10:
        return one;
    case 11:
        return one - (UINT64_C(1) << frac_bits);
    case 12:
        return wide ? UINT64_C(0x4056800000000000) : 0x42b40000; /* 90 */
    case 13:
        return wide ? UINT64_C(0x3ff921fb54442d18) : 0x3fc90fdb; /* pi/2 */
    case 14:
        return infinity - 1;
    default:
        return (infinity - 1) | sign_mask;
    }
}

uint64_t x86_scalef(uint64_t value, uint64_t scale, unsigned lane, float_status* status) {
    unsigned frac_bits = fp_fraction_bits(lane);
    unsigned bias = fp_exponent_bias(lane);
    uint64_t sign_mask = UINT64_C(1) << (8 * lane - 1);
    uint64_t infinity = (uint64_t)(2 * bias + 1) << frac_bits;
    uint64_t sign = value & sign_mask, abs_value = value ^ sign;
    uint64_t abs_scale = scale & ~sign_mask;
    bool negative_scale = scale & sign_mask;

    if (abs_value > infinity || abs_scale > infinity) {
        if (abs_scale == infinity && (abs_value & (UINT64_C(1) << (frac_bits - 1)))) {
            return negative_scale ? 0 : infinity;
        }
        return lane == 2 ? float16_add(value, scale, status) : lane == 4 ? float32_add(value, scale, status)
                                                                         : float64_add(value, scale, status);
    }
    if (get_flush_inputs_to_zero(status)) {
        if ((abs_value >> frac_bits) == 0) {
            value = sign;
            abs_value = 0;
        }
        if ((abs_scale >> frac_bits) == 0) {
            abs_scale = 0;
        }
    }
    if (abs_value == infinity || !abs_value) {
        if (abs_scale == infinity && negative_scale == (abs_value == infinity)) {
            float_raise(float_flag_invalid, status);
            return fp_default_nan(lane, status);
        }
        return value;
    }
    if ((abs_value >> frac_bits) == 0) {
        float_raise(float_flag_input_denormal_used, status);
    }
    if (!abs_scale) {
        return value;
    }
    if (abs_scale == infinity) {
        return sign | (negative_scale ? 0 : infinity);
    }

    unsigned exponent = abs_scale >> frac_bits;
    int shift;
    if (exponent < bias) {
        shift = negative_scale ? -1 : 0;
    } else if (exponent >= bias + 16) {
        shift = negative_scale ? -0x10000 : 0x10000;
    } else {
        uint64_t integer_bit = UINT64_C(1) << frac_bits;
        uint64_t significand = (abs_scale & (integer_bit - 1)) | integer_bit;
        int fractional_bits = (int)frac_bits - (int)(exponent - bias);
        shift = fractional_bits < 0 ? significand << -fractional_bits : significand >> fractional_bits;
        if (negative_scale) {
            shift = -shift - (fractional_bits > 0 && (significand & ((UINT64_C(1) << fractional_bits) - 1)));
        }
    }
    return fp_scalbn(value, shift, lane, status);
}

uint64_t x86_round_scaled(uint64_t value, unsigned lane, unsigned scale, float_status* status) {
    if (lane == 2) {
        unsigned old = get_float_exception_flags(status);
        float32 full = float16_to_float32(value, true, status);
        set_float_exception_flags((get_float_exception_flags(status) & ~float_flag_input_denormal_used) |
                                      old,
                                  status);
        full = float32_round_to_int_scaled(full, scale, status);
        return float32_to_float16(full, true, status);
    }
    return lane == 4 ? float32_round_to_int_scaled(value, scale, status) : float64_round_to_int_scaled(value, scale, status);
}

uint64_t x86_reduce(uint64_t value, unsigned lane, unsigned scale, float_status* status) {
    if (lane == 2 ? float16_is_infinity(value) : lane == 4 ? float32_is_infinity(value)
                                                           : float64_is_infinity(value)) {
        return 0;
    }
    unsigned old_flags = get_float_exception_flags(status);
    uint64_t rounded = x86_round_scaled(value, lane, scale, status);
    set_float_exception_flags((get_float_exception_flags(status) & ~float_flag_inexact) |
                                  old_flags,
                              status);
    return lane == 2 ? float16_sub(value, rounded, status) : lane == 4 ? float32_sub(value, rounded, status)
                                                                       : float64_sub(value, rounded, status);
}

static uint64_t x86_fp_range_select(uint64_t left, uint64_t right, unsigned lane,
                                    unsigned frac_bits, unsigned control, bool minmax,
                                    float_status* status) {
    uint64_t sign_mask = UINT64_C(1) << (8 * lane - 1);
    uint64_t infinity = sign_mask - (UINT64_C(1) << frac_bits);
    uint64_t quiet = UINT64_C(1) << (frac_bits - 1);
    uint64_t a_sign = left & sign_mask, b_sign = right & sign_mask;
    uint64_t a_abs = left ^ a_sign, b_abs = right ^ b_sign;
    bool a_nan = a_abs > infinity, b_nan = b_abs > infinity;
    bool a_snan = a_nan && !(a_abs & quiet), b_snan = b_nan && !(b_abs & quiet);
    if (a_snan || b_snan) {
        float_raise(float_flag_invalid, status);
    }
    if (minmax ? (a_nan || b_nan) && (!(control & 16) || (a_nan && b_nan)) : a_snan || b_snan) {
        /* VMINMAX quiets and selects the first SNaN, then the first QNaN. */
        return (a_snan || (a_nan && !b_snan) ? left : right) | quiet;
    }

    if (a_abs && !(a_abs >> frac_bits)) {
        if (get_flush_inputs_to_zero(status)) {
            a_abs = 0;
            left = a_sign;
        } else if (!b_nan) {
            float_raise(float_flag_input_denormal_used, status);
        }
    }
    if (b_abs && !(b_abs >> frac_bits)) {
        if (get_flush_inputs_to_zero(status)) {
            b_abs = 0;
            right = b_sign;
        } else if (!a_nan) {
            float_raise(float_flag_input_denormal_used, status);
        }
    }

    uint64_t result;
    if (b_nan) {
        result = left;
    } else if (a_nan) {
        result = right;
    } else {
        bool less;
        if ((control & 2) && a_abs != b_abs) {
            less = a_abs < b_abs;
        } else {
            less = a_sign != b_sign ? a_sign != 0 : a_sign ? a_abs > b_abs
                                                           : a_abs < b_abs;
        }
        result = less != (bool)(control & 1) ? left : right;
    }

    switch ((control >> 2) & 3) {
    case 0:
        return minmax && a_nan ? result : (result & ~sign_mask) | a_sign;
    case 1:
        return result;
    case 2:
        return result & ~sign_mask;
    default:
        return result | sign_mask;
    }
}

uint64_t x86_range(uint64_t left, uint64_t right, bool wide, unsigned control, float_status* status) {
    unsigned lane = wide ? 8 : 4;
    return x86_fp_range_select(left, right, lane, fp_fraction_bits(lane), control, false, status);
}

uint64_t x86_minmax(uint64_t left, uint64_t right, unsigned lane, bool bf16,
                    unsigned control, float_status* status) {
    return x86_fp_range_select(left, right, lane, bf16 ? 7 : fp_fraction_bits(lane),
                               control, true, status);
}

uint64_t x86_estimate14(uint64_t value, unsigned lane, bool rsqrt, float_status status) {
    /* A correctly rounded reciprocal meets the architectural error bound.
     * Approximation instructions leave MXCSR unchanged. */
    bool flush_result = !rsqrt && get_flush_to_zero(&status);
    set_flush_to_zero(false, &status);
    set_float_rounding_mode(float_round_nearest_even, &status);
    if (lane == 2) {
        float64 divisor = float16_to_float64(value, true, &status);
        if (rsqrt) {
            divisor = float64_sqrt(divisor, &status);
        }
        return float64_to_float16(float64_div(float64_one, divisor, &status), true, &status);
    }
    if (lane == 8) {
        float64 divisor = rsqrt ? float64_sqrt(value, &status) : value;
        float64 estimate = float64_div(float64_one, divisor, &status);
        return flush_result && float64_is_denormal(estimate) ? estimate & (UINT64_C(1) << 63) : estimate;
    }
    float32 divisor = rsqrt ? float32_sqrt(value, &status) : value;
    float32 estimate = float32_div(float32_one, divisor, &status);
    return flush_result && float32_is_denormal(estimate) ? estimate & (UINT32_C(1) << 31) : estimate;
}

/* FloatRelation is -1, 0, 1, 2 for less, equal, greater, unordered. */
static bool sse_predicate(unsigned imm, FloatRelation r) {
    switch (imm & 15) {
    case 0:
        return r == float_relation_equal;
    case 1:
        return r == float_relation_less;
    case 2:
        return r <= float_relation_equal;
    case 3:
        return r == float_relation_unordered;
    case 4:
        return r != float_relation_equal;
    case 5:
        return r != float_relation_less;
    case 6:
        return r > float_relation_equal;
    case 7:
        return r != float_relation_unordered;
    case 8:
        return r == float_relation_equal || r == float_relation_unordered;
    case 9:
        return r == float_relation_less || r == float_relation_unordered;
    case 10:
        return r <= float_relation_equal || r == float_relation_unordered;
    case 11:
        return false;
    case 12:
        return r != float_relation_equal && r != float_relation_unordered;
    case 13:
        return r >= float_relation_equal && r != float_relation_unordered;
    case 14:
        return r == float_relation_greater;
    default:
        return true;
    }
}

#define SSE_ARITH(bits)                                                                        \
    uint##bits##_t x86_sse_f##bits(unsigned op, uint##bits##_t a, uint##bits##_t b,            \
                                   unsigned imm, float_status* s) {                            \
        switch (op) {                                                                          \
        case 0x51:                                                                             \
            return float##bits##_sqrt(b, s);                                                   \
        case 0x58:                                                                             \
            return float##bits##_add(a, b, s);                                                 \
        case 0x59:                                                                             \
            return float##bits##_mul(a, b, s);                                                 \
        case 0x5c:                                                                             \
            return float##bits##_sub(a, b, s);                                                 \
        case 0x5d:                                                                             \
            return float##bits##_lt(a, b, s) ? a : b;                                          \
        case 0x5e:                                                                             \
            return float##bits##_div(a, b, s);                                                 \
        case 0x5f:                                                                             \
            return float##bits##_lt(b, a, s) ? a : b;                                          \
        default: {                                                                             \
            bool quiet = (!(imm & 3) || (imm & 3) == 3) ^ !!(imm & 16);                        \
            FloatRelation r =                                                                  \
                quiet ? float##bits##_compare_quiet(a, b, s) : float##bits##_compare(a, b, s); \
            return -sse_predicate(imm, r);                                                     \
        }                                                                                      \
        }                                                                                      \
    }
SSE_ARITH(16)
SSE_ARITH(32)
SSE_ARITH(64)
#undef SSE_ARITH

uint16_t x86_sse_bf16(unsigned op, uint16_t a, uint16_t b, float_status* s) {
    switch (op) {
    case 0x51:
        return bfloat16_sqrt(b, s);
    case 0x58:
        return bfloat16_add(a, b, s);
    case 0x59:
        return bfloat16_mul(a, b, s);
    case 0x5c:
        return bfloat16_sub(a, b, s);
    case 0x5e:
        return bfloat16_div(a, b, s);
    case 0x5d:
    case 0x5f:
        /* MIN and MAX forward the second operand unchanged on an unordered
         * comparison, including the payload of a signaling NaN. */
        a = bfloat16_squash_input_denormal(a, s);
        b = bfloat16_squash_input_denormal(b, s);
        return bfloat16_compare_quiet(a, b, s) ==
                       (op == 0x5d ? float_relation_less : float_relation_greater)
                   ? a
                   : b;
    default:
        g_assert_not_reached();
    }
}

uint16_t x86_estimate_bf16(uint16_t value, bool rsqrt, float_status* s) {
    float64 input = bfloat16_to_float64(value, s);
    return float64_to_bfloat16(x86_estimate14(input, 8, rsqrt, *s), s);
}

uint16_t x86_scalef_bf16(uint16_t value, uint16_t exponent, float_status* s) {
    /* Keep signaling NaNs and tiny intermediate results until BF16 writeback. */
    float_status wide = *s;
    set_flush_to_zero(false, &wide);
    uint32_t result = x86_scalef((uint32_t)value << 16, (uint32_t)exponent << 16, 4, &wide);
    set_flush_inputs_to_zero(false, &wide);
    set_flush_to_zero(true, &wide);
    return float32_to_bfloat16(result, &wide);
}

uint64_t x86_fma_lane(unsigned op, unsigned lane, unsigned index, bool bf16, uint64_t dst,
                      uint64_t src, uint64_t other, float_status* status) {
    uint64_t a = src, b = other, c = dst;
    if ((op >> 4) == 9) { /* 132 */
        a = dst;
        c = src;
    } else if ((op >> 4) == 0xa) { /* 213 */
        b = dst;
        c = other;
    }
    unsigned form = op & 15;
    bool subtract = form < 8 ? ((index ^ form) & 1) == 0 : (form & 2) != 0;
    unsigned flags = (subtract ? float_muladd_negate_c : 0) |
                     (form >= 12 ? float_muladd_negate_product : 0);
    return bf16 ? bfloat16_muladd(a, b, c, flags, status) : lane == 2 ? float16_muladd(a, b, c, flags, status)
                                                        : lane == 8   ? float64_muladd(a, b, c, flags, status)
                                                                      : float32_muladd(a, b, c, flags, status);
}

uint64_t x86_sse_to_int(uint64_t v, bool dbl, bool wide, bool truncate,
                        bool to_unsigned, float_status* s) {
    unsigned old = get_float_exception_flags(s);
    set_float_exception_flags(0, s);
    if (truncate) {
        set_float_rounding_mode(float_round_to_zero, s);
    }
    uint64_t result;
    if (to_unsigned) {
        if (wide) {
            result = dbl ? float64_to_uint64(v, s) : float32_to_uint64(v, s);
        } else {
            result = dbl ? float64_to_uint32(v, s) : float32_to_uint32(v, s);
        }
    } else if (wide) {
        result = dbl ? float64_to_int64(v, s) : float32_to_int64(v, s);
    } else {
        result = dbl ? float64_to_int32(v, s) : float32_to_int32(v, s);
    }
    if (get_float_exception_flags(s) & float_flag_invalid) {
        unsigned size = wide ? 8 : 4;
        result = to_unsigned ? mask(size) : UINT64_C(1) << (size * 8 - 1);
    }
    float_raise(old, s);
    return result;
}

uint32_t x86_sse_estimate(float32 x, bool rsqrt) {
    /* Like QEMU, compute a permitted approximation in software. These
     * instructions treat denormals as zero and never change MXCSR flags. */
    float_status s = x86_sse_status(0x9fc0);
    if (rsqrt) {
        x = float32_sqrt(x, &s);
    }
    return float32_div(float32_one, x, &s);
}
