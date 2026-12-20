// SPDX-FileCopyrightText: (c) 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0
// AEMU changes: specialize the shared lane operations to GNU C vectors.

// Wormhole uses GCC and Clang vector arithmetic over integer lanes.
#pragma once
#include "common.h"

#if defined(__AVX512F__)
#define VEC_BYTES 64
#elif defined(__AVX2__)
#define VEC_BYTES 32
#else
#define VEC_BYTES 16
#endif

typedef uint32_t vec_u32 __attribute__((vector_size(VEC_BYTES)));
typedef int32_t vec_i32 __attribute__((vector_size(VEC_BYTES)));
typedef float vec_f32 __attribute__((vector_size(VEC_BYTES)));

#define VU_ZERO ((vec_u32){0})
#define VI_ZERO ((vec_i32){0})
#define FPU_LANES (sizeof(vec_u32) / sizeof(uint32_t))

static inline vec_u32 vec_load_u32(const void *p) {
    vec_u32 v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline void vec_store(void *p, vec_u32 v) {
    memcpy(p, &v, sizeof(v));
}

// Each lane of a comparison is either all ones or all zeros.
static inline vec_i32 select_i32(vec_i32 mask, vec_i32 yes, vec_i32 no) {
    return (mask & yes) | (~mask & no);
}

static inline vec_u32 select_u32(vec_i32 mask, vec_u32 yes, vec_u32 no) {
    return ((vec_u32)mask & yes) | (~(vec_u32)mask & no);
}

static inline vec_i32 vmax(vec_i32 a, vec_i32 b) {
    return select_i32(a > b, a, b);
}

static inline vec_u32 vclz(vec_u32 x) {
#if defined(__AVX512CD__) || defined(__ARM_NEON) || defined(__riscv_zvbb)
    for (uint32_t i = 0; i < FPU_LANES; i++) {
        x[i] = x[i] ? __builtin_clz(x[i]) : 32;
    }
    return x;
#else
    // Use a vector shift ladder on targets without per-lane CLZ.
    vec_u32 n = VU_ZERO;
    for (uint32_t bits = 16; bits; bits >>= 1) {
        vec_i32 high_clear = (x >> (32 - bits)) == 0;
        n = select_u32(high_clear, n + bits, n);
        x = select_u32(high_clear, x << bits, x);
    }
    return select_u32(x == 0, n + 1, n);
#endif
}
