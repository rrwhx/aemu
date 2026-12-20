#ifndef AEMU_I386_INTERP_SSE2_H
#define AEMU_I386_INTERP_SSE2_H

#include "insns.h"
#include "fpu/interp-float.h"

static inline uint64_t vec_lane(const X86Vector* v, unsigned i, unsigned n) {
    switch (n) {
    case 1:
        return v->b[i];
    case 2:
        return v->w[i];
    case 4:
        return v->l[i];
    default:
        return v->q[i];
    }
}

static inline void vec_put(X86Vector* v, unsigned i, unsigned n, uint64_t value) {
    switch (n) {
    case 1:
        v->b[i] = value;
        break;
    case 2:
        v->w[i] = value;
        break;
    case 4:
        v->l[i] = value;
        break;
    default:
        v->q[i] = value;
        break;
    }
}

static inline bool x86_is_fma(unsigned op) {
    return (op >> 4) >= 9 && (op >> 4) <= 0xb && (op & 15) >= 6;
}

static inline uint64_t x86_packed_shift_lane(uint64_t value, unsigned lane, uint64_t count,
                                             unsigned direction) {
    unsigned bits = lane * 8;
    if (direction == 4) {
        return sext(value, lane) >> MIN(count, bits - 1);
    }
    if (count >= bits) {
        return 0;
    }
    return direction == 6 ? value << count : value >> count;
}

#pragma GCC visibility push(hidden)

X86Vector x86_simd_reg(const CPUArchState* a, unsigned reg, bool mmx);
X86Vector x86_simd_load(DisasContext* ctx, Operand rm, unsigned n, bool mmx, unsigned alignment);
void x86_simd_store(DisasContext* ctx, Operand rm, unsigned n, X86Vector value, unsigned alignment);
void x86_simd_write(CPUArchState* a, unsigned reg, bool mmx, const X86Vector* value, unsigned vex_width);
void x86_simd_aes_round(X86Vector* out, const X86Vector* state,
                        const X86Vector* key, unsigned width, unsigned op);
void x86_simd_clmul(X86Vector* out, const X86Vector* left,
                    const X86Vector* right, unsigned width, unsigned imm);
void x86_simd_gfni(X86Vector* out, const X86Vector* left, const X86Vector* right,
                   unsigned width, unsigned map, unsigned op, unsigned imm);
unsigned x86_simd_int_dot_lane(unsigned opcode, unsigned prefix);
uint32_t x86_simd_int_dot(uint32_t acc, uint32_t left, uint32_t right, unsigned opcode,
                          unsigned prefix, unsigned lane);
void x86_simd_mpsadbw(X86Vector* out, const X86Vector* left, const X86Vector* right,
                      unsigned bytes, unsigned immediate);
void x86_simd_sm4_rounds(X86Vector* out, const X86Vector* left, const X86Vector* right,
                         unsigned bytes, bool keys);
uint64_t x86_simd_madd52(uint64_t acc, uint64_t left, uint64_t right, bool high);
uint16_t x86_bf16_from_f32(uint32_t value);
void x86_mmx_enter(CPUArchState* a);
void x86_execute_3dnow(DisasContext* ctx);
void x86_avx_check(CPUState* cpu);
bool x86_execute_simd_extra(DisasContext* ctx, unsigned map, unsigned opcode,
                            const X86Vex* vex);

void x86_sse_packed_shift(X86Vector* dst, const X86Vector* v, unsigned bytes,
                          unsigned lane, uint64_t count, unsigned direction);
void x86_sse_packed_int(unsigned op, unsigned bytes, X86Vector* out,
                        const X86Vector* a, const X86Vector* b);
void x86_simd_int_0f38(unsigned op, unsigned bytes, unsigned lane, X86Vector* out,
                       const X86Vector* a, const X86Vector* b);
void x86_simd_broadcast(X86Vector* out, unsigned bytes, const X86Vector* source,
                        unsigned tuple_bytes);
void x86_shuffle_dwords(X86Vector* out, const X86Vector* source, unsigned bytes, unsigned control);
void x86_shuffle_words(X86Vector* out, const X86Vector* source, unsigned bytes,
                       unsigned control, bool high);
void x86_shuffle_fp(X86Vector* out, const X86Vector* left, const X86Vector* right,
                    unsigned bytes, unsigned lane, unsigned control);
void x86_align_elements(X86Vector* out, const X86Vector* left, const X86Vector* right,
                        unsigned bytes, unsigned block, unsigned lane, unsigned shift);
void x86_insert_ps(X86Vector* out, uint32_t value, unsigned control);
extern const uint8_t x86_pmov_small_size[6], x86_pmov_large_size[6];
void x86_pmov_widen(X86Vector* out, const X86Vector* value, unsigned elements,
                    unsigned small, unsigned large, bool sign);
uint64_t x86_pmov_narrow(uint64_t value, unsigned small, unsigned large,
                         unsigned opcode);

float_status x86_sse_status(uint32_t mxcsr);
unsigned x86_sse_raised(const float_status* s);
void x86_sse_exceptions(CPUState* cpu, const float_status* s);
void x86_sse_compare_flags(CPUState* cpu, uint64_t left, uint64_t right,
                           unsigned lane, bool quiet, bool sae, bool enhanced, bool bf16);
float_status x86_bf16_status(void);
float_status x86_fp16_status(uint32_t mxcsr);
unsigned x86_fpclass(uint64_t value, unsigned lane, bool daz);
uint64_t x86_getexp(uint64_t value, unsigned lane, float_status* status);
uint64_t x86_getmant(uint64_t value, unsigned lane, unsigned control, float_status* status);
uint64_t x86_fixupimm(uint64_t dst, uint64_t input, uint32_t table, bool wide,
                      unsigned control, float_status* status);
uint64_t x86_scalef(uint64_t value, uint64_t scale, unsigned lane, float_status* status);
uint64_t x86_reduce(uint64_t value, unsigned lane, unsigned scale, float_status* status);
uint64_t x86_round_scaled(uint64_t value, unsigned lane, unsigned scale, float_status* status);
uint64_t x86_range(uint64_t left, uint64_t right, bool wide, unsigned control, float_status* status);
uint64_t x86_minmax(uint64_t left, uint64_t right, unsigned lane, bool bf16,
                    unsigned control, float_status* status);
uint64_t x86_estimate14(uint64_t value, unsigned lane, bool rsqrt, float_status status);
uint16_t x86_sse_f16(unsigned op, uint16_t a, uint16_t b, unsigned imm, float_status* s);
uint16_t x86_sse_bf16(unsigned op, uint16_t a, uint16_t b, float_status* s);
uint16_t x86_estimate_bf16(uint16_t value, bool rsqrt, float_status* s);
uint16_t x86_scalef_bf16(uint16_t value, uint16_t exponent, float_status* s);
uint32_t x86_sse_f32(unsigned op, uint32_t a, uint32_t b, unsigned imm, float_status* s);
uint64_t x86_sse_f64(unsigned op, uint64_t a, uint64_t b, unsigned imm, float_status* s);
uint64_t x86_fma_lane(unsigned op, unsigned lane, unsigned index, bool bf16, uint64_t dst,
                      uint64_t src, uint64_t other, float_status* status);
uint64_t x86_sse_to_int(uint64_t v, bool dbl, bool wide, bool truncate,
                        bool to_unsigned, float_status* s);
uint32_t x86_sse_estimate(float32 x, bool rsqrt);

#pragma GCC visibility pop

#endif
