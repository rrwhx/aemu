/* Shared arithmetic for warp fragments and tensor-memory tiles. */
#ifndef AEMU_SM100_DOT_H
#define AEMU_SM100_DOT_H

#include <float.h>
#include "internal.h"

static inline int32_t b200_matrix_byte(uint8_t value, bool is_signed) {
    return is_signed ? (int8_t)value : value;
}

/* A stored TF32 operand has already been rounded by the producer. */
static inline float32 b200_matrix_tf32(uint32_t value) {
    return value & ~0x1fffu;
}

static inline bool b200_finite_tile(const float32* data, unsigned n) {
    for (unsigned k = 0; k < n; k++) {
        if (float32_is_infinity(data[k]) || float32_is_any_nan(data[k])) {
            return false;
        }
    }
    return true;
}

/* PTX 8.7 figures 112 and 231. Each TF32 nibble picks one of
 * two adjacent elements (4 = first, 14 = second). Convert pairs of
 * nibbles to the same two indices per four elements used by FP16. */
static inline unsigned b200_tf32_indices(uint32_t bits) {
    unsigned indices = 0;
    for (unsigned k = 0; k < 8; k++) {
        unsigned pos = ((k & 1) << 1) | ((bits >> (4 * k + 1)) & 1);
        indices |= pos << (2 * k);
    }
    return indices;
}

static inline unsigned b200_dense_index(unsigned k, bool sparse, uint64_t metadata) {
    return sparse ? (k / 2) * 4 + ((metadata >> (2 * k)) & 3) : k;
}

static inline uint32_t b200_integer_dot(const int16_t* a, const int16_t* b, unsigned depth,
                                        uint32_t acc, bool sparse, uint64_t metadata, bool saturate) {
    /* The sum of up to 64 byte products fits in int32_t. Widen only
     * when adding an accumulator that may require saturation. */
    int32_t dot = 0;
    for (unsigned k = 0; k < depth; k++) {
        dot += a[k] * b[b200_dense_index(k, sparse, metadata)];
    }
    if (!saturate) {
        return acc + dot;
    }
    int64_t sum = (int32_t)acc + (int64_t)dot;
    return MIN(MAX(sum, INT32_MIN), INT32_MAX);
}

/* Finite binary16 products are exact in binary32. Put adjacent
 * columns next to each other so the compiler can vectorize across
 * outputs without reassociating any dot product. */
static inline bool b200_prepare_half(B200* s, float* out, const float32* b,
                                     unsigned depth, unsigned columns) {
#if FLT_EVAL_METHOD == 0 && !defined(__FAST_MATH__)
    if (get_float_rounding_mode(&s->fp) != float_round_nearest_even) {
        return false;
    }
    for (unsigned j = 0; j < columns; j++) {
        for (unsigned k = 0; k < depth; k++) {
            memcpy(&out[k * columns + j], &b[j * depth + k], sizeof(float));
        }
    }
    return true;
#else
    return false;
#endif
}

/* Caller has checked both operands. Fall back for the entire row
 * before writing anything if an accumulator requires SoftFloat. */
static inline bool b200_half_row(float32* dst, const float32* a, const float* b,
                                 unsigned depth, unsigned stride, unsigned columns,
                                 bool accumulate) {
    float acc[256];
    if (accumulate) {
        for (unsigned j = 0; j < columns; j++) {
            if (!float32_is_zero_or_normal(dst[j])) {
                return false;
            }
        }
        memcpy(acc, dst, columns * sizeof(float));
    } else {
        memset(acc, 0, columns * sizeof(float));
    }
    for (unsigned k = 0; k < depth; k++) {
        float x;
        memcpy(&x, a + k, sizeof(x));
        for (unsigned j = 0; j < columns; j++) {
            acc[j] += x * b[k * stride + j];
        }
    }
    memcpy(dst, acc, columns * sizeof(float));
    return true;
}

static inline float32 b200_dot_product(B200* s, const float32* a, const float32* b,
                                       unsigned depth, float32 sum, bool sparse,
                                       uint64_t metadata) {
    /* Sparse FP4 selects two pairs in each group of eight. The other
     * formats select two scalars per group of four. */
    unsigned width = sparse && depth == 64 ? 2 : 1;
    for (unsigned k = 0; k < depth / width; k++) {
        unsigned pos = b200_dense_index(k, sparse, metadata);
        for (unsigned j = 0; j < width; j++) {
            sum = float32_muladd(a[k * width + j], b[pos * width + j], sum, 0, &s->fp);
        }
    }
    return sum;
}

#endif
