#pragma once
#include "check.cuh"
#include <cuda.h>

static inline void check_driver(CUresult status, const char* call) {
    if (status != CUDA_SUCCESS) {
        const char* name = "unknown error";
        cuGetErrorName(status, &name);
        std::fprintf(stderr, "%s failed (%s)\n", call, name);
        std::exit(1);
    }
}

#define DRIVER_CHECK(call) check_driver((call), #call)

static inline void prefetch(void* data, size_t bytes, cudaMemLocationType type) {
    cudaMemLocation location{type, 0};
#if CUDART_VERSION >= 13000
    CUDA_CHECK(cudaMemPrefetchAsync(data, bytes, location, 0));
#else
    CUDA_CHECK(cudaMemPrefetchAsync_v2(data, bytes, location, 0));
#endif
}
