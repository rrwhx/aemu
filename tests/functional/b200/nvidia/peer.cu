/* Two independent contexts, a staged copy, then direct PCIe peer access. */
#include "check.cuh"

__global__ void add(unsigned* counter, unsigned value) {
    *counter += value;
}

static void verify(unsigned* counter, unsigned expected) {
    unsigned value;
    CUDA_CHECK(cudaMemcpy(&value, counter, sizeof(value), cudaMemcpyDeviceToHost));
    if (value != expected) {
        std::fprintf(stderr, "read %u instead of %u\n", value, expected);
        std::exit(1);
    }
}

int main() {
    int count;
    CUDA_CHECK(cudaGetDeviceCount(&count));
    if (count != 2) {
        std::fprintf(stderr, "expected two GPUs, got %d\n", count);
        return 1;
    }
    unsigned* ptr[2];
    size_t total[2];
    for (int i = 0; i < count; ++i) {
        CUDA_CHECK(cudaSetDevice(i));
        size_t available;
        CUDA_CHECK(cudaMemGetInfo(&available, &total[i]));
        CUDA_CHECK(cudaMalloc(&ptr[i], sizeof(unsigned)));
        CUDA_CHECK(cudaMemset(ptr[i], 0, sizeof(unsigned)));
        add<<<1, 1>>>(ptr[i], 41 + i);
        CUDA_CHECK(cudaGetLastError());
    }
    if (total[0] == total[1]) {
        std::fprintf(stderr, "expected distinct framebuffer capacities\n");
        return 1;
    }
    for (int i = 0; i < count; ++i) {
        CUDA_CHECK(cudaSetDevice(i));
        verify(ptr[i], 41 + i);
    }
    std::puts("Independent devices passed");

    // Device 1 is current. Copy from device 0 before enabling peer access.
    CUDA_CHECK(cudaMemcpyPeer(ptr[1], 1, ptr[0], 0, sizeof(unsigned)));
    verify(ptr[1], 41);
    std::puts("Staged copy passed");

    int supported;
    CUDA_CHECK(cudaDeviceCanAccessPeer(&supported, 1, 0));
    if (!supported) {
        return 1;
    }
    CUDA_CHECK(cudaDeviceEnablePeerAccess(0, 0));
    // A device 1 kernel loads and stores device 0 memory. Then copy the
    // updated value back through the copy engine while peer access is on.
    add<<<1, 1>>>(ptr[0], 7);
    CUDA_CHECK(cudaDeviceSynchronize());
    CUDA_CHECK(cudaMemcpyPeer(ptr[1], 1, ptr[0], 0, sizeof(unsigned)));
    verify(ptr[1], 48);
    CUDA_CHECK(cudaDeviceDisablePeerAccess(0));
    CUDA_CHECK(cudaSetDevice(0));
    verify(ptr[0], 48);
    for (int i = 1; i >= 0; --i) {
        CUDA_CHECK(cudaSetDevice(i));
        CUDA_CHECK(cudaFree(ptr[i]));
        CUDA_CHECK(cudaDeviceReset());
    }
    std::puts("Peer kernel and copy passed");
    return 0;
}
