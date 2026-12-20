/* Run both NVIDIA BLAS entry points with the same matrices. */
#include "dense.h"
#include "blasCheck.cuh"
#include <cublasLt.h>

static void run(bool bf16, bool lt) {
    Dense d(bf16);
    constexpr int n = Dense::n;
    cudaDataType_t type = bf16 ? CUDA_R_16BF : CUDA_R_16F;
    float alpha = 1, beta = 0;
    std::printf("%s %s\n", lt ? "cuBLASLt" : "cuBLAS", bf16 ? "BF16" : "FP16");
    if (lt) {
        cublasLtHandle_t handle;
        cublasLtMatmulDesc_t op;
        cublasLtMatrixLayout_t input, output;
        check(cublasLtCreate(&handle));
        check(cublasLtMatmulDescCreate(&op, CUBLAS_COMPUTE_32F, CUDA_R_32F));
        check(cublasLtMatrixLayoutCreate(&input, type, n, n, n));
        check(cublasLtMatrixLayoutCreate(&output, CUDA_R_32F, n, n, n));
        check(cublasLtMatmul(handle, op, &alpha, d.a, input, d.b, input, &beta,
                             d.c, output, d.c, output, nullptr, nullptr, 0, nullptr));
        CUDA_CHECK(cudaDeviceSynchronize());
        check(cublasLtMatrixLayoutDestroy(input));
        check(cublasLtMatrixLayoutDestroy(output));
        check(cublasLtMatmulDescDestroy(op));
        check(cublasLtDestroy(handle));
    } else {
        cublasHandle_t handle;
        check(cublasCreate(&handle));
        check(cublasGemmEx(handle, CUBLAS_OP_N, CUBLAS_OP_N, n, n, n, &alpha,
                           d.a, type, n, d.b, type, n, &beta, d.c, CUDA_R_32F, n,
                           CUBLAS_COMPUTE_32F, CUBLAS_GEMM_DEFAULT));
        CUDA_CHECK(cudaDeviceSynchronize());
        check(cublasDestroy(handle));
    }
    if (!d.verify()) {
        std::exit(1);
    }
}

int main() {
    std::setbuf(stdout, nullptr);
    for (unsigned i = 0; i < 4; i++) {
        run(i & 1, i & 2);
    }
    return 0;
}
