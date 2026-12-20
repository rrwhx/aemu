/* Run after a failed sample to distinguish discovery, primary context
 * creation and allocation failures using the unmodified CUDA Driver API. */
#include <cuda.h>
#include <stdio.h>

static int report(const char* name, CUresult status) {
    const char* error = "unknown";
    cuGetErrorName(status, &error);
    printf("%s returned %d (%s)\n", name, status, error);
    return status != CUDA_SUCCESS;
}

#define CHECK(fn, ...)                    \
    do {                                  \
        if (report(#fn, fn(__VA_ARGS__))) \
            return 1;                     \
    } while (0)

int main(void) {
    setbuf(stdout, NULL);
    int count, driver;
    CUdevice device;
    CHECK(cuInit, 0);
    CHECK(cuDriverGetVersion, &driver);
    CHECK(cuDeviceGetCount, &count);
    printf("CUDA driver=%d devices=%d\n", driver, count);
    if (count < 1) {
        return 1;
    }
    CHECK(cuDeviceGet, &device, 0);
    char name[128] = {0};
    if (!report("cuDeviceGetName", cuDeviceGetName(name, sizeof(name), device))) {
        printf("Device 0 is %s\n", name);
    }
    size_t bytes;
    if (!report("cuDeviceTotalMem", cuDeviceTotalMem(&bytes, device))) {
        printf("Device memory=%zu bytes\n", bytes);
    }
    int major, minor;
    if (!report("compute major", cuDeviceGetAttribute(&major,
                                                      CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR, device)) &&
        !report("compute minor", cuDeviceGetAttribute(&minor,
                                                      CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MINOR, device))) {
        printf("Compute capability=%d.%d\n", major, minor);
    }
    CUcontext ctx;
    CUdeviceptr ptr;
    CHECK(cuDevicePrimaryCtxRetain, &ctx, device);
    CHECK(cuCtxSetCurrent, ctx);
    CHECK(cuMemAlloc, &ptr, 50000 * sizeof(float));
    CHECK(cuMemFree, ptr);
    CHECK(cuDevicePrimaryCtxRelease, device);
    return 0;
}
