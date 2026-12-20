// Real cuFFT calls. Exercise a nontrivial complex input in both directions.
#include "check.cuh"
#include <cufft.h>
#include <cmath>

static void fft_check(cufftResult status) {
    if (status != CUFFT_SUCCESS) {
        std::fprintf(stderr, "cuFFT error %d\n", status);
        std::exit(1);
    }
}

int main() {
    constexpr int n = 64;
    cufftComplex input[n], output[n], *data;
    for (int i = 0; i < n; i++) {
        input[i] = {float(i % 7 - 3), float((i * 5) % 9 - 4)};
    }
    CUDA_CHECK(cudaMalloc(&data, sizeof(input)));
    CUDA_CHECK(cudaMemcpy(data, input, sizeof(input), cudaMemcpyHostToDevice));
    cufftHandle plan;
    fft_check(cufftPlan1d(&plan, n, CUFFT_C2C, 1));
    fft_check(cufftExecC2C(plan, data, data, CUFFT_FORWARD));
    CUDA_CHECK(cudaMemcpy(output, data, sizeof(output), cudaMemcpyDeviceToHost));
    for (int k = 0; k < n; k++) {
        double x = 0, y = 0;
        for (int i = 0; i < n; i++) {
            double angle = -2 * std::acos(-1.0) * k * i / n;
            x += input[i].x * std::cos(angle) - input[i].y * std::sin(angle);
            y += input[i].x * std::sin(angle) + input[i].y * std::cos(angle);
        }
        if (!(std::hypot(output[k].x - x, output[k].y - y) < 5e-5)) {
            std::fprintf(stderr, "cuFFT mismatch at %d: %g %g expected %g %g\n",
                         k, output[k].x, output[k].y, x, y);
            return 1;
        }
    }
    fft_check(cufftExecC2C(plan, data, data, CUFFT_INVERSE));
    CUDA_CHECK(cudaMemcpy(output, data, sizeof(output), cudaMemcpyDeviceToHost));
    for (int i = 0; i < n; i++) {
        if (!(std::hypot(output[i].x / n - input[i].x, output[i].y / n - input[i].y) < 1e-5)) {
            std::fprintf(stderr, "cuFFT round trip failed at %d\n", i);
            return 1;
        }
    }
    fft_check(cufftDestroy(plan));
    CUDA_CHECK(cudaFree(data));
    std::puts("cuFFT forward and inverse passed");
    return 0;
}
