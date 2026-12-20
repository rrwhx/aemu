/* Exercise the public C API against a generated ELF and a multi-arch fatbin. */
#include "qemu/osdep.h"
#include "aemu/cuda.h"
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OK(expr)                                               \
    do {                                                       \
        CUresult rc_ = (expr);                                 \
        if (rc_) {                                             \
            fprintf(stderr, "%s failed (%d) %s\n", #expr, rc_, \
                    aemu_cuda_diagnostic());                   \
            abort();                                           \
        }                                                      \
    } while (0)

static void run(CUmodule m, CUstream stream, CUdeviceptr out, int n) {
    CUfunction f;
    OK(cuModuleGetFunction(&f, m, "globals"));
    size_t offset, size;
    OK(cuFuncGetParamInfo(f, 0, &offset, &size));
    assert(offset == 0 && size == 4);
    OK(cuFuncGetParamInfo(f, 1, &offset, &size));
    assert(offset == 8 && size == 8);
    assert(cuFuncGetParamInfo(f, 2, &offset, &size) == CUDA_ERROR_INVALID_VALUE);
    unsigned delta = 7;
    void* args[] = {&delta, &out};
    struct {
        uint32_t delta, padding;
        CUdeviceptr output;
    } packed = {delta, 0, out};
    size_t len = sizeof(packed);
    void* extra[] = {CU_LAUNCH_PARAM_BUFFER_POINTER, &packed, CU_LAUNCH_PARAM_BUFFER_SIZE,
                     &len, CU_LAUNCH_PARAM_END};
    assert(cuLaunchKernel(f, 1, 1, 1, 1, 1, 1, 0, stream, args, extra) == CUDA_ERROR_INVALID_VALUE);
    OK(cuLaunchKernel(f, 1, 1, 1, 1, 1, 1, 0, stream, n == 1 ? args : NULL, n == 1 ? NULL : extra));
    uint32_t values[3];
    OK(cuMemcpyDtoH(values, out, sizeof(values)));
    assert(values[0] == 42 + 7 * n && !values[1] && values[2] == 7 * n);

    CUdeviceptr counter;
    OK(cuModuleGetGlobal(&counter, &size, m, "counter"));
    assert(size == 8);
    uint64_t value;
    OK(cuMemcpyDtoH(&value, counter, sizeof(value)));
    assert(value == values[0]);
    assert(cuMemFree(counter) == CUDA_ERROR_INVALID_VALUE);
    CUdeviceptr pointer;
    OK(cuModuleGetGlobal(&pointer, &size, m, "ptr"));
    OK(cuMemcpyDtoH(&value, pointer, sizeof(value)));
    assert(value == counter + 4);
    OK(cuModuleGetGlobal(&pointer, &size, m, "base"));
    OK(cuMemcpyDtoH(&value, pointer, sizeof(value)));
    assert(value == counter);
}

/* Branches join by event dependencies. No data moves until replay.
 * The executable owns the recorded order after streams and events die. */
static void check_graph_memory(void) {
    CUstream a, b, c;
    CUevent fork, next, join;
    CUgraph graph;
    CUgraphExec exec;
    CUdeviceptr x, y;
    uint32_t in = 7, out[3] = {};
    OK(cuMemAlloc(&x, sizeof(out)));
    OK(cuMemAlloc(&y, sizeof(out)));
    OK(cuStreamCreate(&a, 0));
    OK(cuStreamCreate(&b, 0));
    OK(cuStreamCreate(&c, 0));
    OK(cuEventCreate(&fork, CU_EVENT_DISABLE_TIMING));
    OK(cuEventCreate(&next, CU_EVENT_DISABLE_TIMING));
    OK(cuEventCreate(&join, CU_EVENT_DISABLE_TIMING));
    OK(cuMemsetD32(x, 42, 3));
    OK(cuStreamBeginCapture(a, CU_STREAM_CAPTURE_MODE_GLOBAL));
    OK(cuMemsetD8Async(x, 0x5a, sizeof(out), a));
    OK(cuEventRecord(fork, a));
    assert(cuEventQuery(fork) == CUDA_ERROR_CAPTURED_EVENT);
    OK(cuStreamWaitEvent(b, fork, 0));
    OK(cuMemcpyHtoDAsync(x, &in, sizeof(in), b));
    OK(cuEventRecord(next, b));
    OK(cuStreamWaitEvent(c, next, 0));
    OK(cuMemsetD32Async(x + 4, 0x01020304, 1, c));
    OK(cuEventRecord(join, c));
    OK(cuStreamWaitEvent(a, join, 0));
    OK(cuMemcpyDtoDAsync(y, x, sizeof(out), a));
    OK(cuMemcpyDtoHAsync(out, y, sizeof(out), a));
    assert(cuStreamEndCapture(b, &graph) == CUDA_ERROR_STREAM_CAPTURE_UNMATCHED);
    OK(cuStreamEndCapture(a, &graph));
    assert(!out[0] && !out[1] && !out[2]);
    OK(cuMemcpyDtoH(out, x, sizeof(out)));
    assert(out[0] == 42 && out[1] == 42 && out[2] == 42);
    OK(cuGraphInstantiate(&exec, graph, 0));
    OK(cuGraphDestroy(graph));

    /* Recording an event does not join later commands on the branch. */
    OK(cuStreamBeginCapture(a, CU_STREAM_CAPTURE_MODE_GLOBAL));
    OK(cuEventRecord(fork, a));
    OK(cuStreamWaitEvent(b, fork, 0));
    OK(cuEventRecord(join, b));
    OK(cuMemsetD32Async(x, 0, 1, b));
    OK(cuStreamWaitEvent(a, join, 0));
    assert(cuStreamEndCapture(a, &graph) == CUDA_ERROR_STREAM_CAPTURE_UNJOINED && !graph);
    OK(cuEventQuery(fork));
    OK(cuStreamBeginCapture(a, CU_STREAM_CAPTURE_MODE_GLOBAL));
    OK(cuStreamBeginCapture(b, CU_STREAM_CAPTURE_MODE_GLOBAL));
    OK(cuEventRecord(fork, a));
    assert(cuStreamWaitEvent(b, fork, 0) == CUDA_ERROR_STREAM_CAPTURE_MERGE);
    assert(cuStreamEndCapture(a, &graph) == CUDA_ERROR_STREAM_CAPTURE_INVALIDATED);
    assert(cuStreamEndCapture(b, &graph) == CUDA_ERROR_STREAM_CAPTURE_INVALIDATED);
    OK(cuEventDestroy(fork));
    OK(cuEventDestroy(next));
    OK(cuEventDestroy(join));
    OK(cuStreamDestroy(a));
    OK(cuStreamDestroy(b));
    OK(cuStreamDestroy(c));
    for (unsigned j = 0; j < 3; ++j) {
        in += 9;
        OK(cuGraphLaunch(exec, NULL));
        assert(out[0] == in && out[1] == 0x01020304 && out[2] == 0x5a5a5a5a);
    }
    OK(cuMemFree(y));
    assert(cuGraphLaunch(exec, NULL) == CUDA_ERROR_INVALID_VALUE);
    OK(cuGraphExecDestroy(exec));
    OK(cuMemFree(x));
}

static void check_tensor_maps(void) {
    /* Descriptor bytes measured with R580.196.11. Exercise a 40-bit
     * stride and all five packed element strides. */
    CUtensorMap map;
    _Static_assert(sizeof(map) == 128 && _Alignof(CUtensorMap) == 64, "CUDA tensor map ABI");
    cuuint64_t dims[] = {256, 33, 5, 2, 1};
    cuuint64_t strides[] = {2048, 0x20000, 0x300000, 0xa000000000};
    cuuint32_t box[] = {16, 4, 3, 2, 1}, steps[] = {1, 2, 3, 7, 8};
    void* address = (void*)(uintptr_t)0x1234567800;
    memset(&map, 0xff, sizeof(map));
    OK(cuTensorMapEncodeTiled(&map, CU_TENSOR_MAP_DATA_TYPE_FLOAT16, 5, address,
                              dims, strides, box, steps, 0, 0, 0, 0));
    const CUtensorMap expected = {.opaque = {
                                      0x1234567800,
                                      0x8000200340,
                                      0x3000000002000,
                                      0xa00000000000,
                                      0x20000000ff,
                                      0x100000004,
                                      0x0f007c8800000000,
                                      0x10203,
                                      0,
                                      16,
                                  }};
    assert(!memcmp(&map, &expected, sizeof(map)));
    assert(cuTensorMapReplaceAddress(&map, (void*)1) == CUDA_ERROR_INVALID_VALUE);
    strides[3] = UINT64_C(1) << 40;
    assert(cuTensorMapEncodeTiled(&map, CU_TENSOR_MAP_DATA_TYPE_FLOAT16, 5, address,
                                  dims, strides, box, steps, 0, 0, 0, 0) == CUDA_ERROR_INVALID_VALUE);
    assert(!memcmp(&map, &expected, sizeof(map)));
    OK(cuTensorMapReplaceAddress(&map, (void*)0x1000));
    assert(map.opaque[0] == 0x1000);
    assert(!memcmp(map.opaque + 1, expected.opaque + 1, sizeof(map) - 8));
    /* R580 and R620 require a stride pointer even for a vector,
     * where there are no stride values to consume. */
    assert(cuTensorMapEncodeTiled(&map, CU_TENSOR_MAP_DATA_TYPE_FLOAT16, 1, address,
                                  dims, NULL, box, steps, 0, 0, 0, 0) == CUDA_ERROR_INVALID_VALUE);
    strides[0] = 0;
    OK(cuTensorMapEncodeTiled(&map, CU_TENSOR_MAP_DATA_TYPE_FLOAT16, 1, address,
                              dims, strides, box, steps, 0, 0, 0,
                              CU_TENSOR_MAP_FLOAT_OOB_FILL_NAN_REQUEST_ZERO_FMA));
    assert(map.opaque[1] == 0x8300);
    assert(cuTensorMapEncodeTiled(&map, CU_TENSOR_MAP_DATA_TYPE_UINT16, 1, address,
                                  dims, strides, box, steps, 0, 0, 0,
                                  CU_TENSOR_MAP_FLOAT_OOB_FILL_NAN_REQUEST_ZERO_FMA) == CUDA_ERROR_INVALID_VALUE);
    assert(map.opaque[1] == 0x8300);

    int lower[] = {-1, -2, -3}, upper[] = {2, 1, 3};
    OK(cuTensorMapEncodeIm2col(&map, CU_TENSOR_MAP_DATA_TYPE_UINT32, 5, address,
                               (cuuint64_t[]){32, 64, 3, 5, 2},
                               (cuuint64_t[]){128, 8192, 24576, 122880},
                               lower, upper, 32, 17, (cuuint32_t[]){1, 1, 1, 1, 1},
                               0, CU_TENSOR_MAP_SWIZZLE_128B, 2, 0));
    assert(map.opaque[7] == 0x100c2277df && map.opaque[8] == 0x880 && map.opaque[9] == 0x400);
    assert(cuTensorMapEncodeIm2col(&map, CU_TENSOR_MAP_DATA_TYPE_UINT32, 2, address,
                                   dims, strides, lower, upper, 32, 17, steps, 0, 0, 0, 0) == CUDA_ERROR_INVALID_VALUE);
    OK(cuTensorMapEncodeIm2col(&map, CU_TENSOR_MAP_DATA_TYPE_FLOAT16, 3, address,
                               (cuuint64_t[]){16, 3, 1}, (cuuint64_t[]){48, 96},
                               (int[]){-1}, (int[]){0}, 8, 4, (cuuint32_t[]){1, 1, 1},
                               CU_TENSOR_MAP_INTERLEAVE_16B, CU_TENSOR_MAP_SWIZZLE_NONE, 0,
                               CU_TENSOR_MAP_FLOAT_OOB_FILL_NAN_REQUEST_ZERO_FMA));
    assert(map.opaque[1] == 0x300008b21 && map.opaque[7] == 0x30000ffff && map.opaque[8] == 64);
    dims[0] = 255;
    assert(cuTensorMapEncodeTiled(&map, CU_TENSOR_MAP_DATA_TYPE_16U4_ALIGN8B, 2, address,
                                  dims, strides, box, steps, 0, 0, 0, 0) == CUDA_ERROR_INVALID_VALUE);
}

/* Invalid and repeated destruction must not corrupt the handle lists.
 * Destroy the middle entry so both pointer-to-pointer unlink paths run. */
static void check_handles(const char* module_path) {
    CUmodule m1, m2, m3;
    CUfunction function;
    OK(cuModuleLoad(&m1, module_path));
    OK(cuModuleLoad(&m2, module_path));
    OK(cuModuleLoad(&m3, module_path));
    OK(cuModuleUnload(m2));
    assert(cuModuleUnload(m2) == CUDA_ERROR_INVALID_HANDLE);
    assert(cuModuleUnload((CUmodule)(uintptr_t)1) == CUDA_ERROR_INVALID_HANDLE);
    assert(cuModuleUnload(NULL) == CUDA_ERROR_INVALID_HANDLE);
    OK(cuModuleGetFunction(&function, m1, "dimensions"));
    OK(cuModuleGetFunction(&function, m3, "dimensions"));
    assert(cuModuleGetFunction(&function, (CUmodule)(uintptr_t)1, "dimensions") ==
           CUDA_ERROR_INVALID_HANDLE);
    OK(cuModuleUnload(m1));
    OK(cuModuleUnload(m3));

    CUstream s1, s2, s3;
    OK(cuStreamCreate(&s1, 0));
    OK(cuStreamCreate(&s2, 0));
    OK(cuStreamCreate(&s3, 0));
    OK(cuStreamDestroy(s2));
    assert(cuStreamDestroy(s2) == CUDA_ERROR_INVALID_HANDLE);
    assert(cuStreamDestroy((CUstream)(uintptr_t)1) == CUDA_ERROR_INVALID_HANDLE);
    assert(cuStreamDestroy(NULL) == CUDA_ERROR_INVALID_HANDLE);
    OK(cuStreamSynchronize(s1));
    OK(cuStreamSynchronize(s3));
    assert(cuStreamSynchronize((CUstream)(uintptr_t)1) == CUDA_ERROR_INVALID_HANDLE);

    CUevent e1, e2, e3;
    OK(cuEventCreate(&e1, 0));
    OK(cuEventCreate(&e2, 0));
    OK(cuEventCreate(&e3, 0));
    OK(cuEventDestroy(e2));
    assert(cuEventDestroy(e2) == CUDA_ERROR_INVALID_HANDLE);
    assert(cuEventDestroy((CUevent)(uintptr_t)1) == CUDA_ERROR_INVALID_HANDLE);
    assert(cuEventDestroy(NULL) == CUDA_ERROR_INVALID_HANDLE);
    OK(cuEventSynchronize(e1));
    OK(cuEventSynchronize(e3));
    assert(cuEventSynchronize((CUevent)(uintptr_t)1) == CUDA_ERROR_INVALID_HANDLE);

    CUgraph g1, g2, g3;
    CUgraphExec x1, x2, x3, extra;
    CUgraph* graphs[] = {&g1, &g2, &g3};
    for (unsigned i = 0; i < 3; i++) {
        OK(cuStreamBeginCapture(s1, CU_STREAM_CAPTURE_MODE_RELAXED));
        OK(cuStreamEndCapture(s1, graphs[i]));
    }
    OK(cuGraphInstantiate(&x1, g1, 0));
    OK(cuGraphInstantiate(&x2, g2, 0));
    OK(cuGraphInstantiate(&x3, g3, 0));
    OK(cuGraphExecDestroy(x2));
    assert(cuGraphExecDestroy(x2) == CUDA_ERROR_INVALID_HANDLE);
    assert(cuGraphExecDestroy((CUgraphExec)(uintptr_t)1) == CUDA_ERROR_INVALID_HANDLE);
    assert(cuGraphExecDestroy(NULL) == CUDA_ERROR_INVALID_HANDLE);
    OK(cuGraphLaunch(x1, NULL));
    OK(cuGraphLaunch(x3, NULL));
    assert(cuGraphLaunch(x2, NULL) == CUDA_ERROR_INVALID_HANDLE);
    OK(cuGraphDestroy(g2));
    assert(cuGraphDestroy(g2) == CUDA_ERROR_INVALID_HANDLE);
    assert(cuGraphDestroy((CUgraph)(uintptr_t)1) == CUDA_ERROR_INVALID_HANDLE);
    assert(cuGraphDestroy(NULL) == CUDA_ERROR_INVALID_HANDLE);
    assert(cuGraphInstantiate(&extra, g2, 0) == CUDA_ERROR_INVALID_HANDLE);
    assert(cuGraphInstantiate(&extra, (CUgraph)(uintptr_t)1, 0) == CUDA_ERROR_INVALID_HANDLE);
    OK(cuGraphInstantiate(&extra, g1, 0));
    OK(cuGraphExecDestroy(extra));
    OK(cuGraphInstantiate(&extra, g3, 0));
    OK(cuGraphExecDestroy(extra));
    OK(cuGraphDestroy(g1));
    OK(cuGraphDestroy(g3));
    OK(cuGraphExecDestroy(x1));
    OK(cuGraphExecDestroy(x3));

    CUdeviceptr p1, p2, p3;
    OK(cuMemAlloc(&p1, 64));
    OK(cuMemAlloc(&p2, 64));
    OK(cuMemAlloc(&p3, 64));
    OK(cuMemFree(p2));
    assert(cuMemFree(p2) == CUDA_ERROR_INVALID_VALUE);
    assert(cuMemFree((CUdeviceptr)1) == CUDA_ERROR_INVALID_VALUE);
    OK(cuMemsetD8(p1, 0x11, 64));
    OK(cuMemsetD8(p3, 0x33, 64));
    uint8_t bytes[64];
    OK(cuMemcpyDtoH(bytes, p1, sizeof(bytes)));
    assert(bytes[0] == 0x11 && bytes[63] == 0x11);
    OK(cuMemcpyDtoH(bytes, p3, sizeof(bytes)));
    assert(bytes[0] == 0x33 && bytes[63] == 0x33);
    OK(cuMemFree(p1));
    OK(cuMemFree(p3));

    OK(cuStreamDestroy(s1));
    OK(cuStreamDestroy(s3));
    OK(cuEventDestroy(e1));
    OK(cuEventDestroy(e3));
}

static void check_clusters(CUmodule module) {
    CUfunction fixed, dynamic;
    CUdeviceptr out;
    uint32_t first[4];
    OK(cuModuleGetFunction(&fixed, module, "fixed_cluster"));
    OK(cuModuleGetFunction(&dynamic, module, "dynamic_cluster"));
    OK(cuMemAlloc(&out, 8 * sizeof(first)));
    void* args[] = {&out};
    CUlaunchAttribute attr = {
        .id = CU_LAUNCH_ATTRIBUTE_CLUSTER_DIMENSION,
        .value.clusterDim = {2, 2, 1},
    };
    CUlaunchConfig cfg = {4, 2, 1, 1, 1, 1, 0, NULL, &attr, 1};
    OK(cuLaunchKernelEx(&cfg, fixed, args, NULL));
    OK(cuLaunchKernelEx(&cfg, dynamic, args, NULL));
    attr.value.clusterDim.x = 4;
    assert(cuLaunchKernelEx(&cfg, dynamic, args, NULL) == CUDA_ERROR_INVALID_VALUE);
    attr.value.clusterDim.y = 1;
    /* Same number of CTAs, different shape. */
    assert(cuLaunchKernelEx(&cfg, fixed, args, NULL) == CUDA_ERROR_INVALID_VALUE);
    attr.value.clusterDim.x = 1;
    OK(cuLaunchKernelEx(&cfg, dynamic, args, NULL));
    OK(cuMemcpyDtoH(first, out, sizeof(first)));
    assert(first[0] == 1 && first[2] == 1);
    cfg.numAttrs = 0;
    assert(cuLaunchKernelEx(&cfg, dynamic, args, NULL) == CUDA_ERROR_INVALID_VALUE);
    cfg.gridDimX = 3;
    assert(cuLaunchKernelEx(&cfg, fixed, args, NULL) == CUDA_ERROR_INVALID_VALUE);
    OK(cuMemFree(out));
}

static void check_allocation_ranges(void) {
    /* Interleave CPU-mapped addresses with increasing device addresses,
     * growing the index and removing entries from the middle. */
    enum { COUNT = 64,
           BYTES = 256 };
    CUdeviceptr ptr[COUNT];
    CUmemLocation host = {CU_MEM_LOCATION_TYPE_HOST, 0};
    for (unsigned i = 0; i < COUNT; i++) {
        if (i % 3 == 0) {
            OK(cuMemAllocManaged(&ptr[i], BYTES, CU_MEM_ATTACH_GLOBAL));
        } else {
            OK(cuMemAlloc(&ptr[i], BYTES));
        }
        OK(cuMemcpyHtoD(ptr[i] + BYTES - sizeof(i), &i, sizeof(i)));
    }
    for (unsigned i = 1; i < COUNT; i += 2) {
        OK(cuMemFree(ptr[i]));
        assert(cuMemsetD8(ptr[i], 0, 1) == CUDA_ERROR_INVALID_VALUE);
    }
    for (unsigned i = 0; i < COUNT; i += 2) {
        unsigned value;
        CUdeviceptr end = ptr[i] + BYTES;
        assert(cuMemFree(ptr[i] + 1) == CUDA_ERROR_INVALID_VALUE);
        assert(cuMemsetD8(end - 1, 0, 2) == CUDA_ERROR_INVALID_VALUE);
        OK(cuMemcpyDtoH(&value, end - sizeof(value), sizeof(value)));
        assert(value == i);
        if (i % 3 == 0) {
            OK(cuMemPrefetchAsync_v2(end - 1, 1, host, 0, NULL));
            assert(cuMemPrefetchAsync_v2(end - 1, 2, host, 0, NULL) == CUDA_ERROR_INVALID_VALUE);
        }
        OK(cuMemFree(ptr[i]));
    }
}

static void check_virtual_memory(void) {
    CUmemAllocationProp prop = {
        .type = CU_MEM_ALLOCATION_TYPE_PINNED,
        .location = {CU_MEM_LOCATION_TYPE_DEVICE, 0},
    };
    CUmemAccessDesc rw = {prop.location, CU_MEM_ACCESS_FLAGS_PROT_READWRITE};
    CUmemAccessDesc ro = {prop.location, CU_MEM_ACCESS_FLAGS_PROT_READ};
    size_t page, before, after, total;
    CUdeviceptr va;
    CUmemGenericAllocationHandle handle;
    cuuint64_t flags;
    OK(cuMemGetAllocationGranularity(&page, &prop, CU_MEM_ALLOC_GRANULARITY_MINIMUM));
    OK(cuMemGetInfo(&before, &total));
    OK(cuMemAddressReserve(&va, 5 * page, 2 * page, 0, 0));
    assert(va % (2 * page) == 0);
    OK(cuMemCreate(&handle, 2 * page, &prop, 0));
    assert(cuMemFree(handle) == CUDA_ERROR_INVALID_VALUE);
    assert(cuMemsetD8(handle, 0, 1) == CUDA_ERROR_INVALID_VALUE);
    CUdeviceptr alias = va + 3 * page;
    OK(cuMemMap(va, 2 * page, 0, handle, 0));
    OK(cuMemMap(alias, 2 * page, 0, handle, 0));
    assert(cuMemMap(va + page, page, 0, handle, 0) == CUDA_ERROR_INVALID_VALUE);
    assert(cuMemAddressFree(va, 5 * page) == CUDA_ERROR_INVALID_VALUE);
    assert(cuMemsetD8(va, 0, 1) == CUDA_ERROR_INVALID_VALUE);
    assert(cuMemSetAccess(va, 5 * page, &rw, 1) == CUDA_ERROR_INVALID_VALUE);
    OK(cuMemGetAccess(&flags, &prop.location, va));
    assert(flags == CU_MEM_ACCESS_FLAGS_PROT_NONE);
    OK(cuMemSetAccess(va, 2 * page, &rw, 1));
    OK(cuMemSetAccess(alias, 2 * page, &ro, 1));
    OK(cuMemSetAccess(alias, page, &rw, 1));
    OK(cuMemGetAccess(&flags, &prop.location, alias + page));
    assert(flags == CU_MEM_ACCESS_FLAGS_PROT_READ);
    OK(cuMemRelease(handle));
    assert(cuMemRelease(handle) == CUDA_ERROR_INVALID_HANDLE);
    OK(cuMemGetInfo(&after, &total));
    assert(before - after == 2 * page);
    unsigned value = 123, result = 0;
    OK(cuMemcpyHtoD(va + page - 2, &value, sizeof(value)));
    assert(cuMemsetD8(alias + page - 2, 0, sizeof(value)) == CUDA_ERROR_INVALID_VALUE);
    OK(cuMemUnmap(va, 2 * page));
    OK(cuMemcpyDtoH(&result, alias + page - 2, sizeof(result)));
    assert(result == value);
    OK(cuMemUnmap(alias, 2 * page));
    OK(cuMemAddressFree(va, 5 * page));
    OK(cuMemGetInfo(&after, &total));
    assert(before == after);
}

static void check_driver_abi(void) {
    void* fn;
    CUdriverProcAddressQueryResult status;
    OK(cuGetProcAddress_v2("cuCtxCreate", &fn, 11030, 0, &status));
    assert(!status && fn == cuCtxCreate);
    OK(cuGetProcAddress_v2("cuCtxCreate", &fn, 11040, 1, &status));
    assert(!status && fn == cuCtxCreate_v3);
    OK(cuGetProcAddress_v2("cuCtxCreate", &fn, 13050, 2, &status));
    assert(!status && fn == cuCtxCreate_v4);
    OK(cuGetProcAddress_v2("cuMemAlloc", &fn, 3000, 0, &status));
    assert(!fn && status == CU_GET_PROC_ADDRESS_VERSION_NOT_SUFFICIENT);
    OK(cuGetProcAddress_v2("cuMissing", &fn, 12080, 0, &status));
    assert(!fn && status == CU_GET_PROC_ADDRESS_SYMBOL_NOT_FOUND);
    assert(cuGetProcAddress_v2("cuInit", &fn, 99999, 0, NULL) == CUDA_ERROR_INVALID_VALUE);
    OK(cuGetProcAddress("cuMemAlloc", &fn, 12000, 0));
    assert(fn == cuMemAlloc);
    CUcontext ctx;
    CUctxCreateParams params = {.numExecAffinityParams = 1};
    assert(cuCtxCreate_v4(&ctx, &params, 0, 0) == CUDA_ERROR_INVALID_VALUE);
    OK(cuCtxCreate_v4(&ctx, NULL, 0, 0));
    OK(cuCtxSynchronize_v2(ctx));
    CUdeviceptr ptr;
    size_t before, after, total;
    OK(cuMemGetInfo(&before, &total));
    assert(cuMemAllocManaged(&ptr, 16, 0) == CUDA_ERROR_INVALID_VALUE);
    assert(cuMemAllocManaged(&ptr, 16, CU_MEM_ATTACH_HOST) == CUDA_ERROR_NOT_SUPPORTED);
    OK(cuMemAllocManaged(&ptr, 16, CU_MEM_ATTACH_GLOBAL));
    uint32_t* host = (uint32_t*)(uintptr_t)ptr;
    host[0] = 123;
    OK(cuMemcpyDtoD(ptr + 4, ptr, 4));
    assert(host[1] == 123);
    assert(cuMemsetD8(ptr + 15, 0, 2) == CUDA_ERROR_INVALID_VALUE);
    OK(cuMemGetInfo(&after, &total));
    assert(before - after == 16);
    OK(cuMemFree(ptr));
    OK(cuMemGetInfo(&after, &total));
    assert(after == before && cuMemFree(ptr) == CUDA_ERROR_INVALID_VALUE);
    OK(cuCtxDestroy(ctx));
}

int main(int argc, char** argv) {
    assert(argc == 5);
    CUcontext ctx;
    CUdevice dev;
    int value;
    assert(cuDeviceGetCount(&value) == CUDA_ERROR_NOT_INITIALIZED);
    OK(cuInit(0));
    check_driver_abi();
    OK(cuDeviceGetCount(&value));
    assert(value == 1);
    OK(cuDeviceGet(&dev, 0));
    OK(cuDeviceGetAttribute(&value, CU_DEVICE_ATTRIBUTE_WARP_SIZE, dev));
    assert(value == 32);
    OK(cuDeviceGetAttribute(&value, CU_DEVICE_ATTRIBUTE_COOPERATIVE_LAUNCH, dev));
    assert(value == 1);
    OK(cuCtxCreate(&ctx, 0, dev));
    assert(!aemu_cuda_capture_saved());
    check_allocation_ranges();
    check_virtual_memory();
    check_tensor_maps();
    check_graph_memory();
    check_handles(argv[1]);
    CUmodule a, b;
    OK(cuModuleLoad(&a, argv[1]));
    check_clusters(a);
    FILE* elf = fopen(argv[4], "rb");
    assert(elf && !fseek(elf, 0, SEEK_END));
    long span = ftell(elf);
    rewind(elf);
    void* image = malloc(span);
    assert(image && fread(image, 1, span, elf) == span);
    fclose(elf);
    OK(cuModuleLoadData(&b, image));
    OK(cuModuleUnload(b));
    OK(aemu_cuda_load(&b, image, span));
    OK(cuModuleUnload(b));
    OK(cuModuleLoad(&b, argv[4]));
    OK(cuModuleUnload(b));
    free(image);
    FILE* file = fopen(argv[2], "rb");
    assert(file && !fseek(file, 0, SEEK_END));
    long size = ftell(file);
    assert(size > 0);
    rewind(file);
    void* fat = malloc(size);
    assert(fat && fread(fat, 1, size, file) == size);
    fclose(file);
    assert(aemu_cuda_load(&b, fat, size - 1) == CUDA_ERROR_INVALID_IMAGE);
    OK(cuModuleLoadData(&b, fat));
    free(fat);

    CUstream s, t;
    CUevent begin, end;
    OK(cuStreamCreate(&s, CU_STREAM_NON_BLOCKING));
    OK(cuStreamCreate(&t, 0));
    OK(cuEventCreate(&begin, 0));
    OK(cuEventCreate(&end, 0));
    OK(cuEventRecord(begin, s));
    CUdeviceptr out, temp;
    OK(cuMemAllocAsync(&out, 32, s));
    OK(cuMemAlloc(&temp, 32));
    OK(cuMemsetD32(temp, 0x11223344, 8));
    OK(cuMemcpyDtoDAsync(out, temp, 32, s));
    OK(cuMemsetD8(out, 0, 1));
    uint32_t result;
    OK(cuMemcpyDtoH(&result, out, 4));
    assert(result == 0x11223300);
    assert(cuMemcpyHtoD(temp + 29, &result, 4) == CUDA_ERROR_INVALID_VALUE);
    assert(cuMemsetD32(temp + 1, 2, 1) == CUDA_ERROR_INVALID_VALUE);

    run(a, s, out, 1);
    OK(cuEventRecord(end, s));
    OK(cuStreamWaitEvent(t, end, 0));
    run(b, t, out, 1);
    run(a, t, out, 2);
    OK(cuStreamSynchronize(t));
    float ms;
    OK(cuEventElapsedTime(&ms, begin, end));
    assert(ms >= 0);
    CUfunction f;
    OK(cuModuleGetFunction(&f, a, "dimensions"));
    assert(cuLaunchKernel(f, 1, 1, 1, 32, 5, 1, 0, t, (void*[]){&out}, NULL) == CUDA_ERROR_INVALID_VALUE);
    OK(cuLaunchKernel(f, 1, 1, 1, 32, 4, 1, 0, t, (void*[]){&out}, NULL));
    OK(cuStreamBeginCapture(t, CU_STREAM_CAPTURE_MODE_RELAXED));
    assert(cuLaunchKernel(f, 1, 1, 1, 32, 5, 1, 0, t, (void*[]){&out}, NULL) == CUDA_ERROR_INVALID_VALUE);
    OK(cuLaunchKernel(f, 1, 1, 1, 32, 4, 1, 0, t, (void*[]){&out}, NULL));
    CUgraph validated;
    OK(cuStreamEndCapture(t, &validated));
    OK(cuGraphDestroy(validated));
    CUfunction atomic;
    OK(cuModuleGetFunction(&atomic, a, "atomics"));
    int sms, active, blocks, threads;
    OK(cuDeviceGetAttribute(&sms, CU_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT, dev));
    OK(cuDeviceGetAttribute(&blocks, CU_DEVICE_ATTRIBUTE_MAX_BLOCKS_PER_MULTIPROCESSOR, dev));
    OK(cuDeviceGetAttribute(&threads, CU_DEVICE_ATTRIBUTE_MAX_THREADS_PER_MULTIPROCESSOR, dev));
    OK(cuOccupancyMaxActiveBlocksPerMultiprocessor(&active, atomic, 128, 0));
    assert(active == blocks && threads == 2048);
    assert(sms == 8 && active * sms == 16);
    OK(cuOccupancyMaxActiveBlocksPerMultiprocessorWithFlags(&active, atomic, 1024, 0, 1));
    assert(active == 2);
    OK(cuOccupancyMaxActiveBlocksPerMultiprocessor(&active, atomic, 1025, 0));
    assert(!active);
    int optin, reserved;
    OK(cuDeviceGetAttribute(&optin, CU_DEVICE_ATTRIBUTE_MAX_SHARED_MEMORY_PER_BLOCK_OPTIN, dev));
    OK(cuDeviceGetAttribute(&reserved, CU_DEVICE_ATTRIBUTE_RESERVED_SHARED_MEMORY_PER_BLOCK, dev));
    assert(reserved == 1024 && optin + reserved == 228 * 1024);
    OK(cuOccupancyMaxActiveBlocksPerMultiprocessor(&active, atomic, 128, optin));
    assert(active == 1);
    OK(cuOccupancyMaxActiveBlocksPerMultiprocessor(&active, atomic, 128, optin + 1));
    assert(!active);
    assert(cuOccupancyMaxActiveBlocksPerMultiprocessor(&active, atomic, 0, 0) ==
           CUDA_ERROR_INVALID_VALUE);
    uint64_t input[4] = {0x40000000, 1, 7, 4}, state[4], old[4];
    OK(cuMemcpyHtoDAsync(temp, input, sizeof(input), t));
    OK(cuLaunchKernel(atomic, 1, 1, 1, 1, 1, 1, 0, t, (void*[]){&temp, &out}, NULL));
    OK(cuMemcpyDtoHAsync(state, temp, sizeof(state), t));
    OK(cuMemcpyDtoHAsync(old, out, sizeof(old), t));
    OK(cuStreamSynchronize(t));
    assert(state[0] == 0x40600000 && state[1] == 0x100000005 && state[2] == 19 && state[3] == 29);
    assert((uint32_t)old[0] == input[0] && old[1] == 1 && old[2] == 7 && old[3] == 4);
    OK(cuMemFreeAsync(out, t));
    assert(cuMemcpyDtoH(&result, out, 4) == CUDA_ERROR_INVALID_VALUE);
    assert(cuLaunchKernel(f, 1, 1, 1, 1, 1, 1, 0, t, (void*[]){&out}, NULL) == CUDA_ERROR_ILLEGAL_ADDRESS);
    /* A zero-byte asynchronous transfer must not consume the pending fault. */
    OK(cuMemcpyDtoHAsync(&result, temp, 0, t));
    assert(cuStreamSynchronize(t) == CUDA_ERROR_ILLEGAL_ADDRESS);
    OK(cuCtxSynchronize());
    OK(cuLaunchKernel(f, 1, 1, 1, 1, 1, 1, 0, t, (void*[]){&temp}, NULL));
    CUlaunchAttribute attrs[] = {
        {.id = CU_LAUNCH_ATTRIBUTE_IGNORE},
        {.id = CU_LAUNCH_ATTRIBUTE_PROGRAMMATIC_STREAM_SERIALIZATION,
         .value.programmaticStreamSerializationAllowed = 1},
    };
    CUlaunchConfig cfg = {1, 1, 1, 1, 1, 1, 0, t, NULL, 2};
    assert(cuLaunchKernelEx(&cfg, f, NULL, NULL) == CUDA_ERROR_INVALID_VALUE);
    cfg.attrs = attrs;
    OK(cuLaunchKernelEx(&cfg, f, (void*[]){&temp}, NULL));
    attrs[1] = (CUlaunchAttribute){
        .id = CU_LAUNCH_ATTRIBUTE_CLUSTER_DIMENSION,
        .value.clusterDim = {2, 1, 1},
    };
    assert(cuLaunchKernelEx(&cfg, f, (void*[]){&temp}, NULL) == CUDA_ERROR_INVALID_VALUE);
    cfg.gridDimX = 6;
    OK(cuLaunchKernelEx(&cfg, f, (void*[]){&temp}, NULL));
    uint32_t dimensions[6];
    OK(cuMemcpyDtoH(dimensions, temp, sizeof(dimensions)));
    assert(dimensions[3] == 6 && dimensions[4] == 1 && dimensions[5] == 1);
    attrs[1].value.clusterDim.x = 0;
    assert(cuLaunchKernelEx(&cfg, f, (void*[]){&temp}, NULL) == CUDA_ERROR_INVALID_VALUE);
    attrs[1].id = (CUlaunchAttributeID)99;
    assert(cuLaunchKernelEx(&cfg, f, NULL, NULL) == CUDA_ERROR_NOT_SUPPORTED);
    attrs[1].id = CU_LAUNCH_ATTRIBUTE_COOPERATIVE;
    attrs[1].value.cooperative = 1;
    cfg.gridDimX = 17;
    assert(cuLaunchKernelEx(&cfg, f, (void*[]){&temp}, NULL) ==
           CUDA_ERROR_COOPERATIVE_LAUNCH_TOO_LARGE);
    OK(cuLaunchCooperativeKernel(f, 1, 1, 1, 1, 1, 1, 0, t, (void*[]){&temp}));
    assert(cuLaunchCooperativeKernel(f, 17, 1, 1, 1, 1, 1, 0, t, (void*[]){&temp}) == CUDA_ERROR_COOPERATIVE_LAUNCH_TOO_LARGE);
    CUgraph graph;
    CUgraphExec exec, second;
    CUstreamCaptureStatus status;
    OK(cuStreamBeginCapture(t, CU_STREAM_CAPTURE_MODE_GLOBAL));
    OK(cuStreamIsCapturing(t, &status));
    assert(status == CU_STREAM_CAPTURE_STATUS_ACTIVE);
    assert(cuStreamSynchronize(t) == CUDA_ERROR_STREAM_CAPTURE_UNSUPPORTED);
    OK(cuStreamIsCapturing(t, &status));
    assert(status == CU_STREAM_CAPTURE_STATUS_INVALIDATED);
    assert(cuStreamEndCapture(t, &graph) == CUDA_ERROR_STREAM_CAPTURE_INVALIDATED && !graph);
    /* launch_info writes the 64-bit grid ID in the last word of its record. */
    OK(cuModuleGetFunction(&f, a, "launch_info"));
    OK(cuLaunchKernel(f, 1, 1, 1, 1, 1, 1, 0, t, (void*[]){&temp}, NULL));
    uint64_t id;
    OK(cuMemcpyDtoH(&id, temp + 24, sizeof(id)));
    assert(id == aemu_cuda_launches());
    OK(cuStreamBeginCapture(t, CU_STREAM_CAPTURE_MODE_RELAXED));
    uint64_t before = aemu_cuda_launches();
    CUdeviceptr ptr = temp;
    OK(cuLaunchKernel(f, 1, 1, 1, 1, 1, 1, 0, t, (void*[]){&ptr}, NULL));
    ptr = 0;
    OK(cuStreamEndCapture(t, &graph));
    assert(aemu_cuda_launches() == before);
    assert(cuGraphInstantiate(&exec, graph, 1) == CUDA_ERROR_NOT_SUPPORTED);
    OK(cuGraphInstantiate(&exec, graph, 0));
    OK(cuGraphInstantiate(&second, graph, 0));
    OK(cuGraphUpload(second, s));
    OK(cuGraphDestroy(graph));
    assert(cuGraphDestroy(graph) == CUDA_ERROR_INVALID_HANDLE);
    /* Select the second execution of a recorded graph. Graph construction
     * and the first execution must not consume this capture. */
    char selection[32];
    snprintf(selection, sizeof(selection), "%" PRIu64, before + 2);
    assert(!setenv("AEMU_B200_CAPTURE", argv[3], 1));
    assert(!setenv("AEMU_B200_GRID", selection, 1));
    OK(cuGraphLaunch(exec, s));
    assert(!aemu_cuda_capture_saved());
    OK(cuMemcpyDtoH(&id, temp + 24, sizeof(id)));
    assert(id == before + 1);
    OK(cuGraphExecDestroy(exec));
    OK(cuGraphLaunch(second, NULL));
    assert(aemu_cuda_capture_saved());
    OK(cuMemcpyDtoH(&id, temp + 24, sizeof(id)));
    assert(id == before + 2);
    assert(aemu_cuda_launches() == before + 2);

    CUmemoryPool pool;
    OK(cuDeviceGetDefaultMemPool(&pool, 0));
    OK(cuMemAllocFromPoolAsync(&out, 16, pool, t));
    assert(cuMemsetD8(out, 0, 17) == CUDA_ERROR_INVALID_VALUE);
    OK(cuMemFreeAsync(out, t));
    OK(cuMemPoolTrimTo(pool, 0));
    OK(cuMemFree(temp));
    OK(cuModuleUnload(a));
    assert(cuGraphLaunch(second, s) == CUDA_ERROR_INVALID_HANDLE);
    OK(cuGraphExecDestroy(second));
    assert(cuFuncGetParamInfo(f, 0, NULL, NULL) == CUDA_ERROR_INVALID_HANDLE);
    OK(cuModuleUnload(b));
    OK(cuEventDestroy(begin));
    OK(cuEventDestroy(end));
    OK(cuStreamDestroy(s));
    OK(cuStreamDestroy(t));
    OK(cuCtxSynchronize());
    OK(cuCtxDestroy(ctx));
    assert(!aemu_cuda_capture_saved());
    OK(cuCtxCreate(&ctx, 0, dev));
    assert(!aemu_cuda_capture_saved());
    OK(cuCtxDestroy(ctx));
    puts("CUDA modules, globals, parameters, transfers, streams, events and pool passed");
}
