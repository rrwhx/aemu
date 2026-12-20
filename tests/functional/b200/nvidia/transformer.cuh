#pragma once
#include <cuda_runtime.h>

// Full-warp reductions shared by the block and the autoregressive decoder.
__device__ inline float warp_sum(float x) {
#pragma unroll
    for (int step = 16; step; step >>= 1) {
        x += __shfl_xor_sync(0xffffffff, x, step);
    }
    return x;
}

__device__ inline float warp_max(float x) {
#pragma unroll
    for (int step = 16; step; step >>= 1) {
        x = fmaxf(x, __shfl_xor_sync(0xffffffff, x, step));
    }
    return x;
}

/* The second operand consists of one row per output column for projections
 * and QK^T. The value matrix in the attention product is token-major. */
template <int cols, int depth, bool transpose, bool residual>
__global__ void product(const float* a, const float* b, const float* skip, float* y) {
    unsigned i = blockIdx.x, j = threadIdx.x;
    float result = 0;
#pragma unroll 4
    for (int k = 0; k < depth; k++) {
        result += a[i * depth + k] * b[transpose ? j * depth + k : k * cols + j];
    }
    if (residual) {
        result += skip[i * cols + j];
    }
    y[i * cols + j] = result;
}
