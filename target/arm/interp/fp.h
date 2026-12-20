#ifndef AEMU_ARM_INTERP_FP_H
#define AEMU_ARM_INTERP_FP_H

#include "fpu/interp-float.h"
#include "insns.h"

uint64_t aarch64_fp_imm(unsigned imm, unsigned bits);
float_status aarch64_fp_status(const CPUArchState* a);
float_status aarch64_fp_lane_status(const CPUArchState* a, unsigned bits);
void aarch64_fp_accumulate(CPUArchState* a, const float_status* s);
void aarch64_fp_accumulate_lanes(CPUArchState* a, float_status* s, unsigned bits);
bool aarch64_fp_binary(unsigned bits, unsigned op, uint64_t n, uint64_t m,
                       float_status* s, uint64_t* out);
bfloat16 aarch64_bfloat_binary(unsigned op, bfloat16 n, bfloat16 m, float_status* s);
uint64_t aarch64_fp_scale(unsigned bits, uint64_t value, uint64_t exponent, float_status* s);
uint64_t aarch64_fp_clamp(unsigned bits, bool bfloat, uint64_t value, uint64_t low,
                          uint64_t high, float_status* s);
uint64_t aarch64_fp_convert_precision(unsigned src, unsigned dst, uint64_t x,
                                      bool ieee, float_status* s);
uint64_t aarch64_fp_round_integral(unsigned bits, uint64_t value, bool exact, float_status* s);
uint64_t aarch64_fp_round_range(unsigned bits, uint64_t value, unsigned intbits, float_status* s);
uint64_t aarch64_fp_mul_extended(unsigned bits, uint64_t n, uint64_t m, float_status* s);
uint64_t aarch64_fp_reciprocal_step(unsigned bits, bool root, uint64_t n, uint64_t m, float_status* s);
uint64_t aarch64_fp_reciprocal_exponent(unsigned bits, uint64_t x, float_status* s);
uint64_t aarch64_fp_abs_minmax(unsigned bits, bool minimum, uint64_t n, uint64_t m,
                               float_status* s);
uint64_t aarch64_rotate_complex_lane(const uint64_t* reg, unsigned pair,
                                     unsigned bits, unsigned rot, bool imag);
float32 aarch64_fp_widening_mac(float32 acc, uint16_t n, uint16_t m, bool flush_half,
                                bool subtract, bool bfloat, float_status* s);
float_status aarch64_bfdot_status(const CPUArchState* a, bool extended);
float32 aarch64_bfdot_add(float32 acc, uint32_t n, uint32_t m, bool extended, float_status* s);
uint64_t aarch64_fp_to_int(unsigned bits, uint64_t v, bool uns, unsigned width,
                           FloatRoundMode rm, int scale, float_status* s);
uint64_t aarch64_int_to_fp(unsigned bits, uint64_t value, bool uns, int scale, float_status* s);
bool aarch64_execute_fp(DisasContext* ctx, bool (*execute)(CPUArchState*, uint32_t));

typedef struct A64FP8Conversion {
    float_status status;
    int scale;
    unsigned format;
    bool saturate;
} A64FP8Conversion;

A64FP8Conversion aarch64_fp8_source(const CPUArchState* a, bool second, bool bfloat);
A64FP8Conversion aarch64_fp8_destination(const CPUArchState* a, bool half);
void aarch64_fp8_accumulate(CPUArchState* a, float_status* s);

typedef enum A64FP8Operation {
    A64_FP8_FMA,
    A64_FP8_DOT,
    A64_FP8_MATRIX,
} A64FP8Operation;

typedef struct A64FP8Multiply {
    float_status status;
    unsigned format_n, format_m;
    int scale;
} A64FP8Multiply;

A64FP8Multiply aarch64_fp8_multiply_status(const CPUArchState* a, bool half);
bool aarch64_fp8_multiply(DisasContext* ctx, unsigned rd, unsigned rn, unsigned rm,
                          A64FP8Operation op, unsigned bytes, bool half,
                          unsigned select, int index);

static inline FloatRoundMode aarch64_fp_rounding_mode(unsigned mode) {
    static const FloatRoundMode modes[] = {
        float_round_nearest_even,
        float_round_up,
        float_round_down,
        float_round_to_zero,
    };
    return modes[mode];
}

#define FP_OP(dbl, op, ...) ((dbl) ? float64_##op(__VA_ARGS__) : float32_##op(__VA_ARGS__))
#define FP_LANE(bits, op, ...) \
    ((bits) == 16 ? float16_##op(__VA_ARGS__) : FP_OP((bits) == 64, op, __VA_ARGS__))

#define FP(name, execute) TRANS(name, aarch64_execute_fp(ctx, execute))
#define FP_HSD(name, execute)                                                        \
    TRANS(name, (p->esz >= 2 || (p->esz == 1 && dc_isar_feature(aa64_fp16, ctx))) && \
                    aarch64_execute_fp(ctx, execute))

#endif
