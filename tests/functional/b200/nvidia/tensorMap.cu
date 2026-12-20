// Check tensor map loads, stores and reductions independently of GEMM.
#include "check.cuh"
#include <cuda.h>
#include <cstdint>
#include <initializer_list>

using Map = CUtensorMap;
constexpr int pitch = 256, rows = 2, extent = 128;

__global__ void load_tile(const __grid_constant__ Map map, unsigned payload, uint8_t* out) {
    __shared__ __align__(128) uint8_t tile[rows * extent];
    __shared__ __align__(8) unsigned long long ready;
    unsigned bar = __cvta_generic_to_shared(&ready);
    if (!threadIdx.x) {
        asm volatile("mbarrier.init.shared::cta.b64 [%0],1;\n"
                     "mbarrier.arrive.expect_tx.shared::cta.b64 _,[%0],%1;\n"
                     "fence.proxy.async.shared::cta;\n"
                     "cp.async.bulk.tensor.2d.shared::cluster.global.mbarrier::complete_tx::bytes "
                     "[%2],[%3,{%4,%5}],[%0];" ::"r"(bar),
                     "r"(payload), "r"((unsigned)__cvta_generic_to_shared(tile)),
                     "l"(&map), "r"(extent), "r"(0) : "memory");
    }
    __syncthreads();
    asm volatile("{.reg .pred p; wait_tile: mbarrier.try_wait.parity.shared::cta.b64 p,[%0],0;"
                 " @!p bra wait_tile; }" ::"r"(bar) : "memory");
    out[threadIdx.x] = tile[threadIdx.x];
}

__global__ void store_fp6(const __grid_constant__ Map map) {
    __shared__ __align__(128) uint8_t tile[rows * extent];
    tile[threadIdx.x] = 17 * threadIdx.x + 7;
    asm volatile("fence.proxy.async.shared::cta;" ::: "memory");
    __syncthreads();
    if (!threadIdx.x) {
        asm volatile("cp.async.bulk.tensor.2d.global.shared::cta.bulk_group [%0,{%1,%2}],[%3];"
                     " cp.async.bulk.commit_group; cp.async.bulk.wait_group.read 0;" ::"l"(&map),
                     "r"(extent), "r"(0),
                     "r"((unsigned)__cvta_generic_to_shared(tile)) : "memory");
    }
}

// The input tile straddles the end of the map. Store all 32 words
// (including the zero-filled tail) and reduce just the in-bounds prefix.
__global__ void copy_reduce(const __grid_constant__ Map map) {
    __shared__ __align__(128) unsigned tile[32];
    __shared__ __align__(8) unsigned long long ready;
    unsigned bar = __cvta_generic_to_shared(&ready);
    unsigned data = __cvta_generic_to_shared(tile);
    unsigned long long policy;
    asm volatile("createpolicy.fractional.L2::evict_last.b64 %0, 1.0;" : "=l"(policy));
    asm volatile("cp.async.bulk.prefetch.tensor.1d.L2.global.L2::cache_hint [%0,{%1}],%2;" ::"l"(&map), "r"(80), "l"(policy));
    asm volatile("mbarrier.init.shared::cta.b64 [%0],1;\n"
                 "mbarrier.arrive.expect_tx.shared::cta.b64 _,[%0],128;\n"
                 "fence.proxy.async.shared::cta;\n"
                 "cp.async.bulk.tensor.1d.shared::cta.global.mbarrier::complete_tx::bytes "
                 "[%1],[%2,{%3}],[%0];" ::"r"(bar),
                 "r"(data), "l"(&map), "r"(80) : "memory");
    asm volatile("{.reg .pred p; wait_load: mbarrier.try_wait.parity.shared::cta.b64 p,[%0],0;"
                 " @!p bra wait_load; }" ::"r"(bar) : "memory");
    asm volatile("cp.async.bulk.tensor.1d.global.shared::cta.bulk_group.L2::cache_hint "
                 "[%0,{%1}],[%2],%4;\n"
                 "cp.reduce.async.bulk.tensor.1d.global.shared::cta.add.bulk_group.L2::cache_hint "
                 "[%0,{%3}],[%2],%4;\n"
                 "cp.async.bulk.commit_group; cp.async.bulk.wait_group.read 0;" ::"l"(&map),
                 "r"(8), "r"(data), "r"(84), "l"(policy) : "memory");
}

static bool check_vector() {
    constexpr unsigned size = 100;
    unsigned host[128], *device;
    for (unsigned i = 0; i < 128; ++i) {
        host[i] = i + 1;
    }
    CUDA_CHECK(cudaMalloc(&device, sizeof(host)));
    CUDA_CHECK(cudaMemcpy(device, host, sizeof(host), cudaMemcpyHostToDevice));
    cuuint64_t length = size, stride = size * sizeof(unsigned);
    cuuint32_t box = 32, step = 1;
    Map map{};
    if (cuTensorMapEncodeTiled(&map, CU_TENSOR_MAP_DATA_TYPE_UINT32, 1, device, &length, &stride,
                               &box, &step, CU_TENSOR_MAP_INTERLEAVE_NONE, CU_TENSOR_MAP_SWIZZLE_NONE,
                               CU_TENSOR_MAP_L2_PROMOTION_NONE, CU_TENSOR_MAP_FLOAT_OOB_FILL_NONE)) {
        std::fprintf(stderr, "Cannot encode 1D tensor map\n");
        return false;
    }
    copy_reduce<<<1, 1>>>(map);
    CUDA_CHECK(cudaGetLastError());
    CUDA_CHECK(cudaMemcpy(host, device, sizeof(host), cudaMemcpyDeviceToHost));
    CUDA_CHECK(cudaFree(device));
    for (unsigned i = 0; i < 128; ++i) {
        unsigned expected = i + 1;
        if (i >= 8 && i < 40) {
            expected = i < 28 ? 81 + i - 8 : 0;
        } else if (i >= 84 && i < size) {
            expected += 81 + i - 84;
        }
        if (host[i] != expected) {
            std::fprintf(stderr, "1D TMA at %u got %u expected %u\n", i, host[i], expected);
            return false;
        }
    }
    std::puts("1D TMA boundaries and reduction passed");
    return true;
}

int main() {
    uint8_t data[rows * pitch], check[rows * pitch], *src, *dst;
    for (unsigned i = 0; i < sizeof(data); i++) {
        data[i] = 37 * i + i / pitch + 1;
    }
    CUDA_CHECK(cudaMalloc(&src, sizeof(data)));
    CUDA_CHECK(cudaMalloc(&dst, rows * extent));
    CUDA_CHECK(cudaMemcpy(src, data, sizeof(data), cudaMemcpyHostToDevice));
    cuuint64_t shape[] = {2 * extent, rows}, stride[] = {pitch};
    cuuint32_t box[] = {extent, rows}, step[] = {1, 1};
    Map map{};
    for (unsigned bits : {4u, 6u}) {
        auto type = bits == 4 ? CU_TENSOR_MAP_DATA_TYPE_16U4_ALIGN16B : CU_TENSOR_MAP_DATA_TYPE_16U6_ALIGN16B;
        if (cuTensorMapEncodeTiled(&map, type, 2, dst, shape, stride, box, step,
                                   CU_TENSOR_MAP_INTERLEAVE_NONE, CU_TENSOR_MAP_SWIZZLE_NONE,
                                   CU_TENSOR_MAP_L2_PROMOTION_NONE, CU_TENSOR_MAP_FLOAT_OOB_FILL_NONE) ||
            cuTensorMapReplaceAddress(&map, src)) {
            std::fprintf(stderr, "Cannot encode or rebind FP%u tensor map\n", bits);
            return 1;
        }
        unsigned bytes = bits * 2;
        load_tile<<<1, rows * extent>>>(map, rows * 8 * bytes, dst);
        CUDA_CHECK(cudaMemcpy(check, dst, rows * extent, cudaMemcpyDeviceToHost));
        for (unsigned r = 0; r < rows; r++) {
            for (unsigned j = 0; j < 8; j++) {
                // Padding after each 16-element payload is unspecified.
                if (std::memcmp(check + r * extent + j * 16, data + r * pitch + (8 + j) * bytes, bytes)) {
                    std::fprintf(stderr, "FP%u load mismatch at row %u group %u\n", bits, r, j);
                    return 1;
                }
            }
        }
    }
    store_fp6<<<1, rows * extent>>>(map);
    CUDA_CHECK(cudaMemcpy(check, src, sizeof(check), cudaMemcpyDeviceToHost));
    for (unsigned r = 0; r < rows; r++) {
        for (unsigned j = 0; j < extent; j++) {
            unsigned value = (17 * (r * extent + j) + 7) & 63;
            for (unsigned k = 0; k < 6; k++) {
                unsigned bit = (extent + j) * 6 + k;
                auto& byte = data[r * pitch + bit / 8];
                byte = (byte & ~(1u << (bit % 8))) | (((value >> k) & 1) << (bit % 8));
            }
        }
    }
    if (std::memcmp(data, check, sizeof(check))) {
        std::fprintf(stderr, "FP6 store changed an unexpected bit\n");
        return 1;
    }
    CUDA_CHECK(cudaFree(src));
    CUDA_CHECK(cudaFree(dst));
    std::puts("Packed tensor maps passed");
    return check_vector() ? 0 : 1;
}
