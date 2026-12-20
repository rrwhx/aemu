/* Exercise the guest UVM driver. Touch one word per 4 KiB of the
 * allocation, independent of the Linux page size. */
#include "driverCheck.cuh"
#include <algorithm>
#include <unistd.h>
#include <vector>

constexpr unsigned page = 4096, stride = page / sizeof(unsigned);
constexpr unsigned batch = (32u << 20) / page;

__global__ void update_pages(unsigned* words, unsigned count, unsigned pass) {
    unsigned i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < count) {
        words[i * stride] += pass;
    }
}

static void map_remote(unsigned* data, size_t bytes) {
    cudaMemLocation location{cudaMemLocationTypeDevice, 0};
#if CUDART_VERSION >= 13000
    CUDA_CHECK(cudaMemAdvise(data, bytes, cudaMemAdviseSetAccessedBy, location));
#else
    CUDA_CHECK(cudaMemAdvise_v2(data, bytes, cudaMemAdviseSetAccessedBy, location));
#endif
}

/* CUDA 13.5 exposes actual location separately from prefetch hints.
 * Query every CPU page in the small test and sample the pressure test. */
static void residency(unsigned* data, size_t bytes, size_t granularity, const char* stage) {
#if CUDART_VERSION >= 13050
    std::vector<cudaMemLocation> locations((bytes + granularity - 1) / granularity);
    CUDA_CHECK(cudaMemGetLocationInfo(data, bytes, granularity, granularity, locations.data()));
    size_t gpu = 0, host = 0;
    for (auto loc : locations) {
        gpu += loc.type == cudaMemLocationTypeDevice && loc.id == 0;
        host += loc.type == cudaMemLocationTypeHost || loc.type == cudaMemLocationTypeHostNuma;
    }
    std::printf("UVM residency stage=%s stride=%zu gpu=%zu host=%zu samples=%zu\n",
                stage, granularity, gpu, host, locations.size());
#endif
}

static unsigned seed(unsigned page_index) {
    return page_index ^ 0xaabbccdd;
}

int main(int argc, char** argv) {
    std::setbuf(stdout, nullptr);
    bool counters = argc == 2 && !std::strcmp(argv[1], "counters");
    if (argc != 2 || (!counters && std::strcmp(argv[1], "pressure"))) {
        std::fprintf(stderr, "usage: managed pressure|counters\n");
        return 2;
    }
    CUDA_CHECK(cudaSetDevice(0));
    size_t available, total;
    CUDA_CHECK(cudaMemGetInfo(&available, &total));
    if (!counters && total > (1u << 30)) {
        std::fprintf(stderr, "Use a small GPU for the eviction test (GB100_VRAM=512M)\n");
        return 2;
    }
    unsigned pages = counters ? 1024 : total / page + 3 * batch;
    size_t bytes = size_t(pages) * page;
    unsigned* data;
    CUDA_CHECK(cudaMallocManaged(&data, bytes));
    std::printf("UVM allocation=%zu total=%zu free=%zu base=%p\n", bytes, total, available,
                static_cast<void*>(data));
    for (unsigned i = 0; i < pages; i++) {
        data[i * stride] = seed(i);
    }
    if (counters) {
        // Establish remote mappings without pinning the preferred
        // location. The guest driver decides whether to migrate pages.
        map_remote(data, bytes);
        prefetch(data, bytes, cudaMemLocationTypeHost);
        CUDA_CHECK(cudaDeviceSynchronize());
    }
    size_t granularity = counters ? sysconf(_SC_PAGESIZE) : 1u << 20;
#if CUDART_VERSION >= 13050
    std::puts("UVM location query enabled");
#endif
    residency(data, bytes, granularity, "initial");
    // Fill the GPU in ascending address order. Revisit the oldest pages
    // without prefetching so the guest must resolve any missing mappings.
    unsigned sum = 0;
    for (unsigned pass = 1; pass <= (counters ? 8u : 2u); pass++) {
        for (unsigned first = 0; first < pages; first += batch) {
            unsigned count = std::min(batch, pages - first);
            unsigned* p = data + first * stride;
            if (!counters && pass == 1) {
                prefetch(p, size_t(count) * page, cudaMemLocationTypeDevice);
            }
            update_pages<<<(count + 127) / 128, 128>>>(p, count, pass);
            CUDA_CHECK(cudaDeviceSynchronize());
        }
        sum += pass;
        residency(data, bytes, granularity, "updated");
        CUDA_CHECK(cudaMemGetInfo(&available, &total));
        std::printf("UVM pass=%u free=%zu\n", pass, available);
    }
    prefetch(data, bytes, cudaMemLocationTypeHost);
    CUDA_CHECK(cudaDeviceSynchronize());
    residency(data, bytes, granularity, "returned");
    for (unsigned i = 0; i < pages; i++) {
        if (data[i * stride] != seed(i) + sum) {
            std::fprintf(stderr, "UVM value mismatch at page %u\n", i);
            return 1;
        }
    }
    CUDA_CHECK(cudaFree(data));
    std::printf("Managed %s passed pages=%u\n", argv[1], pages);
}
