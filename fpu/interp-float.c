/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Guest instruction operations built on QEMU's SoftFloat parts interface. */
#include "qemu/osdep.h"
#include "fpu/interp-float.h"
#include "fpu/softfloat-parts.h"

/* Fused sum of two products with no intermediate rounding. */
static float32 parts_dot2(const FloatParts64* a0, const FloatParts64* a1,
                          const FloatParts64* b0, const FloatParts64* b1, float_status* s) {
    FloatParts64 first = parts64_mul(a0, b0, s);
    FloatParts64 sum = parts64_muladd(a1, b1, &first, 0, s);
    return float32_round_pack_canonical(&sum, s);
}

float32 bfloat16_dot2(uint32_t a, uint32_t b, float_status* status) {
    FloatParts64 a0 = float32_unpack_canonical(a << 16, status);
    FloatParts64 a1 = float32_unpack_canonical(a & 0xffff0000u, status);
    FloatParts64 b0 = float32_unpack_canonical(b << 16, status);
    FloatParts64 b1 = float32_unpack_canonical(b & 0xffff0000u, status);

    unsigned classes = float_cmask(a0.cls) | float_cmask(a1.cls) |
                       float_cmask(b0.cls) | float_cmask(b1.cls);
    if (classes & float_cmask_anynan) {
        if (classes & float_cmask_snan) {
            float_raise(float_flag_invalid, status);
        }
        return float32_default_nan(status);
    }
    return parts_dot2(&a0, &a1, &b0, &b1, status);
}

float32 float16_dot2(uint32_t a, uint32_t b, float_status* status) {
    float16 lanes[] = {a, a >> 16, b, b >> 16};
    FloatParts64 parts[ARRAY_SIZE(lanes)];
    unsigned classes = 0;
    for (unsigned i = 0; i < ARRAY_SIZE(lanes); i++) {
        parts[i] = float16_unpack_canonical(lanes[i], status);
        classes |= float_cmask(parts[i].cls);
    }
    if (classes & float_cmask_anynan) {
        /* Arm's four-source propagation gives signaling NaNs priority. */
        FloatClass preferred = classes & float_cmask_snan ? float_class_snan : float_class_qnan;
        for (unsigned i = 0; i < ARRAY_SIZE(lanes); i++) {
            if (parts[i].cls == preferred) {
                return float16_to_float32(lanes[i], true, status);
            }
        }
        g_assert_not_reached();
    }
    return parts_dot2(&parts[0], &parts[1], &parts[2], &parts[3], status);
}

static FloatParts64 unpack_float8(uint8_t a, unsigned format, float_status* s) {
    switch (format) {
    case FLOAT8_E5M2:
        return float8_e5m2_unpack_canonical(a, s);
    case FLOAT8_E4M3:
        return float8_e4m3_unpack_canonical(a, s);
    default:
        return (FloatParts64){.cls = float_class_snan};
    }
}

static uint8_t pack_float8(FloatParts64 p, unsigned format, int scale,
                           bool saturate, float_status* s) {
    switch (format) {
    case FLOAT8_E5M2:
        /* E5M2 has an infinity encoding; saturating conversion needs max finite. */
        if (saturate && p.cls == float_class_inf) {
            return 0x7b | (p.sign << 7);
        }
        p = parts64_scalbn(&p, scale, s);
        return float8_e5m2_round_pack_canonical(&p, s, saturate);
    case FLOAT8_E4M3:
        p = parts64_scalbn(&p, scale, s);
        return float8_e4m3_round_pack_canonical(&p, s, saturate);
    default:
        float_raise(float_flag_invalid, s);
        return 0xff;
    }
}

float16 float8_to_float16(uint8_t a, unsigned format, int scale, float_status* s) {
    FloatParts64 p = unpack_float8(a, format, s);
    p = parts64_scalbn(&p, scale, s);
    return float16_round_pack_canonical(&p, s);
}

uint8_t float16_to_float8(float16 a, unsigned format, int scale, bool saturate,
                          float_status* s) {
    return pack_float8(float16_unpack_canonical(a, s), format, scale, saturate, s);
}

float32 float8_to_float32(uint8_t a, unsigned format, float_status* s) {
    FloatParts64 p = unpack_float8(a, format, s);
    p = parts64_scalbn(&p, 0, s);
    return float32_round_pack_canonical(&p, s);
}

uint8_t float32_to_float8(float32 a, unsigned format, int scale, bool saturate,
                          float_status* s) {
    return pack_float8(float32_unpack_canonical(a, s), format, scale, saturate, s);
}

bfloat16 float8_to_bfloat16(uint8_t a, unsigned format, int scale, float_status* s) {
    FloatParts64 p = unpack_float8(a, format, s);
    p = parts64_scalbn(&p, scale, s);
    return bfloat16_round_pack_canonical(&p, s);
}

uint8_t bfloat16_to_float8(bfloat16 a, unsigned format, int scale, bool saturate,
                           float_status* s) {
    return pack_float8(bfloat16_unpack_canonical(a, s), format, scale, saturate, s);
}

uint32_t float8_dotadd(uint64_t a, uint64_t b, unsigned count,
                       unsigned format_a, unsigned format_b, int scale,
                       uint32_t acc, bool half, float_status* s) {
    FloatParts64 lhs = unpack_float8(a, format_a, s);
    FloatParts64 rhs = unpack_float8(b, format_b, s);
    FloatParts64 sum = parts64_mul(&lhs, &rhs, s);
    for (unsigned i = 1; i < count; i++) {
        lhs = unpack_float8(a >> (8 * i), format_a, s);
        rhs = unpack_float8(b >> (8 * i), format_b, s);
        sum = parts64_muladd(&lhs, &rhs, &sum, 0, s);
    }
    sum = parts64_scalbn(&sum, scale, s);
    FloatParts64 addend = half ? float16_unpack_canonical(acc, s)
                               : float32_unpack_canonical(acc, s);
    sum = parts64_addsub(&sum, &addend, s, false);
    return half ? float16_round_pack_canonical(&sum, s)
                : float32_round_pack_canonical(&sum, s);
}

static FloatParts64 round_scaled(FloatParts64 p, unsigned scale,
                                 const FloatFmt* fmt, float_status* s) {
    int shift = MIN(scale, 0x10000u);
    p = parts64_round_to_int(&p, get_float_rounding_mode(s), shift, s, fmt);
    if (p.cls == float_class_normal || p.cls == float_class_denormal) {
        p.exp -= shift;
    }
    return p;
}

float32 float32_round_to_int_scaled(float32 a, unsigned scale, float_status* s) {
    FloatParts64 p = round_scaled(float32_unpack_canonical(a, s), scale, &float32_params, s);
    return float32_round_pack_canonical(&p, s);
}

float64 float64_round_to_int_scaled(float64 a, unsigned scale, float_status* s) {
    FloatParts64 p = round_scaled(float64_unpack_canonical(a, s), scale, &float64_params, s);
    return float64_round_pack_canonical(&p, s);
}
