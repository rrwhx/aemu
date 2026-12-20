// Compile with nvcc -arch=sm_100a -O3 -cubin native.cu -o native.cubin.
#include <mma.h>

extern "C" __global__ void native(float* c, const float* a, const float* b, unsigned n) {
    unsigned i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < n) {
        c[i] = a[i] * 2.0f + b[i];
    }
}

extern "C" __global__ void gemm(float* c, const float* a, const float* b) {
    unsigned i = blockIdx.y * blockDim.y + threadIdx.y;
    unsigned j = blockIdx.x * blockDim.x + threadIdx.x;
    float value = 0;
#pragma unroll
    for (unsigned k = 0; k < 8; ++k) {
        value += a[i * 8 + k] * b[k * 16 + j];
    }
    c[i * 16 + j] = value;
}

extern "C" __global__ void warp_gemm(float* c, const half* a, const half* b) {
    using namespace nvcuda::wmma;
    fragment<matrix_a, 16, 16, 16, half, row_major> x;
    fragment<matrix_b, 16, 16, 16, half, col_major> y;
    fragment<accumulator, 16, 16, 16, float> result;
    fill_fragment(result, 0.0f);
    load_matrix_sync(x, a, 16);
    load_matrix_sync(y, b, 16);
    mma_sync(result, x, y, result);
    store_matrix_sync(c, result, 16, mem_row_major);
}

__device__ __noinline__ unsigned mix(unsigned a, unsigned b) {
    return (a * 3u) ^ (b + 7u);
}

extern "C" __global__ void calls(unsigned* out, unsigned n) {
    unsigned i = threadIdx.x;
    if (i >= n) {
        __trap();
    }
    out[i] = mix(n, i);
}
