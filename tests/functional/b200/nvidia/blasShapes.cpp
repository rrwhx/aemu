/* Odd GEMV dimensions, non-unit increments and strided batches.
 * Dyadic inputs keep every product and sum exactly representable. */
#include "blasCheck.cuh"
#include "computeCheck.cuh"

static void gemv(cublasHandle_t handle, bool transpose) {
    constexpr int rows = 137, cols = 67, ld = rows + 3, incx = 2, incy = 3;
    const int inputs = transpose ? rows : cols;
    const int outputs = transpose ? cols : rows;
    DeviceArray<float> a(ld * cols), x(inputs * incx), y(outputs * incy);
    a.fill(102);
    x.fill(302);
    y.fill(504);
    const float alpha = 2, beta = -0.5f;
    check(cublasSgemv(handle, transpose ? CUBLAS_OP_T : CUBLAS_OP_N, rows, cols,
                      &alpha, a.ptr, ld, x.ptr, incx, &beta, y.ptr, incy));
    auto expected = y.host;
    for (int i = 0; i < outputs; i++) {
        float sum = 0;
        for (int k = 0; k < inputs; k++) {
            sum += a.host[transpose ? k + i * ld : i + k * ld] * x.host[k * incx];
        }
        expected[i * incy] = alpha * sum + beta * expected[i * incy];
    }
    y.download();
    Comparison diff{0};
    for (size_t i = 0; i < expected.size(); i++) {
        diff.check(y.host[i], expected[i]);
    }
    std::printf("GEMV %c passed outputs=%d\n", transpose ? 'T' : 'N', outputs);
}

static void batched(cublasHandle_t handle) {
    constexpr int m = 33, n = 17, k = 65, batches = 3;
    constexpr int lda = k + 3, ldb = k + 7, ldc = m + 3;
    constexpr int sa = lda * m + 12, sb = ldb * n + 8, sc = ldc * n + 4;
    DeviceArray<float> a(batches * sa), b(batches * sb), c(batches * sc);
    a.fill(211);
    b.fill(432);
    c.fill(654);
    const float alpha = -1, beta = 0.5f;
    check(cublasSgemmStridedBatched(handle, CUBLAS_OP_T, CUBLAS_OP_N, m, n, k,
                                    &alpha, a.ptr, lda, sa, b.ptr, ldb, sb,
                                    &beta, c.ptr, ldc, sc, batches));
    auto expected = c.host;
    for (int z = 0; z < batches; z++) {
        for (int j = 0; j < n; j++) {
            for (int i = 0; i < m; i++) {
                float sum = 0;
                for (int t = 0; t < k; t++) {
                    sum += a.host[z * sa + lda * i + t] * b.host[z * sb + ldb * j + t];
                }
                int index = z * sc + ldc * j + i;
                expected[index] = alpha * sum + beta * expected[index];
            }
        }
    }
    c.download();
    Comparison diff{0};
    for (size_t i = 0; i < expected.size(); i++) {
        diff.check(c.host[i], expected[i]);
    }
    std::printf("Strided GEMM passed outputs=%d\n", m * n * batches);
}

int main() {
    std::setbuf(stdout, nullptr);
    cublasHandle_t handle;
    check(cublasCreate(&handle));
    gemv(handle, false);
    gemv(handle, true);
    batched(handle);
    check(cublasDestroy(handle));
    return 0;
}
