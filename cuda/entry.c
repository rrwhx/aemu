/* The public Driver API uses unversioned lookup names. The requested
 * version selects a calling convention, including the argument count. */
#include "qemu/osdep.h"
#include "internal.h"

/* ABI introduction versions from CUDA 13.5 cudaTypedefs.h. Use the
 * actual exported function here, including _v2 aliases from cuda.h. */
static const struct {
    const char* name;
    int version;
    void* function;
} entries[] = {
#define ENTRY(name, version) {#name, version, name}
    ENTRY(cuCtxCreate, 3020),
    {"cuCtxCreate", 11040, cuCtxCreate_v3},
    {"cuCtxCreate", 12050, cuCtxCreate_v4},
    ENTRY(cuCtxDestroy, 4000),
    ENTRY(cuCtxGetCurrent, 4000),
    ENTRY(cuCtxSynchronize, 2000),
    {"cuCtxSynchronize", 13000, cuCtxSynchronize_v2},
    ENTRY(cuDeviceCanAccessPeer, 4000),
    ENTRY(cuDeviceGet, 2000),
    ENTRY(cuDeviceGetAttribute, 2000),
    ENTRY(cuDeviceGetCount, 2000),
    ENTRY(cuDeviceGetDefaultMemPool, 11020),
    ENTRY(cuDeviceGetName, 2000),
    ENTRY(cuDeviceTotalMem, 3020),
    ENTRY(cuDriverGetVersion, 2020),
    ENTRY(cuEventCreate, 2000),
    ENTRY(cuEventDestroy, 4000),
    ENTRY(cuEventElapsedTime, 2000),
    {"cuEventElapsedTime", 12080, cuEventElapsedTime_v2},
    ENTRY(cuEventQuery, 2000),
    ENTRY(cuEventRecord, 2000),
    ENTRY(cuEventSynchronize, 2000),
    ENTRY(cuFuncGetParamInfo, 12040),
    ENTRY(cuFuncSetAttribute, 9000),
    ENTRY(cuGetErrorName, 6000),
    ENTRY(cuGetErrorString, 6000),
    ENTRY(cuGetProcAddress, 11030),
    {"cuGetProcAddress", 12000, cuGetProcAddress_v2},
    ENTRY(cuGraphDestroy, 10000),
    ENTRY(cuGraphExecDestroy, 10000),
    ENTRY(cuGraphInstantiateWithFlags, 11040),
    ENTRY(cuGraphLaunch, 10000),
    ENTRY(cuGraphUpload, 11010),
    ENTRY(cuInit, 2000),
    ENTRY(cuLaunchCooperativeKernel, 9000),
    ENTRY(cuLaunchKernel, 4000),
    ENTRY(cuLaunchKernelEx, 11060),
    ENTRY(cuMemAddressFree, 10020),
    ENTRY(cuMemAddressReserve, 10020),
    ENTRY(cuMemCreate, 10020),
    ENTRY(cuMemGetAccess, 10020),
    ENTRY(cuMemGetAllocationGranularity, 10020),
    ENTRY(cuMemMap, 10020),
    ENTRY(cuMemRelease, 10020),
    ENTRY(cuMemSetAccess, 10020),
    ENTRY(cuMemUnmap, 10020),
    ENTRY(cuMemPoolGetAttribute, 11020),
    ENTRY(cuMemPoolSetAttribute, 11020),
    {"cuMemPrefetchAsync", 12020, cuMemPrefetchAsync_v2},
    ENTRY(cuMemAlloc, 3020),
    ENTRY(cuMemAllocAsync, 11020),
    ENTRY(cuMemAllocFromPoolAsync, 11020),
    ENTRY(cuMemAllocManaged, 6000),
    ENTRY(cuMemFree, 3020),
    ENTRY(cuMemFreeAsync, 11020),
    ENTRY(cuMemGetInfo, 3020),
    ENTRY(cuMemPoolTrimTo, 11020),
    ENTRY(cuMemcpyDtoD, 3020),
    ENTRY(cuMemcpyDtoDAsync, 3020),
    ENTRY(cuMemcpyDtoH, 3020),
    ENTRY(cuMemcpyDtoHAsync, 3020),
    ENTRY(cuMemcpyHtoD, 3020),
    ENTRY(cuMemcpyHtoDAsync, 3020),
    ENTRY(cuMemsetD32, 3020),
    ENTRY(cuMemsetD32Async, 3020),
    ENTRY(cuMemsetD8, 3020),
    ENTRY(cuMemsetD8Async, 3020),
    ENTRY(cuModuleGetFunction, 2000),
    ENTRY(cuModuleGetGlobal, 3020),
    ENTRY(cuModuleLoad, 2000),
    ENTRY(cuModuleLoadData, 2000),
    ENTRY(cuModuleLoadFatBinary, 2000),
    ENTRY(cuModuleUnload, 2000),
    ENTRY(cuOccupancyMaxActiveBlocksPerMultiprocessor, 6050),
    ENTRY(cuOccupancyMaxActiveBlocksPerMultiprocessorWithFlags, 7000),
    ENTRY(cuStreamBeginCapture, 10010),
    ENTRY(cuStreamCreate, 2000),
    ENTRY(cuStreamDestroy, 4000),
    ENTRY(cuStreamEndCapture, 10000),
    ENTRY(cuStreamIsCapturing, 10000),
    ENTRY(cuStreamQuery, 2000),
    ENTRY(cuStreamSynchronize, 2000),
    ENTRY(cuStreamWaitEvent, 3020),
    ENTRY(cuTensorMapEncodeIm2col, 12000),
    ENTRY(cuTensorMapEncodeTiled, 12000),
    ENTRY(cuTensorMapReplaceAddress, 12000),
#undef ENTRY
};

CUresult cuGetProcAddress_v2(const char* name, void** fn, int version, cuuint64_t flags,
                             CUdriverProcAddressQueryResult* status) {
    if (!name || !fn || flags > 2 || version < 0 || version > AEMU_CUDA_DRIVER_VERSION) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    /* The single host thread uses the same eager stream operations for
     * default, legacy and per-thread stream queries. */
    CUdriverProcAddressQueryResult query = CU_GET_PROC_ADDRESS_SYMBOL_NOT_FOUND;
    int best = 0;
    *fn = NULL;
    for (unsigned i = 0; i < ARRAY_SIZE(entries); i++) {
        if (strcmp(entries[i].name, name)) {
            continue;
        }
        if (!best) {
            query = CU_GET_PROC_ADDRESS_VERSION_NOT_SUFFICIENT;
        }
        if (entries[i].version <= version && entries[i].version > best) {
            *fn = entries[i].function;
            best = entries[i].version;
            query = CU_GET_PROC_ADDRESS_SUCCESS;
        }
    }
    if (status) {
        *status = query;
    }
    return CUDA_SUCCESS;
}

CUresult cuGetProcAddress(const char* name, void** fn, int version, cuuint64_t flags) {
    CUresult rc = cuGetProcAddress_v2(name, fn, version, flags, NULL);
    return rc || *fn ? rc : CUDA_ERROR_NOT_FOUND;
}
