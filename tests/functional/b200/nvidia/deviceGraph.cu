/* A graph kernel submits a second uploaded graph on the same GPU. */
#include "check.cuh"

constexpr unsigned count = 128;

__global__ void child(unsigned* data) {
    unsigned i = blockIdx.x * blockDim.x + threadIdx.x;
    data[i] = 3 * data[i] + i + 1;
}

__global__ void parent(cudaGraphExec_t graph, unsigned* status, bool tail) {
    *status = cudaGraphLaunch(graph, tail ? cudaStreamGraphTailLaunch : cudaStreamGraphFireAndForget);
}

static cudaGraphExec_t finish_capture(cudaStream_t stream) {
    cudaGraph_t graph;
    cudaGraphExec_t exec;
    CUDA_CHECK(cudaStreamEndCapture(stream, &graph));
    CUDA_CHECK(cudaGraphInstantiate(&exec, graph, cudaGraphInstantiateFlagDeviceLaunch));
    CUDA_CHECK(cudaGraphDestroy(graph));
    return exec;
}

int main() {
    unsigned* data;
    unsigned result[count + 1];
    CUDA_CHECK(cudaMalloc(&data, sizeof(result)));
    CUDA_CHECK(cudaMemset(data, 0, sizeof(result)));
    cudaStream_t stream;
    CUDA_CHECK(cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking));
    CUDA_CHECK(cudaStreamBeginCapture(stream, cudaStreamCaptureModeGlobal));
    child<<<4, 32, 0, stream>>>(data);
    CUDA_CHECK(cudaGetLastError());
    cudaGraphExec_t leaf = finish_capture(stream);
    CUDA_CHECK(cudaGraphUpload(leaf, stream));
    CUDA_CHECK(cudaStreamSynchronize(stream));

    unsigned factor = 0;
    for (int mode = 0; mode < 2; mode++) {
        bool tail = mode == 0;
        CUDA_CHECK(cudaStreamBeginCapture(stream, cudaStreamCaptureModeGlobal));
        parent<<<1, 1, 0, stream>>>(leaf, data + count, tail);
        CUDA_CHECK(cudaGetLastError());
        cudaGraphExec_t root = finish_capture(stream);
        for (int replay = 0; replay < 2; replay++) {
            CUDA_CHECK(cudaMemsetAsync(data + count, 0xff, sizeof(unsigned), stream));
            CUDA_CHECK(cudaGraphLaunch(root, stream));
            CUDA_CHECK(cudaStreamSynchronize(stream));
            CUDA_CHECK(cudaMemcpy(result, data, sizeof(result), cudaMemcpyDeviceToHost));
            if (result[count] != cudaSuccess) {
                std::fprintf(stderr, "Device cudaGraphLaunch returned %u\n", result[count]);
                return 1;
            }
            factor = 3 * factor + 1;
            for (unsigned i = 0; i < count; i++) {
                if (result[i] != factor * (i + 1)) {
                    std::fprintf(stderr, "Child graph mismatch at %u, got %u expected %u\n",
                                 i, result[i], factor * (i + 1));
                    return 1;
                }
            }
        }
        CUDA_CHECK(cudaGraphExecDestroy(root));
        std::printf("Device graph %s passed\n", tail ? "tail launch" : "fire and forget");
    }
    CUDA_CHECK(cudaGraphExecDestroy(leaf));
    CUDA_CHECK(cudaStreamDestroy(stream));
    CUDA_CHECK(cudaFree(data));
    return 0;
}
