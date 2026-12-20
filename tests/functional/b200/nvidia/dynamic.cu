/* CUDA Dynamic Parallelism 2, distinct from launching an uploaded graph. */
#include "check.cuh"

constexpr unsigned count = 128;

__global__ void update(unsigned* data, unsigned bias) {
    unsigned i = blockIdx.x * blockDim.x + threadIdx.x;
    data[i] = data[i] * 3 + i + bias;
}

__global__ void parent(unsigned* data, unsigned* status) {
    update<<<4, 32, 0, cudaStreamFireAndForget>>>(data, 1);
    status[0] = cudaGetLastError();
    update<<<4, 32, 0, cudaStreamTailLaunch>>>(data, 2);
    status[1] = cudaGetLastError();
}

int main() {
    unsigned *data, result[count + 2];
    CUDA_CHECK(cudaMalloc(&data, sizeof(result)));
    CUDA_CHECK(cudaMemset(data, 0, sizeof(result)));
    unsigned expected[count] = {};
    for (unsigned step = 0; step < 2; step++) {
        CUDA_CHECK(cudaMemset(data + count, 0xff, 2 * sizeof(unsigned)));
        parent<<<1, 1>>>(data, data + count);
        CUDA_CHECK(cudaGetLastError());
        CUDA_CHECK(cudaDeviceSynchronize());
        CUDA_CHECK(cudaMemcpy(result, data, sizeof(result), cudaMemcpyDeviceToHost));
        if (result[count] != cudaSuccess || result[count + 1] != cudaSuccess) {
            std::fprintf(stderr, "Device launch returned %u and %u\n", result[count], result[count + 1]);
            return 1;
        }
        for (unsigned i = 0; i < count; i++) {
            expected[i] = 3 * (3 * expected[i] + i + 1) + i + 2;
            if (result[i] != expected[i]) {
                std::fprintf(stderr, "CDP mismatch at %u, got %u expected %u\n",
                             i, result[i], expected[i]);
                return 1;
            }
        }
    }
    CUDA_CHECK(cudaFree(data));
    std::puts("Dynamic child launches passed");
    return 0;
}
