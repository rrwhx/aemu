// Exercise actual driver-encoded tensor maps and native SM100a code.
#include "check.cuh"
#include <cuda.h>
#include <cmath>

using Map = CUtensorMap;
constexpr unsigned cols = 32, rows = 8, words = cols * rows;

static void driver(CUresult rc) {
    if (rc != CUDA_SUCCESS) {
        const char* message = nullptr;
        cuGetErrorString(rc, &message);
        std::fprintf(stderr, "CUDA driver error %d (%s)\n", rc, message ? message : "unknown");
        std::exit(1);
    }
}

__device__ void wait_tile(unsigned bar) {
    asm volatile("{ .reg .pred p; wait_loop: mbarrier.try_wait.parity.shared::cta.b64 p,[%0],0;"
                 " @!p bra wait_loop; }" ::"r"(bar) : "memory");
    __syncthreads();
}

__global__ void permute(const __grid_constant__ Map src, const __grid_constant__ Map dst) {
    __shared__ __align__(128) unsigned data[4 * cols];
    __shared__ __align__(8) unsigned long long ready;
    unsigned bar = __cvta_generic_to_shared(&ready);
    unsigned tile = __cvta_generic_to_shared(data);
    if (!threadIdx.x) {
        asm volatile("mbarrier.init.shared::cta.b64 [%0],1;\n"
                     "mbarrier.arrive.expect_tx.shared::cta.b64 _,[%0],%1;\n"
                     "fence.proxy.async.shared::cta;" ::
                         "r"(bar),
                     "r"((unsigned)sizeof(data)) : "memory");
        asm volatile("cp.async.bulk.tensor.2d.shared::cluster.global.tile::gather4"
                     ".mbarrier::complete_tx::bytes [%0],[%1,{%2,%3,%4,%5,%6}],[%7];" ::"r"(tile),
                     "l"(&src), "r"(0), "r"(5), "r"(1), "r"(7), "r"(2),
                     "r"(bar) : "memory");
    }
    __syncthreads();
    wait_tile(bar);
    if (!threadIdx.x) {
        asm volatile("cp.async.bulk.tensor.2d.global.shared::cta.tile::scatter4.bulk_group"
                     " [%0,{%1,%2,%3,%4,%5}],[%6];\n"
                     "cp.async.bulk.commit_group; cp.async.bulk.wait_group.read 0;" ::"l"(&dst),
                     "r"(0), "r"(0), "r"(3), "r"(6), "r"(4),
                     "r"(tile) : "memory");
    }
}

__global__ void patches(const __grid_constant__ Map src, unsigned* out) {
    __shared__ __align__(128) unsigned data[words];
    __shared__ __align__(8) unsigned long long ready;
    unsigned bar = __cvta_generic_to_shared(&ready);
    unsigned tile = __cvta_generic_to_shared(data);
    if (!threadIdx.x) {
        asm volatile("mbarrier.init.shared::cta.b64 [%0],1;\n"
                     "mbarrier.arrive.expect_tx.shared::cta.b64 _,[%0],%1;\n"
                     "fence.proxy.async.shared::cta;" ::
                         "r"(bar),
                     "r"((unsigned)sizeof(data)) : "memory");
        asm volatile("cp.async.bulk.tensor.4d.shared::cluster.global.im2col"
                     ".mbarrier::complete_tx::bytes [%0],[%1,{%2,%3,%2,%2}],[%4],{%5,%6};" ::"r"(tile),
                     "l"(&src), "r"(0), "r"(-1), "r"(bar),
                     "h"((unsigned short)1), "h"((unsigned short)0) : "memory");
    }
    __syncthreads();
    wait_tile(bar);
    for (unsigned i = threadIdx.x; i < words; i += blockDim.x) {
        out[i] = data[i];
    }
    __syncthreads();
    if (!threadIdx.x) {
        asm volatile("cp.reduce.async.bulk.global.shared::cta.bulk_group.add.u32 [%0],[%1],%2;\n"
                     "cp.async.bulk.commit_group; cp.async.bulk.wait_group.read 0;" ::"l"(out),
                     "r"(tile), "r"((unsigned)sizeof(data)) : "memory");
    }
}

__global__ void maximum(const __grid_constant__ Map dst) {
    __shared__ __align__(128) unsigned data[cols];
    data[threadIdx.x] = 3 * (cols - threadIdx.x);
    __syncthreads();
    if (!threadIdx.x) {
        asm volatile("fence.proxy.async.shared::cta;\n"
                     "cp.reduce.async.bulk.tensor.2d.global.shared::cta.max.bulk_group"
                     " [%0,{%1,%1}],[%2];\n"
                     "cp.async.bulk.commit_group; cp.async.bulk.wait_group.read 0;" ::"l"(&dst),
                     "r"(0), "r"((unsigned)__cvta_generic_to_shared(data)) : "memory");
    }
}

static Map tiled(unsigned* data) {
    Map map{};
    cuuint64_t shape[] = {cols, rows}, strides[] = {4 * cols};
    cuuint32_t box[] = {cols, 1}, step[] = {1, 1};
    driver(cuTensorMapEncodeTiled(&map, CU_TENSOR_MAP_DATA_TYPE_UINT32, 2, data,
                                  shape, strides, box, step, CU_TENSOR_MAP_INTERLEAVE_NONE,
                                  CU_TENSOR_MAP_SWIZZLE_NONE, CU_TENSOR_MAP_L2_PROMOTION_NONE,
                                  CU_TENSOR_MAP_FLOAT_OOB_FILL_NONE));
    return map;
}

static void transfers() {
    unsigned input[words], result[words], *x, *y;
    for (unsigned i = 0; i < words; i++) {
        input[i] = 3 * i + 17;
    }
    CUDA_CHECK(cudaMalloc(&x, sizeof(input)));
    CUDA_CHECK(cudaMalloc(&y, sizeof(result)));
    CUDA_CHECK(cudaMemcpy(x, input, sizeof(input), cudaMemcpyHostToDevice));
    CUDA_CHECK(cudaMemset(y, 0, sizeof(result)));
    permute<<<1, 32>>>(tiled(x), tiled(y));
    CUDA_CHECK(cudaMemcpy(result, y, sizeof(result), cudaMemcpyDeviceToHost));
    const int source[rows] = {5, -1, -1, 1, 2, -1, 7, -1};
    for (unsigned i = 0; i < words; i++) {
        int row = source[i / cols];
        if (result[i] != (row < 0 ? 0 : input[row * cols + i % cols])) {
            std::fprintf(stderr, "Row permutation failed at %u, got %u\n", i, result[i]);
            std::exit(1);
        }
    }
    std::puts("TMA gather4 and scatter4 passed");

    Map map{};
    cuuint64_t shape[] = {cols, 4, 2, 1}, strides[] = {4 * cols, 16 * cols, 32 * cols};
    cuuint32_t step[] = {1, 1, 1, 1};
    int lower[] = {-1, 0}, upper[] = {-1, 0};
    driver(cuTensorMapEncodeIm2col(&map, CU_TENSOR_MAP_DATA_TYPE_UINT32, 4, x, shape,
                                   strides, lower, upper, cols, rows, step,
                                   CU_TENSOR_MAP_INTERLEAVE_NONE, CU_TENSOR_MAP_SWIZZLE_NONE,
                                   CU_TENSOR_MAP_L2_PROMOTION_NONE, CU_TENSOR_MAP_FLOAT_OOB_FILL_NONE));
    patches<<<1, 32>>>(map, y);
    CUDA_CHECK(cudaMemcpy(result, y, sizeof(result), cudaMemcpyDeviceToHost));
    for (unsigned i = 0; i < words; i++) {
        if (result[i] != 2 * input[i]) {
            std::fprintf(stderr, "IM2COL reduction failed at %u, got %u\n", i, result[i]);
            std::exit(1);
        }
    }
    maximum<<<1, cols>>>(tiled(x));
    CUDA_CHECK(cudaMemcpy(result, x, sizeof(result), cudaMemcpyDeviceToHost));
    for (unsigned i = 0; i < words; i++) {
        unsigned expected = input[i];
        if (i < cols && 3 * (cols - i) > expected) {
            expected = 3 * (cols - i);
        }
        if (result[i] != expected) {
            std::fprintf(stderr, "TMA max at %u got %u expected %u\n", i, result[i], expected);
            std::exit(1);
        }
    }
    std::puts("TMA max reduction passed");
    CUDA_CHECK(cudaFree(y));
    CUDA_CHECK(cudaFree(x));
    std::puts("TMA im2col and bulk reduction passed");
}

static void read_file(const char* name, void* out, size_t bytes) {
    FILE* file = std::fopen(name, "rb");
    if (!file || std::fread(out, 1, bytes, file) != bytes || std::fgetc(file) != EOF) {
        std::fprintf(stderr, "Invalid fixture %s\n", name);
        std::exit(1);
    }
    std::fclose(file);
}

static void attention() {
    CUmodule module;
    CUfunction f;
    driver(cuModuleLoad(&module, "attention.cubin"));
    driver(cuModuleGetFunction(&f, module, "attention"));
    unsigned char input[3 * 4096];
    float result[128 * 16], ref[128 * 16];
    read_file("attention.in", input, sizeof(input));
    read_file("attention.ref", ref, sizeof(ref));
    CUdeviceptr x, y;
    driver(cuMemAlloc(&x, sizeof(input)));
    driver(cuMemAlloc(&y, sizeof(result)));
    driver(cuMemcpyHtoD(x, input, sizeof(input)));
    void* args[] = {&y, &x};
    driver(cuLaunchKernel(f, 1, 1, 1, 128, 1, 1, 0, nullptr, args, nullptr));
    driver(cuMemcpyDtoH(result, y, sizeof(result)));
    for (unsigned i = 0; i < 128 * 16; i++) {
        if (!std::isfinite(result[i]) || std::fabs(result[i] - ref[i]) > 1e-5f) {
            std::fprintf(stderr, "Attention failed at %u, got %g expected %g\n", i, result[i], ref[i]);
            std::exit(1);
        }
    }
    driver(cuMemFree(y));
    driver(cuMemFree(x));
    driver(cuModuleUnload(module));
    std::puts("Fused SM100 attention passed");
}

int main() {
    CUDA_CHECK(cudaSetDevice(0));
    transfers();
    attention();
    return 0;
}
