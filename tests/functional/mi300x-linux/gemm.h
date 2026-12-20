#ifndef AEMU_TEST_MI300X_GEMM_H
#define AEMU_TEST_MI300X_GEMM_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum { GEMM_ROWS = 8,
       GEMM_COLS = 64,
       GEMM_K = 8 };

/* KFD and ROCr use shared virtual addresses for this allocation. */
struct GemmBuffers {
    struct {
        float *out, *a, *b;
        uint32_t k;
    } args;
    _Alignas(64) float a[GEMM_ROWS * GEMM_K];
    float b[GEMM_K * GEMM_COLS];
    float out[GEMM_ROWS * GEMM_COLS];
};

static inline int gemm_a(unsigned i) {
    return (int)(i % 7) - 3;
}

static inline int gemm_b(unsigned i) {
    return (int)(i % 11) - 5;
}

static inline void gemm_inputs(float* a, float* b) {
    for (unsigned i = 0; i < GEMM_ROWS * GEMM_K; i++) {
        a[i] = gemm_a(i);
    }
    for (unsigned i = 0; i < GEMM_K * GEMM_COLS; i++) {
        b[i] = gemm_b(i);
    }
}

static inline void gemm_prepare(struct GemmBuffers* buf) {
    buf->args.out = buf->out;
    buf->args.a = buf->a;
    buf->args.b = buf->b;
    buf->args.k = GEMM_K;
    gemm_inputs(buf->a, buf->b);
    memset(buf->out, 0xff, sizeof(buf->out));
}

/* The direct PCI fixture uses the same arrays for a second tile shape. */
static inline int gemm_expected(unsigned row, unsigned col, unsigned cols, unsigned k) {
    int sum = 0;
    for (unsigned i = 0; i < k; i++) {
        sum += gemm_a(row * k + i) * gemm_b(i * cols + col);
    }
    return sum;
}

static inline bool gemm_check(const volatile float* out) {
    for (unsigned i = 0; i < GEMM_ROWS * GEMM_COLS; i++) {
        if (out[i] != gemm_expected(i / GEMM_COLS, i % GEMM_COLS, GEMM_COLS, GEMM_K)) {
            return false;
        }
    }
    return true;
}

#endif
