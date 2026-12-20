// Small CUB collectives and CuTe/CUTLASS memory operations on one GPU.
#include "computeCheck.cuh"
#include <cub/block/block_histogram.cuh>
#include <cub/block/block_radix_sort.cuh>
#include <cub/block/block_scan.cuh>
#include <cub/warp/warp_reduce.cuh>
#include <cub/warp/warp_scan.cuh>
#include <cute/arch/copy.hpp>
#include <cutlass/arch/memory.h>
#include <numeric>

constexpr int lanes = 32, count = 4 * lanes, segment = 5;
constexpr unsigned threshold = 14;

enum class Sum { Warp,
                 Prefix,
                 Heads,
                 Tails };

template <Sum mode>
__global__ void sums(const unsigned* src, unsigned* dst) {
    using Reduce = cub::WarpReduce<unsigned>;
    using Scan = cub::WarpScan<unsigned>;
    __shared__ typename Reduce::TempStorage reduce;
    __shared__ typename Scan::TempStorage scan;
    unsigned i = threadIdx.x, x = src[i], result;
    bool head = i % segment == 0;
    bool tail = i % segment == segment - 1 || i == lanes - 1;
    if constexpr (mode == Sum::Prefix) {
        Scan(scan).InclusiveSum(x, result);
    } else if constexpr (mode == Sum::Warp) {
        result = Reduce(reduce).Sum(x);
        if (i) {
            return;
        }
    } else {
        result = mode == Sum::Heads ? Reduce(reduce).HeadSegmentedSum(x, head)
                                    : Reduce(reduce).TailSegmentedSum(x, tail);
        if (!head) {
            return;
        }
    }
    dst[i] = result;
}

__global__ void compact(const unsigned* src, unsigned* dst) {
    using Scan = cub::BlockScan<unsigned, count, cub::BLOCK_SCAN_WARP_SCANS>;
    __shared__ typename Scan::TempStorage temp;
    unsigned x = src[threadIdx.x], rank;
    Scan(temp).ExclusiveSum(x > threshold, rank);
    if (x > threshold) {
        dst[rank] = x;
    }
}

__global__ void histogram(const unsigned* src, unsigned* dst) {
    using Histogram = cub::BlockHistogram<unsigned, count, 1, lanes, cub::BLOCK_HISTO_ATOMIC>;
    __shared__ typename Histogram::TempStorage temp;
    __shared__ unsigned bins[lanes];
    unsigned item[] = {src[threadIdx.x]};
    Histogram(temp).Histogram(item, bins);
    __syncthreads();
    if (threadIdx.x < lanes) {
        dst[threadIdx.x] = bins[threadIdx.x];
    }
}

__global__ void radix(const unsigned* src, unsigned* dst) {
    using Sort = cub::BlockRadixSort<unsigned, lanes, 4>;
    __shared__ typename Sort::TempStorage temp;
    unsigned items[4];
    for (int i = 0; i < 4; ++i) {
        items[i] = src[threadIdx.x * 4 + i];
    }
    Sort(temp).Sort(items);
    for (int i = 0; i < 4; ++i) {
        dst[threadIdx.x * 4 + i] = items[i];
    }
}

__global__ void argsort(const unsigned* src, unsigned* dst) {
    using Sort = cub::BlockRadixSort<unsigned, count / 2, 2, unsigned>;
    __shared__ typename Sort::TempStorage temp;
    unsigned i = 2 * threadIdx.x;
    unsigned keys[] = {src[i], src[i + 1]}, ids[] = {i, i + 1};
    Sort(temp).SortDescendingBlockedToStriped(keys, ids, 0, 5);
    dst[threadIdx.x] = ids[0];
    dst[threadIdx.x + count / 2] = ids[1];
}

__global__ void prefetch(const unsigned* src, unsigned* dst) {
    cute::prefetch(src + threadIdx.x);
    dst[threadIdx.x] = src[threadIdx.x];
}

template <cutlass::arch::CacheOperation::Kind policy>
__global__ void copy_words(const unsigned* src, unsigned* dst) {
    uint4 x{};
    cutlass::arch::global_load<uint4, sizeof(x), policy>(x, src + 4 * threadIdx.x, true);
    reinterpret_cast<uint4*>(dst)[threadIdx.x] = x;
}

int main() {
    DeviceArray<unsigned> src(count), dst(count);
    for (unsigned i = 0; i < count; ++i) {
        src.host[i] = (i * 13 + 3) % 23 + 1;
    }
    src.upload();
    auto run = [&](const char* name, auto kernel, const std::vector<unsigned>& expected,
                   int threads = lanes) {
        dst.poison();
        kernel<<<1, threads>>>(src.ptr, dst.ptr);
        CUDA_CHECK(cudaGetLastError());
        dst.download();
        for (int i = 0; i < count; ++i) {
            if (dst.host[i] != expected[i]) {
                std::fprintf(stderr, "%s at %d got %u expected %u\n",
                             name, i, dst.host[i], expected[i]);
                std::exit(1);
            }
        }
    };
    auto begin = src.host.begin();
    std::vector<unsigned> expected(count, ~0u);
    expected[0] = std::accumulate(begin, begin + lanes, 0u);
    run("warp sum", sums<Sum::Warp>, expected);
    for (int i = 0; i < lanes; i += segment) {
        expected[i] = std::accumulate(begin + i, begin + std::min(i + segment, lanes), 0u);
    }
    run("head flags", sums<Sum::Heads>, expected);
    run("tail flags", sums<Sum::Tails>, expected);
    std::partial_sum(begin, begin + lanes, expected.begin());
    run("prefix sum", sums<Sum::Prefix>, expected);
    std::copy_n(begin, lanes, expected.begin());
    run("prefetch", prefetch, expected);
    run("normal load", copy_words<cutlass::arch::CacheOperation::Always>, src.host);
    run("last use", copy_words<cutlass::arch::CacheOperation::LastUse>, src.host);

    std::fill_n(expected.begin(), lanes, 0u);
    for (unsigned x : src.host) {
        ++expected[x];
    }
    run("atomic histogram", histogram, expected, count);
    std::fill(expected.begin(), expected.end(), ~0u);
    std::copy_if(begin, src.host.end(), expected.begin(), [](unsigned x) { return x > threshold; });
    run("block compaction", compact, expected, count);

    expected = src.host;
    std::sort(expected.begin(), expected.end());
    run("radix sort", radix, expected);
    std::iota(expected.begin(), expected.end(), 0u);
    std::stable_sort(expected.begin(), expected.end(), [&](unsigned a, unsigned b) {
        return src.host[a] > src.host[b];
    });
    run("stable argsort", argsort, expected, count / 2);
    std::puts("CUB and CUTLASS primitives passed");
}
