// Native cuSPARSELt compression followed by a 2:4 matrix multiply.
#include "check.cuh"
#include <cuda_fp16.h>
#include <cuda_fp8.h>
#include <cusparseLt.h>

#define SPARSE_CHECK(call)                                                \
    do {                                                                  \
        cusparseStatus_t status = (call);                                 \
        if (status != CUSPARSE_STATUS_SUCCESS) {                          \
            std::fprintf(stderr, "%s returned %d\n", #call, (int)status); \
            return 1;                                                     \
        }                                                                 \
    } while (0)

template <typename Input>
static int check(const char* name, cudaDataType type, cusparseComputeType compute) {
    constexpr int n = 128;
    Input a[n * n], b[n * n];
    half result[n * n];
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            a[i * n + j] = Input((j + i) % 4 < 2 ? float((i + j) % 3 + 1) : 0.0f);
            b[i * n + j] = Input(float((3 * i + j) % 9 - 4));
        }
    }
    Input *x, *y;
    half* z;
    CUDA_CHECK(cudaMalloc(&x, sizeof(a)));
    CUDA_CHECK(cudaMalloc(&y, sizeof(b)));
    CUDA_CHECK(cudaMalloc(&z, sizeof(result)));
    CUDA_CHECK(cudaMemcpy(x, a, sizeof(a), cudaMemcpyHostToDevice));
    CUDA_CHECK(cudaMemcpy(y, b, sizeof(b), cudaMemcpyHostToDevice));
    CUDA_CHECK(cudaMemset(z, 0, sizeof(result)));

    cusparseLtHandle_t handle;
    cusparseLtMatDescriptor_t left, right, output;
    cusparseLtMatmulDescriptor_t product;
    cusparseLtMatmulAlgSelection_t algorithm;
    cusparseLtMatmulPlan_t plan;
    SPARSE_CHECK(cusparseLtInit(&handle));
    SPARSE_CHECK(cusparseLtStructuredDescriptorInit(&handle, &left, n, n, n, 16, type,
                                                    CUSPARSE_ORDER_ROW, CUSPARSELT_SPARSITY_50_PERCENT));
    SPARSE_CHECK(cusparseLtDenseDescriptorInit(&handle, &right, n, n, n, 16,
                                               type, CUSPARSE_ORDER_ROW));
    SPARSE_CHECK(cusparseLtDenseDescriptorInit(&handle, &output, n, n, n, 16,
                                               CUDA_R_16F, CUSPARSE_ORDER_ROW));
    SPARSE_CHECK(cusparseLtMatmulDescriptorInit(&handle, &product, CUSPARSE_OPERATION_NON_TRANSPOSE,
                                                CUSPARSE_OPERATION_TRANSPOSE, &left, &right,
                                                &output, &output, compute));
    SPARSE_CHECK(cusparseLtMatmulAlgSelectionInit(&handle, &algorithm, &product,
                                                  CUSPARSELT_MATMUL_ALG_DEFAULT));
    SPARSE_CHECK(cusparseLtMatmulPlanInit(&handle, &plan, &product, &algorithm));
    size_t bytes, scratch, workspace;
    SPARSE_CHECK(cusparseLtSpMMACompressedSize(&handle, &plan, &bytes, &scratch));
    SPARSE_CHECK(cusparseLtMatmulGetWorkspace(&handle, &plan, &workspace));
    void *compressed, *temp;
    CUDA_CHECK(cudaMalloc(&compressed, bytes));
    CUDA_CHECK(cudaMalloc(&temp, 1 + (scratch > workspace ? scratch : workspace)));
    SPARSE_CHECK(cusparseLtSpMMACompress(&handle, &plan, x, compressed, temp, nullptr));
    CUDA_CHECK(cudaDeviceSynchronize());
    std::puts("Compression completed");
    float alpha = 1, beta = 0;
    SPARSE_CHECK(cusparseLtMatmul(&handle, &plan, &alpha, compressed, y, &beta, z, z,
                                  temp, nullptr, 0));
    CUDA_CHECK(cudaMemcpy(result, z, sizeof(result), cudaMemcpyDeviceToHost));
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            float expected = 0;
            for (int k = 0; k < n; k++) {
                expected += float(a[i * n + k]) * float(b[j * n + k]);
            }
            if (float(result[i * n + j]) != expected) {
                std::fprintf(stderr, "Sparse GEMM mismatch at %d,%d: got %g expected %g\n",
                             i, j, float(result[i * n + j]), expected);
                return 1;
            }
        }
    }
    SPARSE_CHECK(cusparseLtMatmulPlanDestroy(&plan));
    SPARSE_CHECK(cusparseLtMatDescriptorDestroy(&left));
    SPARSE_CHECK(cusparseLtMatDescriptorDestroy(&right));
    SPARSE_CHECK(cusparseLtMatDescriptorDestroy(&output));
    SPARSE_CHECK(cusparseLtDestroy(&handle));
    CUDA_CHECK(cudaFree(compressed));
    CUDA_CHECK(cudaFree(temp));
    CUDA_CHECK(cudaFree(x));
    CUDA_CHECK(cudaFree(y));
    CUDA_CHECK(cudaFree(z));
    std::printf("cuSPARSELt 2:4 %s GEMM passed\n", name);
    return 0;
}

int main() {
    return check<half>("FP16", CUDA_R_16F, CUSPARSE_COMPUTE_32F) ||
           check<int8_t>("INT8", CUDA_R_8I, CUSPARSE_COMPUTE_32I) ||
           check<__nv_fp8_e4m3>("FP8", CUDA_R_8F_E4M3, CUSPARSE_COMPUTE_32F);
}
