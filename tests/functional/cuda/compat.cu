// Optional SDK test. Compile the same program with each installed toolkit.
#include <cuda.h>
#include <cuda_runtime.h>
#include <cstdio>

extern "C" __global__ void square(unsigned *out) {
    unsigned i = threadIdx.x;
    out[i] = i * i + 3;
}

#ifndef KERNEL_ONLY
#define CHECK(call) do {                                                     \
    int rc = (call);                                                         \
    if (rc) { std::fprintf(stderr, "%s failed (%d)\n", #call, rc); return 1; } \
} while (0)

int main() {
    CUcontext ctx;
    CHECK(cuInit(0));
#if CUDA_VERSION >= 13000
    CHECK(cuCtxCreate(&ctx, nullptr, 0, 0));
#else
    CHECK(cuCtxCreate(&ctx, 0, 0));
#endif
    cudaDeviceProp prop;
    CHECK(cudaGetDeviceProperties(&prop, 0));
    int sms, version;
    CHECK(cudaDeviceGetAttribute(&sms, cudaDevAttrMultiProcessorCount, 0));
    CHECK(cudaRuntimeGetVersion(&version));
    if (version / 1000 != CUDART_VERSION / 1000 || prop.major != 10 ||
        prop.multiProcessorCount != sms || !prop.sharedMemPerBlockOptin || !prop.managedMemory) {
        return 2;
    }
    unsigned *out, result[32];
    CHECK(cudaMalloc(&out, sizeof(result)));
    square<<<1, 32>>>(out);
    CHECK(cudaGetLastError());
    CHECK(cudaMemcpy(result, out, sizeof(result), cudaMemcpyDeviceToHost));
    CHECK(cudaFree(out));
    CHECK(cudaMallocManaged(&out, sizeof(result)));
    square<<<1, 32>>>(out);
    CHECK(cudaDeviceSynchronize());
    for (unsigned i = 0; i < 32; ++i) {
        if (result[i] != i * i + 3 || out[i] != result[i]) return 3;
    }
    CHECK(cudaFree(out));
    CHECK(cuCtxDestroy(ctx));
    std::printf("CUDART %d SDK %d device properties and launch passed\n", version, CUDART_VERSION);
}
#endif
