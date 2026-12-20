/* Commands enter capture in a legal serial order. Events add edges
 * between streams. Once every branch has joined, that same order
 * suffices for eager replay, with no stream or event handles retained. */
#include "qemu/osdep.h"
#include "internal.h"

struct CUgraph_st {
    CUgraph next;
    CudaNode* first;
    CUstream origin;
    bool invalidated;
    unsigned refs;
    bool destroyed;
};

struct CUgraphExec_st {
    CUgraphExec next;
    CUgraph graph;
    bool device_launch, uploaded, running;
};

static bool valid_graph(CUgraph graph) {
    return cuda_current && graph && CUDA_LIST_FIND(cuda_current->graphs, graph) &&
           !graph->destroyed;
}

static void release_graph(CUgraph graph) {
    if (--graph->refs) {
        return;
    }
    CUDA_LIST_REMOVE(cuda_current->graphs, graph);
    while (graph->first) {
        CudaNode* node = graph->first;
        graph->first = node->next;
        free(node);
    }
    free(graph);
}

CUresult cuStreamBeginCapture(CUstream stream, CUstreamCaptureMode mode) {
    CUresult rc = cuda_check_stream(stream);
    if (rc) {
        return rc;
    }
    if (!stream || stream->capture.graph || (unsigned)mode > CU_STREAM_CAPTURE_MODE_RELAXED) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    CUgraph graph = calloc(1, sizeof(*graph));
    if (!graph) {
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    graph->refs = 1;
    graph->origin = stream;
    graph->next = cuda_current->graphs;
    cuda_current->graphs = graph;
    stream->capture.graph = graph;
    return CUDA_SUCCESS;
}

CUresult cuStreamIsCapturing(CUstream stream, CUstreamCaptureStatus* status) {
    CUresult rc = cuda_check_stream(stream);
    if (rc || !status) {
        return rc ? rc : CUDA_ERROR_INVALID_VALUE;
    }
    CUgraph graph = stream ? stream->capture.graph : NULL;
    *status = !graph ? CU_STREAM_CAPTURE_STATUS_NONE : graph->invalidated ? CU_STREAM_CAPTURE_STATUS_INVALIDATED
                                                                          : CU_STREAM_CAPTURE_STATUS_ACTIVE;
    return CUDA_SUCCESS;
}

void cuda_invalidate(CUgraph graph) {
    graph->invalidated = true;
}

CUresult cuda_capture(CUstream stream, CudaNode* node) {
    CUgraph graph = stream->capture.graph;
    if (graph->invalidated) {
        free(node);
        return CUDA_ERROR_STREAM_CAPTURE_INVALIDATED;
    }
    node->previous = stream->capture.last;
    node->next = graph->first;
    graph->first = stream->capture.last = node;
    return CUDA_SUCCESS;
}

CUresult cuda_join(CUstream stream, CUevent event) {
    CUgraph src = event->capture.graph;
    CUgraph dst = stream ? stream->capture.graph : NULL;
    if (!src && !dst) {
        return CUDA_SUCCESS;
    }
    if (!src || !stream) {
        cuda_invalidate(src ? src : dst);
        return CUDA_ERROR_STREAM_CAPTURE_ISOLATION;
    }
    if (dst && dst != src) {
        cuda_invalidate(src);
        cuda_invalidate(dst);
        return CUDA_ERROR_STREAM_CAPTURE_MERGE;
    }
    CudaNode* wait = calloc(1, sizeof(*wait));
    if (!wait) {
        cuda_invalidate(src);
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    stream->capture.graph = src;
    wait->op = CUDA_JOIN;
    wait->dependency = event->capture.last;
    return cuda_capture(stream, wait);
}

static void detach(CUgraph graph) {
    for (CUstream s = cuda_current->streams; s; s = s->next) {
        if (s->capture.graph == graph) {
            s->capture = (Capture){0};
        }
    }
    for (CUevent e = cuda_current->events; e; e = e->next) {
        if (e->capture.graph == graph) {
            e->capture = (Capture){0};
        }
    }
    graph->origin = NULL;
}

void cuda_abort_capture(CUstream stream) {
    CUgraph graph = stream->capture.graph;
    if (stream == graph->origin) {
        detach(graph);
        cuGraphDestroy(graph);
    } else {
        cuda_invalidate(graph);
    }
}

/* Walk backwards once. A command is joined iff the origin's final
 * node reaches it via stream order or a recorded event dependency.
 * Reverse the list for replay and discard the capture-only edges. */
static bool finish_capture(CUgraph graph) {
    CudaNode *node = graph->first, *end = graph->origin->capture.last;
    if (end) {
        end->joined = true;
    }
    bool complete = true;
    graph->first = NULL;
    while (node) {
        CudaNode* next = node->next;
        if (node->joined) {
            if (node->previous) {
                node->previous->joined = true;
            }
            if (node->dependency) {
                node->dependency->joined = true;
            }
        }
        if (node->op == CUDA_JOIN) {
            free(node);
        } else {
            complete &= node->joined;
            node->previous = node->dependency = NULL;
            node->next = graph->first;
            graph->first = node;
        }
        node = next;
    }
    return complete;
}

/* Prevent a stale function handle from aliasing another module's kernel. */
void cuda_graph_unload(CUfunction function) {
    for (CUgraph graph = cuda_current->graphs; graph; graph = graph->next) {
        for (CudaNode* node = graph->first; node; node = node->next) {
            if (node->op == CUDA_KERNEL && node->function == function) {
                node->function = NULL;
            }
        }
    }
}

CUresult cuStreamEndCapture(CUstream stream, CUgraph* out) {
    CUresult rc = cuda_check_stream(stream);
    if (rc) {
        return rc;
    }
    if (!stream || !out || !stream->capture.graph) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    CUgraph graph = stream->capture.graph;
    if (stream != graph->origin) {
        return CUDA_ERROR_STREAM_CAPTURE_UNMATCHED;
    }
    if (graph->invalidated) {
        rc = CUDA_ERROR_STREAM_CAPTURE_INVALIDATED;
    } else if (!finish_capture(graph)) {
        rc = CUDA_ERROR_STREAM_CAPTURE_UNJOINED;
    }
    detach(graph);
    if (rc) {
        *out = NULL;
        release_graph(graph);
        return rc;
    }
    *out = graph;
    return CUDA_SUCCESS;
}

CUresult cuGraphInstantiate(CUgraphExec* out, CUgraph graph, unsigned long long flags) {
    if (!valid_graph(graph)) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    if (!out) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    if (flags & ~((unsigned long long)CUDA_GRAPH_INSTANTIATE_FLAG_DEVICE_LAUNCH)) {
        return CUDA_ERROR_NOT_SUPPORTED;
    }
    bool device = flags & CUDA_GRAPH_INSTANTIATE_FLAG_DEVICE_LAUNCH;
    for (const CudaNode* n = graph->first; device && n; n = n->next) {
        if (n->op == CUDA_HTOD || n->op == CUDA_DTOH) {
            return CUDA_ERROR_NOT_SUPPORTED;
        }
    }
    CUgraphExec exec = calloc(1, sizeof(*exec));
    if (!exec) {
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    graph->refs++;
    exec->graph = graph;
    exec->device_launch = device;
    exec->next = cuda_current->executables;
    cuda_current->executables = exec;
    *out = exec;
    return CUDA_SUCCESS;
}

static CUresult prepare_graph(CUgraphExec exec, CUstream stream) {
    CUresult rc = cuStreamQuery(stream);
    if (rc) {
        return rc;
    }
    if (!exec || !CUDA_LIST_FIND(cuda_current->executables, exec)) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    if (exec->running) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    for (const CudaNode* node = exec->graph->first; node; node = node->next) {
        if (node->op == CUDA_KERNEL && !node->function) {
            return CUDA_ERROR_INVALID_HANDLE;
        }
    }
    /* Eager upload publishes the validated command list to device launches. */
    exec->uploaded = true;
    return CUDA_SUCCESS;
}

bool cuda_uploaded_graph(CUgraphExec exec) {
    return exec && CUDA_LIST_FIND(cuda_current->executables, exec) &&
           exec->device_launch && exec->uploaded && !exec->running;
}

CUresult cuGraphUpload(CUgraphExec exec, CUstream stream) {
    return prepare_graph(exec, stream);
}

CUresult cuGraphLaunch(CUgraphExec exec, CUstream stream) {
    CUresult rc = prepare_graph(exec, stream);
    if (rc) {
        return rc;
    }
    exec->running = true;
    rc = cuda_dispatch(exec->graph->first, exec->device_launch);
    exec->running = false;
    return rc;
}

CUresult cuGraphExecDestroy(CUgraphExec exec) {
    if (!cuda_current || !exec || !CUDA_LIST_FIND(cuda_current->executables, exec)) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    CUDA_LIST_REMOVE(cuda_current->executables, exec);
    release_graph(exec->graph);
    free(exec);
    return CUDA_SUCCESS;
}

CUresult cuGraphDestroy(CUgraph graph) {
    if (!valid_graph(graph)) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    graph->destroyed = true;
    release_graph(graph);
    return CUDA_SUCCESS;
}
