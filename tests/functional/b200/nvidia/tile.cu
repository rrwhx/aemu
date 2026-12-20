#include "check.cuh"
#include <cuda.h>

constexpr unsigned width = 112;
constexpr unsigned height = 64;
constexpr unsigned cols = 128;
constexpr unsigned elements = height * cols;
using Map = CUtensorMap;

__global__ void tiled(const __grid_constant__ Map src, const __grid_constant__ Map dst) {
    __shared__ __align__(128) unsigned data[elements];
    __shared__ __align__(8) unsigned long long ready;
    unsigned barrier = __cvta_generic_to_shared(&ready);
    unsigned tile = __cvta_generic_to_shared(data);
    if (!threadIdx.x) {
        asm volatile("mbarrier.init.shared::cta.b64 [%0], 1;\n"
                     "fence.proxy.async.shared::cta;" ::"r"(barrier) : "memory");
        asm volatile("cp.async.bulk.tensor.2d.shared::cluster.global.tile.mbarrier::complete_tx::bytes"
                     " [%0], [%1, {%2, %3}], [%4];" ::
                         "r"(tile),
                     "l"(&src), "r"(0), "r"(0), "r"(barrier) : "memory");
        asm volatile("mbarrier.arrive.expect_tx.shared::cta.b64 _, [%0], %1;" ::
                         "r"(barrier),
                     "r"((unsigned)sizeof(data)) : "memory");
    }
    __syncthreads();
    asm volatile("{ .reg .pred p; L_wait: mbarrier.try_wait.parity.shared::cta.b64 p,[%0],0;"
                 " @!p bra L_wait; }" ::"r"(barrier) : "memory");
    for (unsigned i = threadIdx.x; i < elements; i += blockDim.x) {
        data[i] += i + 1;
    }
    asm volatile("fence.proxy.async.shared::cta;" ::: "memory");
    __syncthreads();
    if (!threadIdx.x) {
        asm volatile("cp.async.bulk.tensor.2d.global.shared::cta.tile.bulk_group "
                     "[%0, {%1, %2}], [%3];\n"
                     "cp.async.bulk.commit_group;\n"
                     "cp.async.bulk.wait_group.read 0;" ::
                         "l"(&dst),
                     "r"(0), "r"(0), "r"(tile) : "memory");
    }
}

// The ordinary multicast credits each destination independently.
// A paired gather credits CTA 0 for both copies before either CTA reads.
template <bool paired>
__global__ void __cluster_dims__(2, 1, 1)
    multicast(const __grid_constant__ Map src, unsigned* out) {
    constexpr unsigned count = paired ? 4 * cols : elements;
    __shared__ __align__(128) unsigned data[count];
    __shared__ __align__(8) unsigned long long ready;
    unsigned barrier = __cvta_generic_to_shared(&ready);
    unsigned tile = __cvta_generic_to_shared(data);
    bool owner = !paired || !blockIdx.x;
    if (owner && !threadIdx.x) {
        unsigned credit = sizeof(data) * (paired ? 2 : 1);
        asm volatile("mbarrier.init.shared::cta.b64 [%0], 1;\n"
                     "mbarrier.arrive.expect_tx.shared::cta.b64 _, [%0], %1;\n"
                     "fence.proxy.async.shared::cta;" ::"r"(barrier),
                     "r"(credit) : "memory");
    }
    asm volatile("barrier.cluster.arrive.aligned; barrier.cluster.wait.aligned;" ::: "memory");
    if (!threadIdx.x && !blockIdx.x) {
        if constexpr (paired) {
            asm volatile("cp.async.bulk.prefetch.tensor.2d.L2.global.tile::gather4 "
                         "[%1, {%2,%3,%4,%5,%6}];\n"
                         "cp.async.bulk.tensor.2d.shared::cluster.global.tile::gather4"
                         ".mbarrier::complete_tx::bytes.multicast::cluster.cta_group::2 "
                         "[%0], [%1, {%2,%3,%4,%5,%6}], [%7], %8;" ::
                             "r"(tile),
                         "l"(&src), "r"(0), "r"(17), "r"(0), "r"(height - 1),
                         "r"(height), "r"(barrier), "h"((unsigned short)3) : "memory");
        } else {
            asm volatile("cp.async.bulk.tensor.2d.shared::cluster.global.tile"
                         ".mbarrier::complete_tx::bytes.multicast::cluster "
                         "[%0], [%1, {%2, %3}], [%4], %5;" ::
                             "r"(tile),
                         "l"(&src), "r"(0), "r"(0), "r"(barrier),
                         "h"((unsigned short)3) : "memory");
        }
    }
    if (owner) {
        asm volatile("{ .reg .pred p; L_wait: mbarrier.try_wait.parity.shared::cta.b64 p,[%0],0;"
                     " @!p bra L_wait; }" ::"r"(barrier) : "memory");
    }
    asm volatile("barrier.cluster.arrive.aligned; barrier.cluster.wait.aligned;" ::: "memory");
    for (unsigned i = threadIdx.x; i < count; i += blockDim.x) {
        out[blockIdx.x * count + i] = data[i] + blockIdx.x;
    }
}

// Multicast one linear range. Each CTA writes to its own output
// range and preserves a different subset of the original bytes.
__global__ void __cluster_dims__(2, 1, 1) masked(const unsigned* src, unsigned* dst) {
    __shared__ __align__(16) unsigned tile[128];
    __shared__ __align__(8) unsigned long long barrier;
    unsigned address = __cvta_generic_to_shared(tile);
    unsigned bar = __cvta_generic_to_shared(&barrier);
    asm volatile("mbarrier.init.shared::cta.b64 [%0], 1;\n"
                 "mbarrier.arrive.expect_tx.shared::cta.b64 _, [%0], 512;\n"
                 "fence.proxy.async.shared::cta;" ::"r"(bar) : "memory");
    asm volatile("barrier.cluster.arrive.aligned; barrier.cluster.wait.aligned;" ::: "memory");
    if (!blockIdx.x) {
        asm volatile("cp.async.bulk.prefetch.L2.global [%0], 512;\n"
                     "cp.async.bulk.shared::cluster.global.mbarrier::complete_tx::bytes.multicast::cluster"
                     " [%1], [%0], 512, [%2], %3;" ::
                         "l"(src),
                     "r"(address), "r"(bar), "h"((unsigned short)3) : "memory");
    }
    asm volatile("{ .reg .pred p; L_wait: mbarrier.try_wait.parity.shared::cta.b64 p,[%0],0;"
                 " @!p bra L_wait; }" ::"r"(bar) : "memory");
    unsigned short mask = blockIdx.x ? 0xa6e4 : 0x591b;
    asm volatile("cp.async.bulk.global.shared::cta.bulk_group.cp_mask [%0], [%1], 512, %2;\n"
                 "cp.async.bulk.commit_group; cp.async.bulk.wait_group 0;" ::
                     "l"(dst + 128 * blockIdx.x),
                 "r"(address), "h"(mask) : "memory");
    asm volatile("barrier.cluster.arrive.aligned; barrier.cluster.wait.aligned;" ::: "memory");
}

// Each CTA sends two ranges to its neighbor. They contribute to
// the same transaction count and span more than one scheduling slice.
__global__ void __cluster_dims__(2, 1, 1) exchange(unsigned* out) {
    __shared__ __align__(16) unsigned src[128], dst[256];
    __shared__ __align__(8) unsigned long long barrier;
    unsigned i = threadIdx.x;
    unsigned bar = __cvta_generic_to_shared(&barrier);
    src[i] = 1000 * blockIdx.x + i;
    dst[i + 128] = i + 1;
    if (!i) {
        asm volatile("mbarrier.init.shared::cta.b64 [%0], 1;\n"
                     "mbarrier.arrive.expect_tx.shared::cta.b64 _, [%0], 1024;" ::"r"(bar) : "memory");
    }
    asm volatile("fence.proxy.async.shared::cta; barrier.cluster.arrive.aligned;"
                 " barrier.cluster.wait.aligned;" ::: "memory");
    if (!i) {
        unsigned target, remote;
        asm volatile("mapa.shared::cluster.u32 %0, %2, %4;\n"
                     "mapa.shared::cluster.u32 %1, %3, %4;"
                     : "=r"(target), "=r"(remote)
                     : "r"((unsigned)__cvta_generic_to_shared(dst)), "r"(bar), "r"(blockIdx.x ^ 1));
        asm volatile("cp.async.bulk.shared::cluster.shared::cta.mbarrier::complete_tx::bytes"
                     " [%0], [%2], 512, [%3];\n"
                     "cp.reduce.async.bulk.shared::cluster.shared::cta.mbarrier::complete_tx::bytes.add.u32"
                     " [%1], [%2], 512, [%3];" ::"r"(target),
                     "r"(target + 512),
                     "r"((unsigned)__cvta_generic_to_shared(src)), "r"(remote) : "memory");
    }
    asm volatile("{ .reg .pred p; L_wait: mbarrier.try_wait.parity.shared::cta.b64 p,[%0],0;"
                 " @!p bra L_wait; }" ::"r"(bar) : "memory");
    out[blockIdx.x * 256 + i] = dst[i];
    out[blockIdx.x * 256 + 128 + i] = dst[i + 128];
    asm volatile("barrier.cluster.arrive.aligned; barrier.cluster.wait.aligned;" ::: "memory");
}

// Two 3D transfers share a transaction barrier. The box starts one
// pixel into the second batch and covers only half of each channel plane.
constexpr unsigned pixels = 64, channels = 16, box = pixels / 2 * channels;
__global__ void interleaved(const __grid_constant__ Map map16,
                            const __grid_constant__ Map map32, unsigned* out) {
    __shared__ __align__(128) unsigned data[2 * box];
    __shared__ __align__(8) unsigned long long ready;
    unsigned bar = __cvta_generic_to_shared(&ready);
    unsigned tile = __cvta_generic_to_shared(data);
    if (threadIdx.x == 0) {
        asm volatile("mbarrier.init.shared::cta.b64 [%0], 1;\n"
                     "mbarrier.arrive.expect_tx.shared::cta.b64 _, [%0], %1;\n"
                     "fence.proxy.async.shared::cta;" ::
                         "r"(bar),
                     "r"((unsigned)sizeof(data)) : "memory");
        asm volatile("cp.async.bulk.tensor.3d.shared::cluster.global.tile.mbarrier::complete_tx::bytes"
                     " [%0], [%1, {%2, %3, %3}], [%4];\n"
                     "cp.async.bulk.tensor.3d.shared::cluster.global.tile.mbarrier::complete_tx::bytes"
                     " [%5], [%6, {%2, %3, %3}], [%4];" ::
                         "r"(tile),
                     "l"(&map16), "r"(0), "r"(1), "r"(bar),
                     "r"(tile + box * (unsigned)sizeof(unsigned)), "l"(&map32) : "memory");
    }
    __syncthreads();
    asm volatile("{ .reg .pred p; L_wait: mbarrier.try_wait.parity.shared::cta.b64 p,[%0],0;"
                 " @!p bra L_wait; }" ::"r"(bar) : "memory");
    for (unsigned i = threadIdx.x; i < 2 * box; i += blockDim.x) {
        out[i] = data[i];
    }
}

static Map encode_interleaved(unsigned* ptr, bool wide) {
    Map m{};
    cuuint64_t dims[] = {channels, pixels, 2};
    cuuint64_t strides[] = {pixels * (wide ? 32u : 16u), pixels * channels * 4};
    cuuint32_t shape[] = {channels, pixels / 2, 1}, step[] = {1, 1, 1};
    CUresult rc = cuTensorMapEncodeTiled(&m, CU_TENSOR_MAP_DATA_TYPE_UINT32, 3,
                                         ptr, dims, strides, shape, step,
                                         wide ? CU_TENSOR_MAP_INTERLEAVE_32B : CU_TENSOR_MAP_INTERLEAVE_16B,
                                         wide ? CU_TENSOR_MAP_SWIZZLE_32B : CU_TENSOR_MAP_SWIZZLE_NONE,
                                         CU_TENSOR_MAP_L2_PROMOTION_NONE, CU_TENSOR_MAP_FLOAT_OOB_FILL_NONE);
    if (rc != CUDA_SUCCESS) {
        std::fprintf(stderr, "Interleaved tensor map failed: %d\n", rc);
        std::exit(1);
    }
    return m;
}

// Read the second 16-byte group of channels. A +1 filter offset moves
// the last of four pixels beyond the image. Only that pixel is OOB.
__global__ void image_tile(const __grid_constant__ Map src, unsigned* out, unsigned one) {
    __shared__ __align__(128) unsigned data[16];
    __shared__ __align__(8) unsigned long long ready;
    unsigned bar = __cvta_generic_to_shared(&ready);
    unsigned tile = __cvta_generic_to_shared(data);
    if (!threadIdx.x) {
        asm volatile("mbarrier.init.shared::cta.b64 [%0],1;\n"
                     "mbarrier.arrive.expect_tx.shared::cta.b64 _,[%0],64;\n"
                     "fence.proxy.async.shared::cta;" ::"r"(bar) : "memory");
        asm volatile("cp.async.bulk.prefetch.tensor.3d.L2.global.im2col "
                     "[%1,{%2,%3,%4}],{%6};\n"
                     "cp.async.bulk.tensor.3d.shared::cluster.global.im2col"
                     ".mbarrier::complete_tx::bytes [%0],[%1,{%2,%3,%4}],[%5],{%6};" ::"r"(tile),
                     "l"(&src), "r"(8), "r"(-1), "r"(0), "r"(bar),
                     "h"((unsigned short)1) : "memory");
    }
    __syncthreads();
    asm volatile("{ .reg .pred p; L_wait: mbarrier.try_wait.parity.shared::cta.b64 p,[%0],0;"
                 " @!p bra L_wait; }" ::"r"(bar) : "memory");
    unsigned i = threadIdx.x;
    if (i < 16) {
        unsigned x = data[i], y;
        asm("fma.rn.oob.f16x2 %0,%1,%2,%2;" : "=r"(y) : "r"(x), "r"(one));
        out[i] = x;
        out[16 + i] = y;
    }
}

static bool check_image_tile(unsigned* src, unsigned* dst) {
    cuuint64_t dims[] = {16, 3, 1}, strides[] = {48, 96};
    cuuint32_t steps[] = {1, 1, 1};
    int lower = -1, upper = 0;
    Map map{};
    CUresult rc = cuTensorMapEncodeIm2col(&map, CU_TENSOR_MAP_DATA_TYPE_FLOAT16, 3, src,
                                          dims, strides, &lower, &upper, 8, 4, steps, CU_TENSOR_MAP_INTERLEAVE_16B,
                                          CU_TENSOR_MAP_SWIZZLE_NONE, CU_TENSOR_MAP_L2_PROMOTION_NONE,
                                          CU_TENSOR_MAP_FLOAT_OOB_FILL_NAN_REQUEST_ZERO_FMA);
    if (rc != CUDA_SUCCESS) {
        std::fprintf(stderr, "Interleaved IM2COL tensor map failed: %d\n", rc);
        return false;
    }
    image_tile<<<1, 32>>>(map, dst, 0x3c003c00);
    CUDA_CHECK(cudaDeviceSynchronize());
    for (unsigned i = 0; i < 16; ++i) {
        unsigned value = i < 12 ? src[12 + i] : 0x7eff7effu;
        unsigned result = i < 12 ? 0x3c003c00u : 0;
        if (dst[i] != value || dst[16 + i] != result) {
            std::fprintf(stderr, "IM2COL mismatch at %u: %#x %#x, expected %#x %#x\n",
                         i, dst[i], dst[16 + i], value, result);
            return false;
        }
    }
    std::puts("Interleaved IM2COL and OOB FMA passed");
    return true;
}

// Both maps describe twelve pixels. W128 always takes four groups of
// 32 instead. A two-pixel halo follows each group in the source.
template <bool fixed>
__global__ void wide_tile(const __grid_constant__ Map map, unsigned* out) {
    constexpr unsigned count = (fixed ? 136 : 14) * 16;
    __shared__ __align__(512) unsigned data[count];
    __shared__ __align__(8) unsigned long long ready;
    unsigned bar = __cvta_generic_to_shared(&ready);
    unsigned tile = __cvta_generic_to_shared(data);
    if (!threadIdx.x) {
        asm volatile("mbarrier.init.shared::cta.b64 [%0], 1;\n"
                     "mbarrier.arrive.expect_tx.shared::cta.b64 _, [%0], %1;\n"
                     "fence.proxy.async.shared::cta;" ::
                         "r"(bar),
                     "r"((unsigned)sizeof(data)) : "memory");
        if constexpr (fixed) {
            asm volatile("cp.async.bulk.tensor.4d.shared::cluster.global.im2col::w::128"
                         ".mbarrier::complete_tx::bytes [%0],[%1,{%2,%3,%4,%2}],[%5],{%6,%7};" ::"r"(tile),
                         "l"(&map), "r"(0), "r"(-3), "r"(1), "r"(bar),
                         "h"((unsigned short)2), "h"((unsigned short)1) : "memory");
        } else {
            asm volatile("cp.async.bulk.tensor.4d.shared::cluster.global.im2col::w"
                         ".mbarrier::complete_tx::bytes [%0],[%1,{%2,%3,%4,%2}],[%5],{%6,%7};" ::"r"(tile),
                         "l"(&map), "r"(0), "r"(-3), "r"(1), "r"(bar),
                         "h"((unsigned short)2), "h"((unsigned short)1) : "memory");
        }
    }
    __syncthreads();
    asm volatile("{ .reg .pred p; L_wait: mbarrier.try_wait.parity.shared::cta.b64 p,[%0],0;"
                 " @!p bra L_wait; }" ::"r"(bar) : "memory");
    for (unsigned i = threadIdx.x; i < count; i += blockDim.x) {
        out[i] = data[i ^ ((i / 32 % 4) * 4)];
    }
}

template <bool fixed>
static bool check_wide(unsigned* src, unsigned* dst) {
    cuuint64_t dims[] = {16, 9, 2, 28}, strides[] = {64, 576, 1152};
    cuuint32_t steps[] = {1, 2, 1, 1};
    Map map{};
    auto mode = fixed ? CU_TENSOR_MAP_IM2COL_WIDE_MODE_W128 : CU_TENSOR_MAP_IM2COL_WIDE_MODE_W;
    CUresult rc = cuTensorMapEncodeIm2colWide(&map, CU_TENSOR_MAP_DATA_TYPE_UINT32, 4, src,
                                              dims, strides, -1, 0, 16, 12, steps, CU_TENSOR_MAP_INTERLEAVE_NONE, mode,
                                              CU_TENSOR_MAP_SWIZZLE_64B, CU_TENSOR_MAP_L2_PROMOTION_NONE, CU_TENSOR_MAP_FLOAT_OOB_FILL_NONE);
    if (rc != CUDA_SUCCESS) {
        std::fprintf(stderr, "Wide IM2COL tensor map failed: %d\n", rc);
        return false;
    }
    wide_tile<fixed><<<1, 128>>>(map, dst);
    CUDA_CHECK(cudaDeviceSynchronize());
    // Start with a left-padding pixel, then take W=0,2,4,6,8 of H=1
    // from each image. PTX 8.7 figure 19 puts the halo after the main tile.
    const unsigned tail[] = {32, 64, 96, 128, 33, 65, 97, 129};
    for (unsigned i = 0; i < (fixed ? 136 : 14) * 16; ++i) {
        unsigned pixel = i / 16;
        if (pixel >= 128) {
            pixel = tail[pixel - 128];
        }
        unsigned expected = 0;
        if (pixel) {
            unsigned j = pixel - 1;
            unsigned offset = (j / 5 * 18 + 9 + 2 * (j % 5)) * 16 + i % 16;
            expected = 3 * offset + 17;
        }
        if (dst[i] != expected) {
            std::fprintf(stderr, "Wide IM2COL at %u got %u expected %u\n", i, dst[i], expected);
            return false;
        }
    }
    return true;
}

static Map encode(unsigned* ptr, unsigned pitch, unsigned rows = height) {
    Map m{};
    cuuint64_t dims[] = {pitch, height}, stride[] = {pitch * sizeof(unsigned)};
    cuuint32_t box[] = {cols, rows}, step[] = {1, 1};
    CUresult rc = cuTensorMapEncodeTiled(&m, CU_TENSOR_MAP_DATA_TYPE_UINT32, 2, ptr,
                                         dims, stride, box, step, CU_TENSOR_MAP_INTERLEAVE_NONE,
                                         CU_TENSOR_MAP_SWIZZLE_NONE, CU_TENSOR_MAP_L2_PROMOTION_NONE,
                                         CU_TENSOR_MAP_FLOAT_OOB_FILL_NONE);
    if (rc != CUDA_SUCCESS) {
        std::fprintf(stderr, "cuTensorMapEncodeTiled failed: %d\n", rc);
        std::exit(1);
    }
    return m;
}

int main() {
    unsigned *src, *dst;
    CUDA_CHECK(cudaMallocManaged(&src, elements * sizeof(unsigned)));
    CUDA_CHECK(cudaMallocManaged(&dst, 2 * elements * sizeof(unsigned)));
    for (unsigned i = 0; i < elements; ++i) {
        src[i] = 3 * i + 17;
        dst[i] = ~0u;
    }
    tiled<<<1, 128>>>(encode(src, width), encode(dst, cols));
    CUDA_CHECK(cudaDeviceSynchronize());
    for (unsigned i = 0; i < elements; ++i) {
        unsigned j = i / cols * width + i % cols;
        unsigned expected = i + 1 + (i % cols < width ? 3 * j + 17 : 0);
        if (dst[i] != expected) {
            std::fprintf(stderr, "TMA word %u: got %u expected %u\n", i, dst[i], expected);
            return 1;
        }
    }
    std::puts("Managed TMA load and store passed");

    multicast<false><<<2, 128>>>(encode(src, width), dst);
    CUDA_CHECK(cudaDeviceSynchronize());
    for (unsigned i = 0; i < 2 * elements; ++i) {
        unsigned j = (i % elements) / cols * width + i % cols;
        unsigned expected = i / elements + (i % cols < width ? 3 * j + 17 : 0);
        if (dst[i] != expected) {
            std::fprintf(stderr, "Multicast word %u: got %u expected %u\n", i, dst[i], expected);
            return 1;
        }
    }
    std::puts("Two-CTA multicast passed");

    multicast<true><<<2, 128>>>(encode(src, width, 1), dst);
    CUDA_CHECK(cudaDeviceSynchronize());
    const unsigned rows[] = {17, 0, height - 1, height};
    for (unsigned i = 0; i < 8 * cols; ++i) {
        unsigned row = rows[i / cols % 4], col = i % cols;
        unsigned value = row < height && col < width ? 3 * (row * width + col) + 17 : 0;
        if (dst[i] != value + i / (4 * cols)) {
            std::fprintf(stderr, "Paired gather mismatch at %u\n", i);
            return 1;
        }
    }
    std::puts("Paired gather4 multicast passed");
    exchange<<<2, 128>>>(dst);
    CUDA_CHECK(cudaDeviceSynchronize());
    for (unsigned i = 0; i < 512; ++i) {
        unsigned expected = 1000 * (1 - i / 256) + i % 128;
        if (i & 128) {
            expected += i % 128 + 1;
        }
        if (dst[i] != expected) {
            std::fprintf(stderr, "Cluster exchange %u got %u expected %u\n", i, dst[i], expected);
            return 1;
        }
    }
    std::puts("Cluster exchange passed");
    CUDA_CHECK(cudaMemset(dst, 0xa5, 1024));
    masked<<<2, 1>>>(src, dst);
    CUDA_CHECK(cudaDeviceSynchronize());
    auto* input = reinterpret_cast<const unsigned char*>(src);
    auto* output = reinterpret_cast<const unsigned char*>(dst);
    for (unsigned i = 0; i < 1024; ++i) {
        unsigned mask = i < 512 ? 0x591b : 0xa6e4;
        unsigned expected = mask & (1u << (i % 16)) ? input[i % 512] : 0xa5;
        if (output[i] != expected) {
            std::fprintf(stderr, "Masked byte %u got %u expected %u\n", i, output[i], expected);
            return 1;
        }
    }
    std::puts("Linear multicast and masked store passed");
    interleaved<<<1, 128>>>(encode_interleaved(src, false), encode_interleaved(src, true), dst);
    CUDA_CHECK(cudaDeviceSynchronize());
    for (unsigned i = 0; i < 2 * box; i++) {
        unsigned slice = i < box ? 4 : 8;
        unsigned j = i % box;
        unsigned plane = j / (slice * (pixels / 2));
        unsigned source = pixels * channels + plane * slice * pixels + slice + j % (slice * (pixels / 2));
        unsigned output = i < box ? i : i ^ ((i & 32) >> 3);
        if (dst[output] != 3 * source + 17) {
            std::fprintf(stderr, "Interleaved TMA %u: got %u expected %u\n",
                         output, dst[output], 3 * source + 17);
            return 1;
        }
    }
    std::puts("Interleaved TMA pair passed");
    if (!check_image_tile(src, dst) || !check_wide<false>(src, dst) || !check_wide<true>(src, dst)) {
        return 1;
    }
    std::puts("Wide IM2COL W and W128 passed");
    CUDA_CHECK(cudaFree(dst));
    CUDA_CHECK(cudaFree(src));
    return 0;
}
