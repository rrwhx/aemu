#pragma once
#include <cuda_runtime.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define CUDA_CHECK(call)                                                                  \
    do {                                                                                  \
        cudaError_t result_ = (call);                                                     \
        if (result_ != cudaSuccess) {                                                     \
            std::fprintf(stderr, "%s failed (%s)\n", #call, cudaGetErrorString(result_)); \
            std::exit(1);                                                                 \
        }                                                                                 \
    } while (0)

// Optional raw results for an independent simulator. The default tests
// always check against the scalar reference even without a second runner.
static inline void dump_values(const float* v, unsigned size) {
    for (unsigned i = 0; i < size; i++) {
        unsigned bits;
        std::memcpy(&bits, &v[i], sizeof(bits));
        if (i % 16 == 0) {
            std::printf("GPU_VALUES");
        }
        std::printf(" %08x", bits);
        if (i % 16 == 15 || i + 1 == size) {
            std::putchar('\n');
        }
    }
}
