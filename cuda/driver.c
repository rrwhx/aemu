/* Single-threaded CUDA context, device queries and eager stream ordering. */
#include "qemu/osdep.h"
#include "internal.h"
#include "hw/accel/b200/capture.h"
#include "qemu/bswap.h"
#include "hw/core/clock.h"

static bool initialized;
CUcontext cuda_current;
static uint64_t context_id;

/* A newly allocated context can reuse the previous context's address. */
uint64_t aemu_cuda_context_id(void) {
    return cuda_current ? context_id : 0;
}

/* The host drives the engine to completion itself, without a CPU timer. */
uint64_t machine_clock_ns(const MachineState* machine) {
    return host_monotonic_ns();
}

uint64_t machine_clock_read(const MachineState* machine) {
    return machine_clock_ns(machine);
}

CUresult cuGetErrorName(CUresult err, const char** name) {
    if (!name) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    switch (err) {
#define ERROR(id)    \
    case id:         \
        *name = #id; \
        return CUDA_SUCCESS
        ERROR(CUDA_SUCCESS);
        ERROR(CUDA_ERROR_INVALID_VALUE);
        ERROR(CUDA_ERROR_OUT_OF_MEMORY);
        ERROR(CUDA_ERROR_NOT_INITIALIZED);
        ERROR(CUDA_ERROR_INVALID_DEVICE);
        ERROR(CUDA_ERROR_INVALID_IMAGE);
        ERROR(CUDA_ERROR_INVALID_CONTEXT);
        ERROR(CUDA_ERROR_NO_BINARY_FOR_GPU);
        ERROR(CUDA_ERROR_INVALID_PTX);
        ERROR(CUDA_ERROR_FILE_NOT_FOUND);
        ERROR(CUDA_ERROR_INVALID_HANDLE);
        ERROR(CUDA_ERROR_NOT_FOUND);
        ERROR(CUDA_ERROR_ILLEGAL_ADDRESS);
        ERROR(CUDA_ERROR_LAUNCH_OUT_OF_RESOURCES);
        ERROR(CUDA_ERROR_LAUNCH_TIMEOUT);
        ERROR(CUDA_ERROR_ILLEGAL_INSTRUCTION);
        ERROR(CUDA_ERROR_LAUNCH_FAILED);
        ERROR(CUDA_ERROR_COOPERATIVE_LAUNCH_TOO_LARGE);
        ERROR(CUDA_ERROR_NOT_SUPPORTED);
        ERROR(CUDA_ERROR_STREAM_CAPTURE_UNSUPPORTED);
        ERROR(CUDA_ERROR_STREAM_CAPTURE_INVALIDATED);
        ERROR(CUDA_ERROR_STREAM_CAPTURE_MERGE);
        ERROR(CUDA_ERROR_STREAM_CAPTURE_UNMATCHED);
        ERROR(CUDA_ERROR_STREAM_CAPTURE_UNJOINED);
        ERROR(CUDA_ERROR_STREAM_CAPTURE_ISOLATION);
        ERROR(CUDA_ERROR_CAPTURED_EVENT);
#undef ERROR
    default:
        *name = "CUDA_ERROR_UNKNOWN";
        return CUDA_ERROR_INVALID_VALUE;
    }
}

CUresult cuGetErrorString(CUresult err, const char** text) {
    return cuGetErrorName(err, text);
}

CUresult cuInit(unsigned flags) {
    if (flags) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    initialized = true;
    return CUDA_SUCCESS;
}

CUresult cuDriverGetVersion(int* version) {
    if (!version) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    *version = AEMU_CUDA_DRIVER_VERSION;
    return CUDA_SUCCESS;
}

CUresult cuDeviceGetCount(int* count) {
    if (!initialized) {
        return CUDA_ERROR_NOT_INITIALIZED;
    }
    if (!count) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    *count = 1;
    return CUDA_SUCCESS;
}

CUresult cuDeviceGet(CUdevice* device, int ordinal) {
    if (!initialized) {
        return CUDA_ERROR_NOT_INITIALIZED;
    }
    if (ordinal) {
        return CUDA_ERROR_INVALID_DEVICE;
    }
    if (!device) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    *device = 0;
    return CUDA_SUCCESS;
}

CUresult cuDeviceGetName(char* name, int len, CUdevice dev) {
    if (!initialized) {
        return CUDA_ERROR_NOT_INITIALIZED;
    }
    if (!name || len < 1) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    if (dev) {
        return CUDA_ERROR_INVALID_DEVICE;
    }
    snprintf(name, len, "AEMU Blackwell SM100");
    return CUDA_SUCCESS;
}

CUresult cuDeviceTotalMem(size_t* bytes, CUdevice dev) {
    if (!initialized) {
        return CUDA_ERROR_NOT_INITIALIZED;
    }
    if (dev) {
        return CUDA_ERROR_INVALID_DEVICE;
    }
    if (!bytes) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    *bytes = MEMORY_LIMIT;
    return CUDA_SUCCESS;
}

CUresult cuDeviceGetAttribute(int* value, int attr, CUdevice dev) {
    if (!initialized) {
        return CUDA_ERROR_NOT_INITIALIZED;
    }
    if (dev) {
        return CUDA_ERROR_INVALID_DEVICE;
    }
    if (!value) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    switch (attr) {
    case 1:
    case 2:
    case 3:
        *value = MAX_WARPS * LANES;
        break;
    case CU_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT:
        *value = GB100_SMS;
        break;
    case CU_DEVICE_ATTRIBUTE_MAX_THREADS_PER_MULTIPROCESSOR:
        *value = THREADS_PER_SM;
        break;
    case CU_DEVICE_ATTRIBUTE_MAX_BLOCKS_PER_MULTIPROCESSOR:
        *value = CTAS_PER_SM;
        break;
    case 4:
        *value = 64;
        break;
    case 5:
    case 11:
        *value = INT_MAX;
        break;
    case 6:
    case 7:
        *value = 65535;
        break;
    case 8:
        *value = 48 << 10;
        break;
    case 9:
    case 12:
        *value = 65536;
        break;
    case 10:
        *value = LANES;
        break;
    case 13:
    case 36:
        *value = 1000000;
        break;
    case CU_DEVICE_ATTRIBUTE_VIRTUAL_MEMORY_MANAGEMENT_SUPPORTED:
    case CU_DEVICE_ATTRIBUTE_MANAGED_MEMORY:
    case 95:
    case 115:
    case 120:
        *value = 1;
        break;
    case 37:
        *value = 512;
        break;
    case 75:
        *value = 10;
        break;
    case 81:
        *value = AEMU_B200_MAX_SHARED;
        break;
    case CU_DEVICE_ATTRIBUTE_MAX_SHARED_MEMORY_PER_BLOCK_OPTIN:
        *value = AEMU_B200_MAX_SHARED - SM100_RESERVED_SHARED;
        break;
    case CU_DEVICE_ATTRIBUTE_RESERVED_SHARED_MEMORY_PER_BLOCK:
        *value = SM100_RESERVED_SHARED;
        break;
    /* No texture/surface resources, PCI topology, peer devices or concurrent managed access. */
    case 14:
    case 15:
    case 17 ... 35:
    case 38:
    case 40 ... 43:
    case 50:
    case 76:
    case 89:
    case 90:
    case 96:
        *value = 0;
        break;
    default:
        return CUDA_ERROR_INVALID_VALUE;
    }
    return CUDA_SUCCESS;
}

CUresult cuDeviceCanAccessPeer(int* value, CUdevice dev, CUdevice peer) {
    if (!initialized) {
        return CUDA_ERROR_NOT_INITIALIZED;
    }
    if (dev || peer) {
        return CUDA_ERROR_INVALID_DEVICE;
    }
    if (!value) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    *value = 0;
    return CUDA_SUCCESS;
}

/* A bounded subset of CUDA device vprintf. Never pass a device-supplied
 * format or address to libc. Arguments use the natural alignment of
 * their promoted type in the compiler's local parameter buffer. */
static bool device_string(void* ctx, uint64_t address, char* out, unsigned size) {
    for (unsigned i = 0; i < size; i++) {
        const uint8_t* p = cuda_map(ctx, address + i, 1, DMA_READ);
        if (!p) {
            return false;
        }
        out[i] = *p;
        if (!*p) {
            return true;
        }
    }
    return false;
}

static int device_printf(void* ctx, uint64_t address, const uint8_t* args, unsigned bytes) {
    b200_capture_abort(&((CUcontext)ctx)->engine, "device printf");
    char format[1024], line[4096];
    if (!address) {
        return -1;
    }
    if (!device_string(ctx, address, format, sizeof(format))) {
        return -2;
    }
    unsigned offset = 0, used = 0, count = 0;
    for (const char* fmt = format; *fmt; fmt++) {
        if (used == sizeof(line)) {
            return -2;
        }
        if (*fmt != '%' || *++fmt == '%') {
            line[used++] = *fmt;
            continue;
        }
        bool wide = *fmt == 'l';
        if (wide && *++fmt == 'l') {
            fmt++;
        }
        unsigned width = wide || *fmt == 'p' || *fmt == 's' || *fmt == 'f' ? 8 : 4;
        offset = ROUND_UP(offset, width);
        if (offset + width > bytes || ++count > 32) {
            return -2;
        }
        uint64_t value = ldn_le_p(args + offset, width);
        offset += width;
        char* dst = line + used;
        unsigned room = sizeof(line) - used;
        int n;
        switch (*fmt) {
        case 'd':
        case 'i':
            n = snprintf(dst, room, "%" PRId64, wide ? (int64_t)value : (int32_t)value);
            break;
        case 'u':
            n = snprintf(dst, room, "%" PRIu64, value);
            break;
        case 'x':
            n = snprintf(dst, room, "%" PRIx64, value);
            break;
        case 'X':
            n = snprintf(dst, room, "%" PRIX64, value);
            break;
        case 'p':
            n = snprintf(dst, room, "0x%" PRIx64, value);
            break;
        case 'c':
            n = snprintf(dst, room, "%c", (int)value);
            break;
        case 'f': {
            double number;
            memcpy(&number, &value, sizeof(number));
            n = snprintf(dst, room, "%f", number);
            break;
        }
        case 's':
            if (!device_string(ctx, value, dst, room)) {
                return -2;
            }
            n = strlen(dst);
            break;
        default:
            return -2;
        }
        if (n < 0 || (unsigned)n >= room) {
            return -2;
        }
        used += n;
    }
    return fwrite(line, 1, used, stdout) == used ? (int)count : -2;
}

CUresult cuCtxCreate(CUcontext* ctx, unsigned flags, CUdevice dev) {
    if (!initialized) {
        return CUDA_ERROR_NOT_INITIALIZED;
    }
    if (dev) {
        return CUDA_ERROR_INVALID_DEVICE;
    }
    if (!ctx || flags) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    if (cuda_current) {
        return CUDA_ERROR_NOT_SUPPORTED;
    }
    cuda_current = calloc(1, sizeof(*cuda_current));
    if (!cuda_current) {
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    B200* s = &cuda_current->engine;
    accel_init(&s->parent, &b200_ops, NULL, NULL);
    accel_reset(&s->parent);
    s->map_gpu = cuda_map_range;
    s->device_printf = device_printf;
    s->device_call = cuda_device_call;
    s->opaque = cuda_current;
    ++context_id;
    *ctx = cuda_current;
    return CUDA_SUCCESS;
}

CUresult cuCtxCreate_v3(CUcontext* ctx, void* affinity, int count, unsigned flags, CUdevice dev) {
    if (count < 0 || (count && !affinity)) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    if (count || affinity) {
        return CUDA_ERROR_NOT_SUPPORTED;
    }
    return cuCtxCreate(ctx, flags, dev);
}

CUresult cuCtxCreate_v4(CUcontext* ctx, CUctxCreateParams* params, unsigned flags, CUdevice dev) {
    if (params && params->cigParams) {
        return CUDA_ERROR_NOT_SUPPORTED;
    }
    return cuCtxCreate_v3(ctx, params ? params->execAffinityParams : NULL,
                          params ? params->numExecAffinityParams : 0, flags, dev);
}

CUresult cuCtxSynchronize_v2(CUcontext ctx) {
    if (ctx && ctx != cuda_current) {
        return CUDA_ERROR_INVALID_CONTEXT;
    }
    return cuCtxSynchronize();
}

CUresult cuEventElapsedTime_v2(float* ms, CUevent start, CUevent end) {
    return cuEventElapsedTime(ms, start, end);
}

CUresult cuCtxGetCurrent(CUcontext* ctx) {
    if (!initialized) {
        return CUDA_ERROR_NOT_INITIALIZED;
    }
    if (!ctx) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    *ctx = cuda_current;
    return CUDA_SUCCESS;
}

CUresult cuCtxSynchronize(void) {
    if (!cuda_current) {
        return CUDA_ERROR_INVALID_CONTEXT;
    }
    /* Execution is eager, but generated launch stubs can discard the
     * direct result. Report it once at the next synchronization too. */
    cuMemPoolTrimTo(&cuda_current->pool, cuda_current->pool.release_threshold);
    CUresult rc = cuda_current->pending_error;
    cuda_current->pending_error = CUDA_SUCCESS;
    return rc;
}

/* Eager completion is a legal serial schedule. A recorded event already
 * covers all work submitted earlier on that stream. */
CUresult cuStreamCreate(CUstream* out, unsigned flags) {
    if (!cuda_current) {
        return CUDA_ERROR_INVALID_CONTEXT;
    }
    if (!out || flags > CU_STREAM_NON_BLOCKING) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    CUstream stream = calloc(1, sizeof(*stream));
    if (!stream) {
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    stream->next = cuda_current->streams;
    cuda_current->streams = stream;
    *out = stream;
    return CUDA_SUCCESS;
}

CUresult cuda_check_stream(CUstream stream) {
    if (!cuda_current) {
        return CUDA_ERROR_INVALID_CONTEXT;
    }
    if (!stream) {
        return CUDA_SUCCESS;
    }
    return CUDA_LIST_FIND(cuda_current->streams, stream) ? CUDA_SUCCESS
                                                         : CUDA_ERROR_INVALID_HANDLE;
}

/* Query, synchronization and stream-ordered allocation are not
 * replayable commands. Invalidate all branches of the capture. */
CUresult cuStreamQuery(CUstream stream) {
    CUresult rc = cuda_check_stream(stream);
    if (!rc && stream && stream->capture.graph) {
        cuda_invalidate(stream->capture.graph);
        return CUDA_ERROR_STREAM_CAPTURE_UNSUPPORTED;
    }
    return rc;
}

CUresult cuStreamSynchronize(CUstream stream) {
    CUresult rc = cuStreamQuery(stream);
    return rc ? rc : cuCtxSynchronize();
}

CUresult cuStreamDestroy(CUstream stream) {
    if (!cuda_current || !stream || !CUDA_LIST_FIND(cuda_current->streams, stream)) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    if (stream->capture.graph) {
        cuda_abort_capture(stream);
    }
    CUDA_LIST_REMOVE(cuda_current->streams, stream);
    free(stream);
    return CUDA_SUCCESS;
}

CUresult cuEventCreate(CUevent* out, unsigned flags) {
    if (!cuda_current) {
        return CUDA_ERROR_INVALID_CONTEXT;
    }
    if (!out || flags & ~(CU_EVENT_BLOCKING_SYNC | CU_EVENT_DISABLE_TIMING)) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    CUevent e = calloc(1, sizeof(*e));
    if (!e) {
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    e->flags = flags;
    e->next = cuda_current->events;
    cuda_current->events = e;
    *out = e;
    return CUDA_SUCCESS;
}

CUresult cuEventDestroy(CUevent event) {
    if (!cuda_current || !event || !CUDA_LIST_FIND(cuda_current->events, event)) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    CUDA_LIST_REMOVE(cuda_current->events, event);
    free(event);
    return CUDA_SUCCESS;
}

static CUresult check_event(CUevent event) {
    return cuda_current && event && CUDA_LIST_FIND(cuda_current->events, event)
               ? CUDA_SUCCESS
               : CUDA_ERROR_INVALID_HANDLE;
}

CUresult cuEventQuery(CUevent event) {
    CUresult rc = check_event(event);
    return rc ? rc : event->capture.graph ? CUDA_ERROR_CAPTURED_EVENT
                                          : CUDA_SUCCESS;
}

CUresult cuEventSynchronize(CUevent event) {
    CUresult rc = cuEventQuery(event);
    return rc ? rc : cuCtxSynchronize();
}

CUresult cuStreamWaitEvent(CUstream stream, CUevent event, unsigned flags) {
    if (flags) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    CUresult rc = cuda_check_stream(stream);
    if (rc || (rc = check_event(event))) {
        return rc;
    }
    return cuda_join(stream, event);
}

CUresult cuEventRecord(CUevent event, CUstream stream) {
    CUresult rc = cuda_check_stream(stream);
    if (rc || (rc = check_event(event))) {
        return rc;
    }
    CUgraph previous = event->capture.graph;
    if (previous && (!stream || stream->capture.graph != previous)) {
        cuda_invalidate(previous);
        return CUDA_ERROR_STREAM_CAPTURE_ISOLATION;
    }
    event->capture = stream ? stream->capture : (Capture){0};
    event->stamp = event->capture.graph ? 0 : host_monotonic_ns();
    return CUDA_SUCCESS;
}

CUresult cuEventElapsedTime(float* ms, CUevent start, CUevent end) {
    if (!ms) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    if (cuEventQuery(start) || cuEventQuery(end) || !start->stamp || !end->stamp ||
        ((start->flags | end->flags) & CU_EVENT_DISABLE_TIMING)) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    *ms = ((int64_t)end->stamp - (int64_t)start->stamp) / 1e6;
    return CUDA_SUCCESS;
}

CUresult cuCtxDestroy(CUcontext ctx) {
    if (!ctx || cuda_current != ctx) {
        return CUDA_ERROR_INVALID_CONTEXT;
    }
    while (ctx->streams) {
        cuStreamDestroy(ctx->streams);
    }
    while (ctx->executables) {
        cuGraphExecDestroy(ctx->executables);
    }
    while (ctx->graphs) {
        cuGraphDestroy(ctx->graphs);
    }
    while (ctx->modules) {
        cuModuleUnload(ctx->modules);
    }
    cuda_vmm_destroy(ctx);
    while (ctx->alloc_count) {
        cuda_release(ctx->allocs[ctx->alloc_count - 1]);
    }
    free(ctx->allocs);
    cuMemPoolTrimTo(&ctx->pool, 0);
    while (ctx->events) {
        cuEventDestroy(ctx->events);
    }
    accel_cleanup(&ctx->engine.parent);
    cuda_current = NULL;
    free(ctx);
    return CUDA_SUCCESS;
}
