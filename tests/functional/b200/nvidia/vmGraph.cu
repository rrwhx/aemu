/* Exercise the native driver, including VA aliases and repeated CUDA Graphs. */
#include "driverCheck.cuh"

__global__ void increment(unsigned* counter) {
    ++*counter;
}

static void verify(CUdeviceptr address, unsigned expected) {
    unsigned actual;
    DRIVER_CHECK(cuMemcpyDtoH(&actual, address, sizeof(actual)));
    if (actual != expected) {
        std::fprintf(stderr, "counter = %u, expected %u\n", actual, expected);
        std::exit(1);
    }
}

static void test_pool() {
    cudaStream_t stream;
    CUDA_CHECK(cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking));
    cudaMemPool_t pool;
    CUDA_CHECK(cudaDeviceGetDefaultMemPool(&pool, 0));
    uint64_t threshold = 8u << 20;
    CUDA_CHECK(cudaMemPoolSetAttribute(pool, cudaMemPoolAttrReleaseThreshold, &threshold));
    for (unsigned pass = 0; pass < 4; ++pass) {
        unsigned* counter;
        CUDA_CHECK(cudaMallocAsync(&counter, 4096, stream));
        CUDA_CHECK(cudaMemsetAsync(counter, 0, 4096, stream));
        increment<<<1, 1, 0, stream>>>(counter);
        unsigned value = 0;
        CUDA_CHECK(cudaMemcpyAsync(&value, counter, sizeof(value), cudaMemcpyDeviceToHost, stream));
        CUDA_CHECK(cudaFreeAsync(counter, stream));
        CUDA_CHECK(cudaStreamSynchronize(stream));
        if (value != 1) {
            std::fprintf(stderr, "pool pass %u returned %u\n", pass, value);
            std::exit(1);
        }
    }
    CUDA_CHECK(cudaMemPoolTrimTo(pool, 0));
    CUDA_CHECK(cudaStreamDestroy(stream));
    std::puts("Async pool passed");
}

__global__ void count_lanes(unsigned* resident, unsigned* managed) {
    unsigned* dst = threadIdx.x < 16 ? resident : managed;
    atomicAdd(dst, 1u);
}

static void test_replay() {
    unsigned *resident, *managed;
    CUDA_CHECK(cudaMalloc(&resident, sizeof(unsigned)));
    CUDA_CHECK(cudaMemset(resident, 0, sizeof(unsigned)));
    CUDA_CHECK(cudaMallocManaged(&managed, 4096));
    *managed = 0;
    // The second half-warp faults. A replay must not double-count the first.
    count_lanes<<<1, 32>>>(resident, managed);
    CUDA_CHECK(cudaDeviceSynchronize());
    unsigned first;
    CUDA_CHECK(cudaMemcpy(&first, resident, sizeof(first), cudaMemcpyDeviceToHost));
    if (first != 16 || *managed != 16) {
        std::fprintf(stderr, "replayed atomics = %u, %u, expected 16 each\n", first, *managed);
        std::exit(1);
    }
    CUDA_CHECK(cudaFree(managed));
    CUDA_CHECK(cudaFree(resident));
    std::puts("Managed replay passed");
}

// A page fault in an LDGSTS source must not publish the barrier arrival
// early. A second stream consumes the tile after the producer event.
template <bool partial>
__global__ void stage(const uint4* source, uint4* out) {
    __shared__ __align__(16) uint4 data[32];
    __shared__ __align__(8) unsigned long long ready;
    unsigned lane = threadIdx.x;
    unsigned bar = __cvta_generic_to_shared(&ready);
    if (!lane) {
        asm volatile("mbarrier.init.shared::cta.b64 [%0],32;" ::"r"(bar) : "memory");
    }
    __syncthreads();
    unsigned dst = __cvta_generic_to_shared(data + lane);
    if constexpr (partial) {
        asm volatile("cp.async.ca.shared.global.L2::128B [%0],[%1],16,8;" ::"r"(dst), "l"(source + lane) : "memory");
    } else {
        asm volatile("cp.async.ca.shared.global [%0],[%1],16;" ::"r"(dst), "l"(source + lane) : "memory");
    }
    asm volatile("cp.async.mbarrier.arrive.noinc.shared::cta.b64 [%0];\n"
                 "{.reg .pred complete; retry: "
                 "mbarrier.try_wait.parity.shared::cta.b64 complete,[%0],0;"
                 " @!complete bra retry; }" ::"r"(bar) : "memory");
    out[lane] = data[31 - lane];
}

__global__ void consume(uint4* data) {
    data[threadIdx.x].x += threadIdx.x + 1;
}

static void test_copy_replay() {
    uint4 *src, *dst, actual[32];
    CUDA_CHECK(cudaMallocManaged(&src, sizeof(actual)));
    CUDA_CHECK(cudaMalloc(&dst, sizeof(actual)));
    cudaStream_t producer, consumer;
    cudaEvent_t ready;
    CUDA_CHECK(cudaStreamCreateWithFlags(&producer, cudaStreamNonBlocking));
    CUDA_CHECK(cudaStreamCreateWithFlags(&consumer, cudaStreamNonBlocking));
    CUDA_CHECK(cudaEventCreateWithFlags(&ready, cudaEventDisableTiming));
    for (unsigned round = 0; round < 2; round++) {
        for (unsigned i = 0; i < 32; i++) {
            src[i] = make_uint4(3 * i + round, i, i * i, ~i);
        }
        if (round) {
            stage<true><<<1, 32, 0, producer>>>(src, dst);
        } else {
            stage<false><<<1, 32, 0, producer>>>(src, dst);
        }
        CUDA_CHECK(cudaEventRecord(ready, producer));
        CUDA_CHECK(cudaStreamWaitEvent(consumer, ready));
        consume<<<1, 32, 0, consumer>>>(dst);
        CUDA_CHECK(cudaStreamSynchronize(consumer));
        CUDA_CHECK(cudaMemcpy(actual, dst, sizeof(actual), cudaMemcpyDeviceToHost));
        for (unsigned i = 0; i < 32; i++) {
            unsigned j = 31 - i;
            uint4 v = actual[i];
            if (v.x != 3 * j + round + i + 1 || v.y != j ||
                v.z != (round ? 0 : j * j) || v.w != (round ? 0 : ~j)) {
                std::fprintf(stderr, "Managed async copy mismatch on pass %u lane %u\n", round, i);
                std::exit(1);
            }
        }
    }
    CUDA_CHECK(cudaEventDestroy(ready));
    CUDA_CHECK(cudaStreamDestroy(consumer));
    CUDA_CHECK(cudaStreamDestroy(producer));
    CUDA_CHECK(cudaFree(dst));
    CUDA_CHECK(cudaFree(src));
    std::puts("Managed async transfer passed");
}

static void test_prefetch() {
    unsigned* counter;
    CUDA_CHECK(cudaMallocManaged(&counter, 4096));
    *counter = 41;
    prefetch(counter, 4096, cudaMemLocationTypeDevice);
    increment<<<1, 1>>>(counter);
    prefetch(counter, 4096, cudaMemLocationTypeHost);
    CUDA_CHECK(cudaDeviceSynchronize());
    if (*counter != 42) {
        std::fprintf(stderr, "managed counter = %u, expected 42\n", *counter);
        std::exit(1);
    }
    CUDA_CHECK(cudaFree(counter));
    std::puts("Managed prefetch passed");
}

int main(int argc, char** argv) {
    CUDA_CHECK(cudaSetDevice(0));
    CUmemAllocationProp prop = {};
    prop.type = CU_MEM_ALLOCATION_TYPE_PINNED;
    prop.location = {CU_MEM_LOCATION_TYPE_DEVICE, 0};
    CUmemAccessDesc access = {};
    access.location = prop.location;
    access.flags = CU_MEM_ACCESS_FLAGS_PROT_READWRITE;
    size_t granule;
    DRIVER_CHECK(cuMemGetAllocationGranularity(&granule, &prop, CU_MEM_ALLOC_GRANULARITY_MINIMUM));
    constexpr size_t span = 32ULL << 30;
    CUdeviceptr base;
    DRIVER_CHECK(cuMemAddressReserve(&base, span, 0, 0, 0));
    CUdeviceptr alias = base + span - granule;
    CUmemGenericAllocationHandle allocation;
    DRIVER_CHECK(cuMemCreate(&allocation, granule, &prop, 0));
    DRIVER_CHECK(cuMemMap(base, granule, 0, allocation, 0));
    DRIVER_CHECK(cuMemMap(alias, granule, 0, allocation, 0));
    DRIVER_CHECK(cuMemSetAccess(base, granule, &access, 1));
    DRIVER_CHECK(cuMemSetAccess(alias, granule, &access, 1));

    unsigned value = 41;
    DRIVER_CHECK(cuMemcpyHtoD(base, &value, sizeof(value)));
    auto counter = reinterpret_cast<unsigned*>(alias);
    increment<<<1, 1>>>(counter);
    CUDA_CHECK(cudaDeviceSynchronize());
    verify(base, 42);
    std::puts("VMM aliases passed");

    if (argc > 1) {
        if (!std::strcmp(argv[1], "readonly")) {
            access.flags = CU_MEM_ACCESS_FLAGS_PROT_READ;
            DRIVER_CHECK(cuMemSetAccess(alias, granule, &access, 1));
            verify(alias, 42);
        } else if (!std::strcmp(argv[1], "unmap")) {
            DRIVER_CHECK(cuMemUnmap(alias, granule));
            verify(base, 42);
        } else {
            return 2;
        }
        increment<<<1, 1>>>(counter);
        cudaError_t status = cudaDeviceSynchronize();
        std::printf("Access fault returned %d at %#llx\n", status, (unsigned long long)alias);
        return status == cudaErrorIllegalAddress || status == cudaErrorLaunchFailure ? 0 : 1;
    }

    cudaStream_t stream;
    CUDA_CHECK(cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking));
    cudaGraph_t graph;
    CUDA_CHECK(cudaStreamBeginCapture(stream, cudaStreamCaptureModeGlobal));
    constexpr unsigned nodes = 256;
    for (unsigned i = 0; i < nodes; ++i) {
        increment<<<1, 1, 0, stream>>>(counter);
    }
    CUDA_CHECK(cudaStreamEndCapture(stream, &graph));
    cudaGraphExec_t exec;
    CUDA_CHECK(cudaGraphInstantiate(&exec, graph, 0));
    for (unsigned replay = 1; replay <= 3; ++replay) {
        CUDA_CHECK(cudaGraphLaunch(exec, stream));
        CUDA_CHECK(cudaStreamSynchronize(stream));
        verify(base, 42 + replay * nodes);
    }
    CUDA_CHECK(cudaGraphExecDestroy(exec));
    CUDA_CHECK(cudaGraphDestroy(graph));
    CUDA_CHECK(cudaStreamDestroy(stream));
    DRIVER_CHECK(cuMemUnmap(alias, granule));
    verify(base, 42 + 3 * nodes);
    DRIVER_CHECK(cuMemUnmap(base, granule));
    DRIVER_CHECK(cuMemRelease(allocation));
    DRIVER_CHECK(cuMemAddressFree(base, span));
    std::puts("CUDA Graph replay passed");
    test_pool();
    test_prefetch();
    test_replay();
    test_copy_replay();
    return 0;
}
