/* Test the subset of the nvcc host ABI used by a kernel launch. */
#include "qemu/osdep.h"
#include <assert.h>
#include "aemu/cuda.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    unsigned x, y, z;
} Dim3;

extern void** __cudaRegisterFatBinary(const void*);
extern void __cudaRegisterFatBinaryEnd(void**);
extern void __cudaRegisterFunction(void**, const void*, char*, const char*, int,
                                   void*, void*, void*, void*, int*);
extern void __cudaRegisterVar(void**, void*, char*, const char*, int, size_t, int, int);
extern int cudaMemcpyToSymbol(const void*, const void*, size_t, size_t, int);
extern int cudaMemcpyFromSymbol(void*, const void*, size_t, size_t, int);
extern void __cudaUnregisterFatBinary(void**);
extern unsigned __cudaPushCallConfiguration(Dim3, Dim3, size_t, void*);
extern int __cudaPopCallConfiguration(Dim3*, Dim3*, size_t*, void**);
extern int cudaMalloc(void**, size_t);
extern int cudaMallocManaged(void**, size_t, unsigned);
extern int cudaFree(void*);
extern int cudaMemcpy(void*, const void*, size_t, int);
extern int cudaMemcpyAsync(void*, const void*, size_t, int, void*);
extern int cudaMemsetAsync(void*, int, size_t, void*);
extern int cudaLaunchKernel(const void*, Dim3, Dim3, void**, size_t, void*);
extern int cudaGetLastError(void);
extern int cudaGetDriverEntryPoint(const char*, void**, unsigned long long, int*);
extern int cudaGetDriverEntryPointByVersion(const char*, void**, unsigned, unsigned long long, int*);
extern int cudaStreamCreate(void**);
extern int cudaStreamBeginCapture(void*, int);
extern int cudaStreamEndCapture(void*, void**);
extern int cudaStreamDestroy(void*);
extern int cudaGraphInstantiate(void**, void*, unsigned long long);
extern int cudaGraphLaunch(void*, void*);
extern int cudaGraphDestroy(void*);
extern int cudaGraphExecDestroy(void*);

extern int cudaRuntimeGetVersion(int*);
extern int __cudaGetKernel(const void**, const void*);
extern int __cudaLaunchKernel(const void*, Dim3, Dim3, void**, size_t, void*);
#if CUDART_MAJOR == 12
#define cudaGetDeviceProperties cudaGetDeviceProperties_v2
#endif
extern int cudaGetDeviceProperties(void*, int);

static void check_properties(void) {
    int version;
    assert(!cudaRuntimeGetVersion(&version) && version / 1000 == CUDART_MAJOR);
    enum { SIZE = CUDART_MAJOR == 12 ? 1032 : 1008 };
    uint8_t prop[SIZE + 32];
    memset(prop, 0xa5, sizeof(prop));
    assert(!cudaGetDeviceProperties(prop, 0));
    int count;
    memcpy(&count, prop + (CUDART_MAJOR == 12 ? 388 : 384), sizeof(count));
    int expected;
    assert(!cuDeviceGetAttribute(&expected, CU_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT, 0));
    assert(count == expected && prop[SIZE - 1] == 0);
    for (size_t i = SIZE; i < sizeof(prop); ++i) {
        assert(prop[i] == 0xa5);
    }
}

int main(int argc, char** argv) {
    assert(argc == 2);
    check_properties();
    void* entry;
    int status;
    assert(!cudaGetDriverEntryPoint("cuTensorMapEncodeTiled", &entry, 0, &status));
    assert(entry && !status);
    assert(!cudaGetDriverEntryPointByVersion("cuTensorMapEncodeTiled", &entry, 11000, 0, &status));
    assert(!entry && status == 2);
    assert(!cudaGetDriverEntryPoint("cuNoSuchEntry", &entry, 0, &status));
    assert(!entry && status == 1);
    FILE* fp = fopen(argv[1], "rb");
    assert(fp && !fseek(fp, 0, SEEK_END));
    long n = ftell(fp);
    assert(n > 0);
    rewind(fp);
    void* image = malloc(n);
    assert(image && fread(image, 1, n, fp) == n);
    fclose(fp);
    struct {
        uint32_t magic, version;
        const void* image;
    } wrapper = {0x466243b1, 1, image};
    void** m = __cudaRegisterFatBinary(&wrapper);
    assert(m);
    static char stub;
    __cudaRegisterFunction(m, &stub, "globals", "globals", -1, NULL, NULL, NULL, NULL, NULL);
    static uint64_t counter;
    __cudaRegisterVar(m, &counter, "counter", "counter", 0, sizeof(counter), 0, 1);
    __cudaRegisterFatBinaryEnd(m);
    const void* kernel;
    assert(!__cudaGetKernel(&kernel, &stub));
    uint64_t value;
    assert(!cudaMemcpyFromSymbol(&value, &counter, 8, 0, 2) && value == 42);
    value = 77;
    assert(!cudaMemcpyToSymbol(&counter, &value, 8, 0, 1));
    Dim3 grid, block, one = {1, 1, 1};
    void *stream, *device;
    size_t shared;
    assert(!__cudaPushCallConfiguration(one, one, 0, NULL));
    assert(!__cudaPopCallConfiguration(&grid, &block, &shared, &stream));
    uint32_t increment = 9, result[3];
    assert(!cudaMalloc(&device, sizeof(result)));
    void* args[] = {&increment, &device};
    assert(!cudaLaunchKernel(&stub, grid, block, args, shared, stream));
    assert(!cudaGetLastError());
    assert(!cudaMemcpy(result, device, sizeof(result), 2));
    assert(result[0] == 86 && result[1] == 0 && result[2] == 9);
    void *graph, *exec;
    assert(!cudaStreamCreate(&stream));
    assert(!cudaStreamBeginCapture(stream, 0));
    uint32_t graph_result[3] = {0};
    assert(!cudaMemsetAsync(device, 0xff, sizeof(result), stream));
    assert(!cudaLaunchKernel(&stub, grid, block, args, shared, stream));
    increment = 5;
    assert(!cudaLaunchKernel(&stub, grid, block, args, shared, stream));
    assert(!cudaMemcpyAsync(graph_result, device, sizeof(result), 2, stream));
    assert(!graph_result[0]);
    increment = 0;
    assert(!cudaStreamEndCapture(stream, &graph));
    assert(!cudaGraphInstantiate(&exec, graph, 0));
    assert(!cudaGraphDestroy(graph));
    assert(!cudaStreamDestroy(stream));
    for (int i = 0; i < 2; i++) {
        assert(!cudaGraphLaunch(exec, NULL));
    }
    assert(!cudaMemcpy(result, device, sizeof(result), 2));
    assert(!memcmp(graph_result, result, sizeof(result)));
    assert(result[0] == 114 && result[1] == 0 && result[2] == 37);
    assert(!cudaGraphExecDestroy(exec));
    assert(!cudaFree(device));
    /* Keep the registration across external Driver destruction. Test both
     * an initially owned context and a replacement borrowed by the runtime. */
    CUcontext ctx;
    assert(!cuCtxGetCurrent(&ctx));
    for (int i = 0; i < 2; i++) {
        assert(!cuCtxDestroy(ctx));
        assert(!cuCtxCreate(&ctx, 0, 0));
        assert(!cudaMallocManaged(&device, sizeof(result), CU_MEM_ATTACH_GLOBAL));
        increment = 3;
        assert(!__cudaLaunchKernel(kernel, one, one, args, 0, NULL));
        memcpy(result, device, sizeof(result));
        assert(result[0] == 45 && result[2] == 3);
        assert(!cudaFree(device));
    }
    assert(!cuCtxDestroy(ctx));
    __cudaUnregisterFatBinary(m);
    free(image);
    printf("CUDA %d runtime registration, launch, capture, replay and copy passed\n", CUDART_MAJOR);
}
