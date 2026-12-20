/* Run the same dependent grid pair through libcudart or the guest driver. */
#include "check.cuh"

constexpr unsigned cols = 32, rows = 8, words = cols * rows;

__global__ void publish(unsigned* data) {
    cudaTriggerProgrammaticLaunchCompletion();
    unsigned i = blockIdx.x * blockDim.x + threadIdx.x;
    data[i] = 3 * i + 1;
    __threadfence();
}

__global__ void consume(unsigned* data) {
    unsigned i = blockIdx.x * blockDim.x + threadIdx.x;
    cudaGridDependencySynchronize();
    __threadfence_block();
    data[i] += data[words + i];
    __threadfence_system();
}

__global__ void transform(unsigned* data, unsigned scale, unsigned bias) {
    unsigned i = blockIdx.x * blockDim.x + threadIdx.x;
    data[i] = data[i] * scale + bias;
}

__global__ void cluster_rank(unsigned* data) {
    unsigned rank;
    asm("mov.u32 %0, %%cluster_ctarank;" : "=r"(rank));
    data[blockIdx.x] = gridDim.x * 10 + rank;
}

int main() {
    unsigned *data, result[words];
    CUDA_CHECK(cudaMalloc(&data, 2 * sizeof(result)));
    cudaStream_t stream;
    CUDA_CHECK(cudaStreamCreate(&stream));
    publish<<<2 * rows, cols, 0, stream>>>(data);
    cudaLaunchAttribute attr{};
    attr.id = cudaLaunchAttributeProgrammaticStreamSerialization;
    attr.val.programmaticStreamSerializationAllowed = 1;
    cudaLaunchConfig_t config{};
    config.gridDim = rows;
    config.blockDim = cols;
    config.stream = stream;
    config.attrs = &attr;
    config.numAttrs = 1;
    CUDA_CHECK(cudaLaunchKernelEx(&config, consume, data));
    CUDA_CHECK(cudaStreamSynchronize(stream));
    CUDA_CHECK(cudaMemcpy(result, data, sizeof(result), cudaMemcpyDeviceToHost));
    for (unsigned i = 0; i < words; i++) {
        if (result[i] != 6 * i + 3 * words + 2) {
            std::fprintf(stderr, "Dependent launch mismatch at %u, got %u\n", i, result[i]);
            std::exit(1);
        }
    }
    std::puts("Dependent launch passed");

    // Capture copies the scalar arguments, but each replay reads the
    // current device data. Destroy both the graph and the origin stream.
    cudaGraph_t graph;
    cudaGraphExec_t exec;
    CUDA_CHECK(cudaStreamBeginCapture(stream, cudaStreamCaptureModeGlobal));
    for (unsigned n = 1; n <= 2; n++) {
        transform<<<rows, cols, 0, stream>>>(data, n, n + 1);
    }
    CUDA_CHECK(cudaStreamEndCapture(stream, &graph));
    CUDA_CHECK(cudaGraphInstantiate(&exec, graph, 0));
    CUDA_CHECK(cudaGraphDestroy(graph));
    CUDA_CHECK(cudaStreamDestroy(stream));
    for (int replay = 0; replay < 3; replay++) {
        CUDA_CHECK(cudaGraphLaunch(exec, nullptr));
    }
    CUDA_CHECK(cudaMemcpy(result, data, sizeof(result), cudaMemcpyDeviceToHost));
    for (unsigned i = 0; i < words; i++) {
        // One replay transforms x to (x + 2) * 2 + 3.
        unsigned expected = 8 * (6 * i + 3 * words + 2) + 49;
        if (result[i] != expected) {
            std::fprintf(stderr, "Graph replay at %u got %u expected %u\n", i, result[i], expected);
            return 1;
        }
    }
    CUDA_CHECK(cudaGraphExecDestroy(exec));
    std::puts("Captured kernels passed");

    // Block indices span the entire grid. Cluster ranks restart for
    // every two blocks, including when using the host adapter.
    attr.id = cudaLaunchAttributeClusterDimension;
    attr.val.clusterDim = {2, 1, 1};
    config.stream = nullptr;
    config.gridDim = 6;
    config.blockDim = 1;
    CUDA_CHECK(cudaLaunchKernelEx(&config, cluster_rank, data));
    CUDA_CHECK(cudaMemcpy(result, data, 6 * sizeof(unsigned), cudaMemcpyDeviceToHost));
    for (unsigned i = 0; i < 6; i++) {
        if (result[i] != 60 + i % 2) {
            std::fprintf(stderr, "Cluster rank mismatch at %u, got %u\n", i, result[i]);
            return 1;
        }
    }
    CUDA_CHECK(cudaFree(data));
    std::puts("Cluster ranks passed");
    return 0;
}
