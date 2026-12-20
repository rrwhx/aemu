/* Column-major GEMM with non-symmetric inputs. Integer-valued operands
 * are exactly representable in both low-precision formats. */
#pragma once
#include "check.cuh"

struct Dense {
    static constexpr int n = 128;
    unsigned short *a, *b;
    float* c;
    static int left(int i, int k) {
        return (i * 7 + k * 3 + k / 5) % 5 - 2;
    }
    static int right(int k, int j) {
        return (k * 5 + j * 7 + j / 3) % 7 - 3;
    }

    static unsigned short pack(int x, bool bf16) {
        static const unsigned short fp[] = {0, 0x3c00, 0x4000, 0x4200};
        static const unsigned short bf[] = {0, 0x3f80, 0x4000, 0x4040};
        return (x < 0 ? 0x8000 : 0) | (bf16 ? bf : fp)[std::abs(x)];
    }

    explicit Dense(bool bf16) {
        unsigned short x[n * n], y[n * n];
        for (int j = 0; j < n; ++j) {
            for (int i = 0; i < n; ++i) {
                x[i + j * n] = pack(left(i, j), bf16);
                y[i + j * n] = pack(right(i, j), bf16);
            }
        }
        CUDA_CHECK(cudaMalloc(&a, sizeof(x)));
        CUDA_CHECK(cudaMalloc(&b, sizeof(y)));
        CUDA_CHECK(cudaMalloc(&c, n * n * sizeof(float)));
        CUDA_CHECK(cudaMemcpy(a, x, sizeof(x), cudaMemcpyHostToDevice));
        CUDA_CHECK(cudaMemcpy(b, y, sizeof(y), cudaMemcpyHostToDevice));
    }

    bool verify() {
        float z[n * n];
        CUDA_CHECK(cudaMemcpy(z, c, sizeof(z), cudaMemcpyDeviceToHost));
        for (int j = 0; j < n; ++j) {
            for (int i = 0; i < n; ++i) {
                int sum = 0;
                for (int k = 0; k < n; ++k) {
                    sum += left(i, k) * right(k, j);
                }
                if (z[i + j * n] != sum) {
                    std::printf("Mismatch at (%d,%d) got %f expected %d\n", i, j, z[i + j * n], sum);
                    return false;
                }
            }
        }
        std::puts("Dense GEMM passed");
        return true;
    }

    ~Dense() {
        CUDA_CHECK(cudaFree(c));
        CUDA_CHECK(cudaFree(b));
        CUDA_CHECK(cudaFree(a));
    }
};
