/* Device commands are submitted during a grid but run only after its last
 * warp retires. The eager schedule never re-enters an active SM interpreter. */
#include "qemu/osdep.h"
#include "internal.h"
#include "hw/accel/b200/capture.h"
#include "hw/accel/b200/sass.h"

enum {
    /* CUDA device runtime stream tokens (cuda_device_runtime_api.h). */
    CDP_TAIL = 3,
    CDP_FIRE = 4,
    GRAPH_TAIL = UINT64_C(1) << 56,
    GRAPH_FIRE = UINT64_C(2) << 56,
    /* Model bounds, independent of the per-grid SM step watchdog. */
    MAX_LAUNCH_DEPTH = 24,
    MAX_PENDING_LAUNCHES = 2048,
};

typedef struct ChildLaunch {
    struct ChildLaunch* next;
    CUgraphExec graph;
    CudaNode* kernel;
    Allocation* params;
} ChildLaunch;

typedef struct WorkQueue {
    ChildLaunch *first, *last;
} WorkQueue;

typedef struct DeviceStream {
    struct DeviceStream* next;
    uint64_t id;
} DeviceStream;

typedef struct CudaDispatch {
    CUfunction function;
    bool device_graph;
    unsigned depth;
    ChildLaunch* buffers;
    WorkQueue children, tail;
    DeviceStream* streams;
    uint64_t stream_id;
} CudaDispatch;

static void append(WorkQueue* queue, ChildLaunch* work) {
    work->next = NULL;
    if (queue->last) {
        queue->last->next = work;
    } else {
        queue->first = work;
    }
    queue->last = work;
}

static void free_work(ChildLaunch* work) {
    cuda_current->pending_launches--;
    cuda_release(work->params);
    free(work->kernel);
    free(work);
}

static CUresult enqueue_graph(CudaDispatch* d, CUgraphExec exec, uint64_t stream) {
    if (!d->device_graph || !cuda_uploaded_graph(exec)) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    if (stream != GRAPH_TAIL && stream != GRAPH_FIRE) {
        return CUDA_ERROR_NOT_SUPPORTED;
    }
    ChildLaunch* work = calloc(1, sizeof(*work));
    if (!work) {
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    work->graph = exec;
    append(stream == GRAPH_TAIL ? &d->tail : &d->children, work);
    cuda_current->pending_launches++;
    return CUDA_SUCCESS;
}

/* nvcc passes the kernel entry in R4:R5, grid and block dimensions in
 * R6..R11 and dynamic shared bytes in R12. The parent writes the packed
 * parameters via ordinary GPU stores to the returned device address. */
static CUresult parameter_buffer(CudaDispatch* d, Warp* w, unsigned lane, uint64_t* result) {
    CUfunction f;
    CUresult rc = cuda_child_function(d->function, pair(w, 4, lane), &f);
    if (rc) {
        return rc;
    }
    GridShape shape = {0};
    for (unsigned i = 0; i < ARRAY_SIZE(shape.dim); i++) {
        shape.dim[i] = reg(w, 6 + i, lane);
        shape.block[i] = reg(w, 9 + i, lane);
    }
    ChildLaunch* work = calloc(1, sizeof(*work));
    if (!work) {
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    rc = cuda_prepare_kernel(f, shape, reg(w, 12, lane), &work->kernel);
    if (rc) {
        free(work);
        return rc;
    }
    work->params = cuda_allocate(MAX(work->kernel->param_bytes, 1u), CUDA_INTERNAL);
    if (!work->params) {
        free(work->kernel);
        free(work);
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    work->next = d->buffers;
    d->buffers = work;
    cuda_current->pending_launches++;
    *result = work->params->base;
    return CUDA_SUCCESS;
}

static DeviceStream* find_stream(CudaDispatch* d, uint64_t id) {
    for (DeviceStream* stream = d->streams; stream; stream = stream->next) {
        if (stream->id == id) {
            return stream;
        }
    }
    return NULL;
}

static CUresult enqueue_kernel(CudaDispatch* d, uint64_t address, uint64_t stream) {
    if (stream && stream != CDP_TAIL && stream != CDP_FIRE && !find_stream(d, stream)) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    for (ChildLaunch** p = &d->buffers; *p; p = &(*p)->next) {
        ChildLaunch* work = *p;
        if (work->params->base == address) {
            *p = work->next;
            /* Snapshot at launch. A zero-argument kernel still received a
             * distinct token, but has no parameter bytes to copy. */
            memcpy(work->kernel->params, work->params->data, work->kernel->param_bytes);
            append(stream == CDP_TAIL ? &d->tail : &d->children, work);
            return CUDA_SUCCESS;
        }
    }
    return CUDA_ERROR_INVALID_VALUE;
}

static CUresult create_stream(CudaDispatch* d, B200* sm, unsigned lane, uint64_t addr, unsigned flags) {
    if (flags != CU_STREAM_NON_BLOCKING) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    uint64_t offset = addr - sm->context.local_window;
    uint8_t* dst = offset < B200_LOCAL_WINDOW_SIZE ? b200_local_ptr(sm, lane, offset, sizeof(uint64_t))
                                                   : cuda_map(cuda_current, addr, sizeof(uint64_t), DMA_WRITE);
    if (!dst) {
        return CUDA_ERROR_ILLEGAL_ADDRESS;
    }
    DeviceStream* stream = malloc(sizeof(*stream));
    if (!stream) {
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    stream->next = d->streams;
    stream->id = ++d->stream_id;
    d->streams = stream;
    stq_le_p(dst, stream->id);
    return CUDA_SUCCESS;
}

bool cuda_device_call(void* opaque, B200DeviceCall call, Warp* w, unsigned lane) {
    CUcontext ctx = opaque;
    CudaDispatch* d = ctx->dispatch;
    if (!d) {
        return false;
    }
    if (ctx->engine.capture) {
        b200_capture_abort(&ctx->engine, "device runtime call");
    }
    /* Device functions return an error in R4 or a buffer pointer in R4:R5.
     * The two launch calls take a handle and a stream in R4:R5 and R6:R7. */
    uint64_t arg = pair(w, 4, lane), stream = pair(w, 6, lane);
    CUresult rc = CUDA_SUCCESS;
    uint64_t address = 0;
    if ((call == B200_GRAPH_LAUNCH || call == B200_GET_PARAMETERS) &&
        (d->depth >= MAX_LAUNCH_DEPTH || ctx->pending_launches >= MAX_PENDING_LAUNCHES)) {
        rc = CUDA_ERROR_LAUNCH_OUT_OF_RESOURCES;
    } else {
        switch (call) {
        case B200_GRAPH_LAUNCH:
            rc = enqueue_graph(d, (CUgraphExec)(uintptr_t)arg, stream);
            break;
        case B200_GET_PARAMETERS:
            rc = parameter_buffer(d, w, lane, &address);
            break;
        case B200_LAUNCH_CHILD:
            rc = enqueue_kernel(d, arg, stream);
            break;
        case B200_STREAM_CREATE:
            rc = create_stream(d, &ctx->engine, lane, arg, reg(w, 6, lane));
            break;
        case B200_STREAM_DESTROY: {
            DeviceStream* item = find_stream(d, arg);
            if (!item) {
                rc = CUDA_ERROR_INVALID_HANDLE;
                break;
            }
            CUDA_LIST_REMOVE(d->streams, item);
            free(item);
            break;
        }
        case B200_GET_LAST_ERROR:
            put(w, 4, lane, w->device_error[lane]);
            w->device_error[lane] = CUDA_SUCCESS;
            return true;
        case B200_SET_LAST_ERROR:
            w->device_error[lane] = arg;
            return true;
        default:
            return false;
        }
    }
    if (rc) {
        w->device_error[lane] = rc;
    }
    if (call == B200_GET_PARAMETERS) {
        put(w, 4, lane, address);
        put(w, 5, lane, address >> 32);
    } else {
        put(w, 4, lane, rc);
    }
    return true;
}

static CUresult drain(WorkQueue* queue, CUresult rc) {
    while (queue->first) {
        ChildLaunch* work = queue->first;
        queue->first = work->next;
        if (!rc) {
            rc = work->graph ? cuGraphLaunch(work->graph, NULL) : cuda_dispatch(work->kernel, false);
        }
        free_work(work);
    }
    queue->last = NULL;
    return rc;
}

CUresult cuda_dispatch(const CudaNode* first, bool device_graph) {
    CudaDispatch* parent = cuda_current->dispatch;
    CudaDispatch d = {
        .device_graph = device_graph,
        .depth = parent ? parent->depth + 1 : 1,
        .stream_id = CDP_FIRE,
    };
    cuda_current->dispatch = &d;
    CUresult rc = CUDA_SUCCESS;
    for (const CudaNode* n = first; n && !rc; n = n->next) {
        if (n->op != CUDA_KERNEL) {
            rc = cuda_memory(n, true);
            continue;
        }
        d.function = n->function;
        rc = cuda_execute(n);
        /* Children precede the next node. Graph tails wait for all nodes. */
        rc = drain(&d.children, rc);
        if (!device_graph) {
            rc = drain(&d.tail, rc);
        }
        while (d.buffers) {
            ChildLaunch* unused = d.buffers;
            d.buffers = unused->next;
            free_work(unused);
        }
        while (d.streams) {
            DeviceStream* stream = d.streams;
            d.streams = stream->next;
            free(stream);
        }
    }
    rc = drain(&d.tail, rc);
    cuda_current->dispatch = parent;
    return rc;
}
