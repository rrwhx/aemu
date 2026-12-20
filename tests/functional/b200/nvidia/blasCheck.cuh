/* Common error checking for guest applications using NVIDIA cuBLAS. */
#pragma once
#include "check.cuh"
#include <cublas_v2.h>

static inline void check(cublasStatus_t status) {
    if (status != CUBLAS_STATUS_SUCCESS) {
        std::fprintf(stderr, "cuBLAS error %d\n", (int)status);
        std::exit(1);
    }
}
