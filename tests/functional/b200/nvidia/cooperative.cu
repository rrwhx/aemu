// A block cannot complete this ring exchange until every block is resident.
#include "check.cuh"
#include <cooperative_groups.h>

__global__ void ring(unsigned* data) {
    auto grid = cooperative_groups::this_grid();
    unsigned i = blockIdx.x * blockDim.x + threadIdx.x;
    data[i] = 5 * i + 7;
    grid.sync();
    unsigned peer = (blockIdx.x + 1) % gridDim.x;
    unsigned value = data[peer * blockDim.x + threadIdx.x];
    grid.sync();
    data[i] = value;
}

int main() {
    constexpr unsigned blocks = 4, threads = 32;
    unsigned *data, result[blocks * threads];
    CUDA_CHECK(cudaMalloc(&data, sizeof(result)));
    void* args[] = {&data};
    CUDA_CHECK(cudaLaunchCooperativeKernel((void*)ring, blocks, threads, args));
    CUDA_CHECK(cudaDeviceSynchronize());
    CUDA_CHECK(cudaMemcpy(result, data, sizeof(result), cudaMemcpyDeviceToHost));
    CUDA_CHECK(cudaFree(data));
    for (unsigned i = 0; i < blocks * threads; i++) {
        if (result[i] != 5 * ((i + threads) % (blocks * threads)) + 7) {
            std::fprintf(stderr, "Cooperative exchange failed at %u\n", i);
            return 1;
        }
    }
    std::puts("Cooperative grid passed");
    return 0;
}
