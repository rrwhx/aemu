/* Check the requester path on CPU-owned, GPU-mapped memory. Synchronize
 * before reading results on the CPU, including the failed CAS cases. */
#include "check.cuh"

using Word = unsigned long long;

struct alignas(16) Pair {
    Word lo, hi;
};

struct Data {
    Pair wide;
    Word x;
    unsigned y;
    bool valid;
};

__global__ void update(Data* data) {
    bool ok = atomicAdd_system(&data->y, 4u) == 0xfffffffeu;
    ok &= atomicAdd_system(&data->x, 4ull) == 0x1fffffffeull;
    ok &= atomicExch_system(&data->y, 11u) == 2;
    ok &= atomicExch_system(&data->x, 22ull) == 0x200000002ull;
    ok &= atomicCAS_system(&data->y, 0, 30) == 11;
    ok &= atomicCAS_system(&data->y, 11, 33) == 11;
    ok &= atomicCAS_system(&data->x, 22, 44) == 22;
    Pair expected{11, 0}, desired{55, 66};
    ok &= !__nv_atomic_compare_exchange(&data->wide, &expected, &desired, false,
                                        __NV_ATOMIC_RELAXED, __NV_ATOMIC_RELAXED,
                                        __NV_THREAD_SCOPE_SYSTEM);
    ok &= expected.lo == 11 && expected.hi == 22;
    ok &= __nv_atomic_compare_exchange(&data->wide, &expected, &desired, false,
                                       __NV_ATOMIC_RELAXED, __NV_ATOMIC_RELAXED,
                                       __NV_THREAD_SCOPE_SYSTEM);
    data->valid = ok;
}

int main() {
    std::setbuf(stdout, nullptr);
    CUDA_CHECK(cudaSetDevice(0));
    int full;
    CUDA_CHECK(cudaDeviceGetAttribute(&full, cudaDevAttrHostNativeAtomicSupported, 0));
    std::printf("host native atomics full=%d\n", full);
#if CUDART_VERSION >= 13050
    int partial;
    CUDA_CHECK(cudaDeviceGetAttribute(&partial, cudaDevAttrOnlyPartialHostNativeAtomicSupported, 0));
    cudaAtomicOperation ops[] = {cudaAtomicOperationIntegerAdd, cudaAtomicOperationExchange,
                                 cudaAtomicOperationCAS, cudaAtomicOperationFloatAdd};
    unsigned caps[4];
    CUDA_CHECK(cudaDeviceGetHostAtomicCapabilities(caps, ops, 4, 0));
    std::printf("host native atomics partial=%d add=%#x swap=%#x cas=%#x fadd=%#x\n",
                partial, caps[0], caps[1], caps[2], caps[3]);
#endif
    Data *host, *device;
    CUDA_CHECK(cudaHostAlloc(&host, sizeof(Data), cudaHostAllocMapped));
    CUDA_CHECK(cudaHostGetDevicePointer(&device, host, 0));
    *host = Data{{11, 22}, 0x1fffffffeull, 0xfffffffeu, false};
    update<<<1, 1>>>(device);
    CUDA_CHECK(cudaGetLastError());
    CUDA_CHECK(cudaDeviceSynchronize());
    bool ok = host->valid && host->wide.lo == 55 && host->wide.hi == 66 &&
              host->x == 44 && host->y == 33;
    CUDA_CHECK(cudaFreeHost(host));
    if (!ok) {
        std::fprintf(stderr, "mapped host atomic result mismatch\n");
        return 1;
    }
    std::puts("AEMU_HOST_ATOMICS_OK");
}
