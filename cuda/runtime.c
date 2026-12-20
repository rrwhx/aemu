/* Linux x86-64 CUDA 12 and 13 runtime ABIs for dynamically linked nvcc programs.
 * The runtime resolves host stubs, then uses the same driver as a C caller. */
#include "qemu/osdep.h"
#include "aemu/cuda.h"
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

typedef struct Dim3 {
    unsigned x, y, z;
} Dim3;
typedef struct Stub {
    struct Stub* next;
    const void* host;
    const char* name;
    CUfunction function;
    bool variable;
} Stub;

typedef struct FatBinary {
    struct FatBinary* next;
    const void* image;
    CUmodule module;
    Stub* stubs;
} FatBinary;

typedef struct Configuration {
    Dim3 grid, block;
    size_t shared;
    CUstream stream;
    struct Configuration* prev;
} Configuration;

static Configuration* config;
static FatBinary* binaries;
static CUcontext owned_context;
static uint64_t bound_id;
static int last_error;

static int result(int code) {
    if (code) {
        last_error = code;
    }
    return code;
}

/* Fatbinary registrations belong to the process. Loaded handles belong
 * to one Driver context, including when the caller supplied that context. */
static void sync_context(void) {
    uint64_t id = aemu_cuda_context_id();
    if (id == bound_id) {
        return;
    }
    bound_id = id;
    owned_context = NULL;
    for (FatBinary* bin = binaries; bin; bin = bin->next) {
        bin->module = NULL;
        for (Stub* stub = bin->stubs; stub; stub = stub->next) {
            stub->function = NULL;
        }
    }
}

static int init(void) {
    sync_context();
    if (bound_id) {
        return 0;
    }
    int rc = cuInit(0);
    if (!rc) {
        rc = cuCtxCreate(&owned_context, 0, 0);
        bound_id = aemu_cuda_context_id();
    }
    return rc;
}

#define INIT()                  \
    do {                        \
        int rc_ = init();       \
        if (rc_)                \
            return result(rc_); \
    } while (0)

#if CUDART_MAJOR == 13
#define RUNTIME_VERSION 13050
#elif CUDART_MAJOR == 12
#define RUNTIME_VERSION 12080
#else
#error Unknown CUDA Runtime ABI
#endif

int cudaGetDriverEntryPointByVersion(const char* name, void** function, unsigned version,
                                     unsigned long long flags, int* status) {
    INIT();
    CUdriverProcAddressQueryResult query;
    int rc = cuGetProcAddress_v2(name, function, version, flags, &query);
    if (!rc && status) {
        *status = query;
    }
    return result(rc);
}

int cudaGetDriverEntryPoint(const char* name, void** function, unsigned long long flags, int* status) {
    return cudaGetDriverEntryPointByVersion(name, function, RUNTIME_VERSION, flags, status);
}

void** __cudaRegisterFatBinary(const void* wrapper) {
    const struct Wrapper {
        uint32_t magic, version;
        const void* data;
    }* w = wrapper;
    if (!w || w->magic != 0x466243b1 || !w->data) {
        result(CUDA_ERROR_INVALID_IMAGE);
        return NULL;
    }
    FatBinary* bin = calloc(1, sizeof(*bin));
    if (!bin) {
        result(CUDA_ERROR_OUT_OF_MEMORY);
        return NULL;
    }
    bin->image = w->data;
    bin->next = binaries;
    binaries = bin;
    return (void**)bin;
}

void __cudaRegisterFatBinaryEnd(void** handle) {
}

static void add_stub(void** handle, const void* host, const char* name, bool variable) {
    FatBinary* bin = (FatBinary*)handle;
    if (!bin) {
        return;
    }
    Stub* stub = malloc(sizeof(*stub));
    if (!stub) {
        result(CUDA_ERROR_OUT_OF_MEMORY);
        return;
    }
    *stub = (Stub){.host = host, .name = name, .variable = variable, .next = bin->stubs};
    bin->stubs = stub;
}

void __cudaRegisterFunction(void** handle, const void* host, char* device, const char* name,
                            int limit, void* tid, void* bid, void* bd, void* gd, int* warp) {
    add_stub(handle, host, name, false);
}

void __cudaRegisterVar(void** handle, void* host, char* device, const char* name, int ext,
                       size_t bytes, int constant, int global) {
    add_stub(handle, host, name, true);
}

static int resolve(const void* host, bool variable, Stub** match, CUmodule* module) {
    for (FatBinary* bin = binaries; bin; bin = bin->next) {
        for (Stub* stub = bin->stubs; stub; stub = stub->next) {
            if (stub->host == host && stub->variable == variable) {
                if (!bin->module) {
                    int rc = cuModuleLoadData(&bin->module, bin->image);
                    if (rc) {
                        return rc;
                    }
                }
                *match = stub;
                *module = bin->module;
                return 0;
            }
        }
    }
    return CUDA_ERROR_NOT_FOUND;
}

void __cudaUnregisterFatBinary(void** handle) {
    sync_context();
    FatBinary* bin = (FatBinary*)handle;
    for (FatBinary** p = &binaries; *p; p = &(*p)->next) {
        if (*p == bin) {
            *p = bin->next;
            if (bin->module) {
                cuModuleUnload(bin->module);
            }
            while (bin->stubs) {
                Stub* stub = bin->stubs;
                bin->stubs = stub->next;
                free(stub);
            }
            free(bin);
            break;
        }
    }
}

unsigned __cudaPushCallConfiguration(Dim3 grid, Dim3 block, size_t shared, CUstream stream) {
    Configuration* item = malloc(sizeof(*item));
    if (!item) {
        return result(CUDA_ERROR_OUT_OF_MEMORY);
    }
    *item = (Configuration){grid, block, shared, stream, config};
    config = item;
    return 0;
}

int __cudaPopCallConfiguration(Dim3* grid, Dim3* block, size_t* shared, CUstream* stream) {
    if (!config) {
        return result(CUDA_ERROR_INVALID_VALUE);
    }
    *grid = config->grid;
    *block = config->block;
    *shared = config->shared;
    *stream = config->stream;
    Configuration* prev = config->prev;
    free(config);
    config = prev;
    return 0;
}

static int function(const void* host, Stub** out) {
    Stub* stub;
    CUmodule module;
    int rc = resolve(host, false, &stub, &module);
    if (rc) {
        return result(rc);
    }
    if (!stub->function) {
        rc = cuModuleGetFunction(&stub->function, module, stub->name);
    }
    *out = stub;
    return result(rc);
}

int cudaOccupancyMaxActiveBlocksPerMultiprocessorWithFlags(
    int* blocks, const void* host, int threads, size_t shared, unsigned flags) {
    INIT();
    Stub* stub;
    int rc = function(host, &stub);
    return rc ? rc : result(cuOccupancyMaxActiveBlocksPerMultiprocessorWithFlags(blocks, stub->function, threads, shared, flags));
}

int cudaOccupancyMaxActiveBlocksPerMultiprocessor(int* blocks, const void* host,
                                                  int threads, size_t shared) {
    return cudaOccupancyMaxActiveBlocksPerMultiprocessorWithFlags(blocks, host, threads, shared, 0);
}

int cudaFuncSetAttribute(const void* host, int attr, int value) {
    INIT();
    Stub* stub;
    int rc = function(host, &stub);
    return rc ? rc : result(cuFuncSetAttribute(stub->function, attr, value));
}

/* CUDA 12.8 x86-64 uses size_t for the runtime shared byte count
 * and unsigned for the driver count. The attribute ABI is common. */
typedef struct {
    Dim3 grid, block;
    size_t shared;
    CUstream stream;
    CUlaunchAttribute* attrs;
    unsigned count;
} LaunchConfig;

int cudaLaunchKernelExC(const LaunchConfig* cfg, const void* host, void** args) {
    INIT();
    if (!cfg || cfg->shared > UINT32_MAX) {
        return result(CUDA_ERROR_INVALID_VALUE);
    }
    Stub* stub;
    int rc = function(host, &stub);
    if (rc) {
        return rc;
    }
    CUlaunchConfig params = {
        cfg->grid.x,
        cfg->grid.y,
        cfg->grid.z,
        cfg->block.x,
        cfg->block.y,
        cfg->block.z,
        cfg->shared,
        cfg->stream,
        cfg->attrs,
        cfg->count,
    };
    rc = cuLaunchKernelEx(&params, stub->function, args, NULL);
    if (rc && getenv("AEMU_CUDA_TRACE")) {
        fprintf(stderr, "aemu-cuda: launch %s failed (%d) %s\n",
                stub->name, rc, aemu_cuda_diagnostic());
    }
    return result(rc);
}

int cudaLaunchKernel(const void* host, Dim3 grid, Dim3 block, void** args, size_t shared,
                     CUstream stream) {
    LaunchConfig cfg = {grid, block, shared, stream, NULL, 0};
    return cudaLaunchKernelExC(&cfg, host, args);
}

/* nvcc 13 caches the handle in a process-lifetime launch stub. Use the
 * registered host token so a context reset can rebind the device function. */
int __cudaGetKernel(const void** kernel, const void* host) {
    if (!kernel || !host) {
        return result(CUDA_ERROR_INVALID_VALUE);
    }
    INIT();
    Stub* stub;
    int rc = function(host, &stub);
    *kernel = rc ? NULL : stub->host;
    return rc;
}

int cudaGetKernel(const void** kernel, const void* host) {
    return __cudaGetKernel(kernel, host);
}

int __cudaLaunchKernel(const void* kernel, Dim3 grid, Dim3 block, void** args, size_t shared,
                       CUstream stream) {
    return cudaLaunchKernel(kernel, grid, block, args, shared, stream);
}

int cudaLaunchCooperativeKernel(const void* host, Dim3 grid, Dim3 block, void** args,
                                size_t shared, CUstream stream) {
    CUlaunchAttribute attr = {.id = CU_LAUNCH_ATTRIBUTE_COOPERATIVE, .value.cooperative = 1};
    LaunchConfig cfg = {grid, block, shared, stream, &attr, 1};
    return cudaLaunchKernelExC(&cfg, host, args);
}

static void __attribute__((destructor)) shutdown_runtime(void) {
    if (getenv("AEMU_CUDA_TRACE")) {
        fprintf(stderr, "aemu-cuda: launches=%llu\n", (unsigned long long)aemu_cuda_launches());
    }
    while (binaries) {
        __cudaUnregisterFatBinary((void**)binaries);
    }
    while (config) {
        Configuration* prev = config->prev;
        free(config);
        config = prev;
    }
    sync_context();
    if (owned_context) {
        cuCtxDestroy(owned_context);
    }
}

int cudaGetLastError(void) {
    int value = last_error;
    last_error = 0;
    return value;
}

int cudaPeekAtLastError(void) {
    return last_error;
}
const char* cudaGetErrorName(int error) {
    const char* name;
    cuGetErrorName(error, &name);
    return name;
}

const char* cudaGetErrorString(int error) {
    return cudaGetErrorName(error);
}
int cudaDriverGetVersion(int* version) {
    return result(cuDriverGetVersion(version));
}
int cudaRuntimeGetVersion(int* version) {
    if (!version) {
        return result(CUDA_ERROR_INVALID_VALUE);
    }
    *version = RUNTIME_VERSION;
    return 0;
}
int cudaDeviceCanAccessPeer(int* value, int dev, int peer) {
    INIT();
    return result(cuDeviceCanAccessPeer(value, dev, peer));
}
int cudaGetDeviceCount(int* count) {
    INIT();
    return result(cuDeviceGetCount(count));
}
int cudaGetDevice(int* dev) {
    INIT();
    return result(cuDeviceGet(dev, 0));
}
int cudaSetDevice(int dev) {
    INIT();
    return result(dev ? CUDA_ERROR_INVALID_DEVICE : 0);
}
int cudaDeviceSynchronize(void) {
    INIT();
    return result(cuCtxSynchronize());
}
int cudaDeviceGetAttribute(int* value, int attr, int dev) {
    INIT();
    return result(cuDeviceGetAttribute(value, attr, dev));
}

/* Linux x86-64 driver_types.h. CUDA 13 removed several fields and
 * changed the exported symbol. All modeled values come from the driver. */
#if CUDART_MAJOR == 13
int cudaGetDeviceProperties(void* prop, int dev) {
#else
int cudaGetDeviceProperties_v2(void* prop, int dev) {
#endif
    INIT();
    if (!prop || dev) {
        return result(dev ? CUDA_ERROR_INVALID_DEVICE : CUDA_ERROR_INVALID_VALUE);
    }
    static const struct {
        unsigned attr, offset12, offset13;
    } fields[] = {
        {8, 296, 296},
        {12, 304, 304},
        {10, 308, 308},
        {1, 320, 320},
        {2, 324, 324},
        {3, 328, 328},
        {4, 332, 332},
        {5, 336, 336},
        {6, 340, 340},
        {7, 344, 344},
        {13, 348, 0},
        {9, 352, 352},
        {75, 360, 360},
        {76, 364, 364},
        {CU_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT, 388, 384},
        {20, 404, 0},
        {41, 604, 588},
        {36, 608, 0},
        {37, 612, 592},
        {CU_DEVICE_ATTRIBUTE_MAX_THREADS_PER_MULTIPROCESSOR, 624, 604},
        {81, 640, 624},
        {CU_DEVICE_ATTRIBUTE_MANAGED_MEMORY, 652, 636},
        {CU_DEVICE_ATTRIBUTE_COOPERATIVE_LAUNCH, 688, 668},
        {CU_DEVICE_ATTRIBUTE_MAX_SHARED_MEMORY_PER_BLOCK_OPTIN, 696, 672},
        {CU_DEVICE_ATTRIBUTE_MAX_BLOCKS_PER_MULTIPROCESSOR, 712, 688},
        {CU_DEVICE_ATTRIBUTE_RESERVED_SHARED_MEMORY_PER_BLOCK, 720, 696},
        {115, 744, 720},
    };
    memset(prop, 0, CUDART_MAJOR == 13 ? 1008 : 1032);
    cuDeviceGetName(prop, 256, dev);
    size_t mem;
    cuDeviceTotalMem(&mem, dev);
    memcpy((char*)prop + 288, &mem, sizeof(mem));
    for (unsigned i = 0; i < ARRAY_SIZE(fields); ++i) {
        unsigned offset = CUDART_MAJOR == 13 ? fields[i].offset13 : fields[i].offset12;
        int value;
        if (offset && !cuDeviceGetAttribute(&value, fields[i].attr, dev)) {
            memcpy((char*)prop + offset, &value, sizeof(value));
        }
    }
    return 0;
}

static int allocate(void** out, size_t bytes, unsigned attach) {
    INIT();
    if (!out) {
        return result(CUDA_ERROR_INVALID_VALUE);
    }
    CUdeviceptr addr;
    int rc = attach ? cuMemAllocManaged(&addr, bytes, attach) : cuMemAlloc(&addr, bytes);
    *out = rc ? NULL : (void*)(uintptr_t)addr;
    return result(rc);
}

int cudaMalloc(void** out, size_t bytes) {
    return allocate(out, bytes, 0);
}

int cudaMallocManaged(void** out, size_t bytes, unsigned flags) {
    return flags ? allocate(out, bytes, flags) : result(CUDA_ERROR_INVALID_VALUE);
}

int cudaFree(void* ptr) {
    INIT();
    return result(ptr ? cuMemFree((uintptr_t)ptr) : 0);
}

int cudaHostAlloc(void** out, size_t bytes, unsigned flags) {
    if (!out || !bytes || flags & ~5u) {
        return result(CUDA_ERROR_INVALID_VALUE);
    }
    *out = malloc(bytes);
    return result(*out ? 0 : CUDA_ERROR_OUT_OF_MEMORY);
}

int cudaMallocHost(void** out, size_t bytes) {
    return cudaHostAlloc(out, bytes, 0);
}
int cudaFreeHost(void* p) {
    free(p);
    return 0;
}

int cudaMemcpyAsync(void* dst, const void* src, size_t bytes, int kind, CUstream stream) {
    INIT();
    switch (kind) {
    case 0: {
        CUresult rc = cuStreamQuery(stream);
        if (rc) {
            return result(rc);
        }
        if (bytes) {
            memmove(dst, src, bytes);
        }
        return 0;
    }
    case 1:
        return result(cuMemcpyHtoDAsync((uintptr_t)dst, src, bytes, stream));
    case 2:
        return result(cuMemcpyDtoHAsync(dst, (uintptr_t)src, bytes, stream));
    case 3:
        return result(cuMemcpyDtoDAsync((uintptr_t)dst, (uintptr_t)src, bytes, stream));
    default:
        return result(CUDA_ERROR_NOT_SUPPORTED);
    }
}

int cudaMemcpy(void* dst, const void* src, size_t bytes, int kind) {
    return cudaMemcpyAsync(dst, src, bytes, kind, NULL);
}

static int symbol_address(const void* symbol, size_t offset, size_t bytes, CUdeviceptr* addr) {
    INIT();
    Stub* stub;
    CUmodule module;
    int rc = resolve(symbol, true, &stub, &module);
    if (rc) {
        return result(rc);
    }
    size_t size;
    rc = cuModuleGetGlobal(addr, &size, module, stub->name);
    if (rc) {
        return result(rc);
    }
    if (offset > size || bytes > size - offset) {
        return result(CUDA_ERROR_INVALID_VALUE);
    }
    *addr += offset;
    return 0;
}

int cudaMemcpyToSymbol(const void* symbol, const void* src, size_t bytes, size_t offset, int kind) {
    CUdeviceptr addr;
    if (kind != 1 && kind != 3) {
        return result(CUDA_ERROR_INVALID_VALUE);
    }
    int rc = symbol_address(symbol, offset, bytes, &addr);
    return rc ? rc : cudaMemcpy((void*)(uintptr_t)addr, src, bytes, kind);
}

int cudaMemcpyFromSymbol(void* dst, const void* symbol, size_t bytes, size_t offset, int kind) {
    CUdeviceptr addr;
    if (kind != 2 && kind != 3) {
        return result(CUDA_ERROR_INVALID_VALUE);
    }
    int rc = symbol_address(symbol, offset, bytes, &addr);
    return rc ? rc : cudaMemcpy(dst, (const void*)(uintptr_t)addr, bytes, kind);
}

int cudaMemGetInfo(size_t* available, size_t* total) {
    INIT();
    return result(cuMemGetInfo(available, total));
}

int cudaMemset(void* dst, int value, size_t bytes) {
    INIT();
    return result(cuMemsetD8((uintptr_t)dst, value, bytes));
}

int cudaStreamCreateWithFlags(CUstream* s, unsigned flags) {
    INIT();
    return result(cuStreamCreate(s, flags));
}
int cudaStreamCreate(CUstream* s) {
    return cudaStreamCreateWithFlags(s, 0);
}
int cudaStreamDestroy(CUstream s) {
    return result(cuStreamDestroy(s));
}
int cudaStreamSynchronize(CUstream s) {
    INIT();
    return result(cuStreamSynchronize(s));
}
int cudaStreamQuery(CUstream s) {
    INIT();
    return result(cuStreamQuery(s));
}
int cudaStreamWaitEvent(CUstream s, CUevent e, unsigned flags) {
    return result(cuStreamWaitEvent(s, e, flags));
}
int cudaStreamBeginCapture(CUstream s, CUstreamCaptureMode mode) {
    INIT();
    return result(cuStreamBeginCapture(s, mode));
}
int cudaStreamEndCapture(CUstream s, CUgraph* g) {
    return result(cuStreamEndCapture(s, g));
}
int cudaStreamIsCapturing(CUstream s, CUstreamCaptureStatus* status) {
    INIT();
    return result(cuStreamIsCapturing(s, status));
}
int cudaGraphInstantiate(CUgraphExec* exec, CUgraph g, unsigned long long flags) {
    return result(cuGraphInstantiate(exec, g, flags));
}
int cudaGraphInstantiateWithFlags(CUgraphExec* exec, CUgraph g, unsigned long long flags) {
    return cudaGraphInstantiate(exec, g, flags);
}
int cudaGraphUpload(CUgraphExec exec, CUstream stream) {
    INIT();
    return result(cuGraphUpload(exec, stream));
}

int cudaGraphLaunch(CUgraphExec exec, CUstream s) {
    return result(cuGraphLaunch(exec, s));
}
int cudaGraphDestroy(CUgraph g) {
    return result(cuGraphDestroy(g));
}
int cudaGraphExecDestroy(CUgraphExec exec) {
    return result(cuGraphExecDestroy(exec));
}

int cudaEventCreateWithFlags(CUevent* e, unsigned flags) {
    INIT();
    return result(cuEventCreate(e, flags));
}
int cudaEventCreate(CUevent* e) {
    return cudaEventCreateWithFlags(e, 0);
}
int cudaEventRecord(CUevent e, CUstream s) {
    return result(cuEventRecord(e, s));
}
int cudaEventQuery(CUevent e) {
    return result(cuEventQuery(e));
}
int cudaEventSynchronize(CUevent e) {
    return result(cuEventSynchronize(e));
}
int cudaEventDestroy(CUevent e) {
    return result(cuEventDestroy(e));
}
int cudaEventElapsedTime(float* ms, CUevent a, CUevent b) {
    return result(cuEventElapsedTime(ms, a, b));
}
int cudaProfilerStart(void) {
    return 0;
}
int cudaProfilerStop(void) {
    return 0;
}

int cudaSetDeviceFlags(unsigned flags) {
    /* Work finishes synchronously for all three host wait policies. */
    return result((flags == 0 || flags == 1 || flags == 2 || flags == 4) ? 0 : CUDA_ERROR_NOT_SUPPORTED);
}

int cudaMemsetAsync(void* ptr, int value, size_t bytes, CUstream stream) {
    INIT();
    return result(cuMemsetD8Async((uintptr_t)ptr, value, bytes, stream));
}

int cudaDeviceGetDefaultMemPool(CUmemoryPool* out, CUdevice device) {
    INIT();
    return result(cuDeviceGetDefaultMemPool(out, device));
}

int cudaMemPoolSetAttribute(CUmemoryPool pool, int attr, void* value) {
    return result(cuMemPoolSetAttribute(pool, attr, value));
}

int cudaMemPoolGetAttribute(CUmemoryPool pool, int attr, void* value) {
    return result(cuMemPoolGetAttribute(pool, attr, value));
}

int cudaMemPoolTrimTo(CUmemoryPool pool, size_t minimum) {
    return result(cuMemPoolTrimTo(pool, minimum));
}

#if CUDART_MAJOR == 12
#define PREFETCH_LOCATION cudaMemPrefetchAsync_v2
#else
#define PREFETCH_LOCATION cudaMemPrefetchAsync
#endif
int PREFETCH_LOCATION(const void* ptr, size_t bytes, CUmemLocation location, unsigned flags, CUstream stream) {
    INIT();
    return result(cuMemPrefetchAsync_v2((uintptr_t)ptr, bytes, location, flags, stream));
}

int cudaMallocAsync(void** out, size_t bytes, CUstream stream) {
    INIT();
    if (!out) {
        return result(CUDA_ERROR_INVALID_VALUE);
    }
    CUdeviceptr addr;
    int rc = cuMemAllocAsync(&addr, bytes, stream);
    *out = rc ? NULL : (void*)(uintptr_t)addr;
    return result(rc);
}

int cudaFreeAsync(void* ptr, CUstream stream) {
    INIT();
    return result(cuMemFreeAsync((uintptr_t)ptr, stream));
}

/* Registration of arbitrary host pages for mapped access is outside the
 * model. Some executables import these even when using cudaMallocHost. */
int cudaHostRegister(void* ptr, size_t bytes, unsigned flags) {
    return result(CUDA_ERROR_NOT_SUPPORTED);
}

int cudaHostUnregister(void* ptr) {
    return result(CUDA_ERROR_NOT_SUPPORTED);
}
