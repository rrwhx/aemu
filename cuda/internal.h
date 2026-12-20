#ifndef AEMU_CUDA_INTERNAL_H
#define AEMU_CUDA_INTERNAL_H

#include "aemu/cuda.h"
#include "hw/accel/b200/cubin.h"

#define AEMU_CUDA_DRIVER_VERSION 13050
#define MEMORY_LIMIT (UINT64_C(512) << 20)

/* Every context handle list is a singly linked list ending in NULL.
 * Lookup never dereferences the candidate; removal requires a live link. */
#define CUDA_LIST_FIND(head, handle)                                   \
    ({                                                                 \
        bool cuda_list_found = false;                                  \
        for (__typeof__(head) cuda_list_item = (head); cuda_list_item; \
             cuda_list_item = cuda_list_item->next) {                  \
            if (cuda_list_item == (handle)) {                          \
                cuda_list_found = true;                                \
                break;                                                 \
            }                                                          \
        }                                                              \
        cuda_list_found;                                               \
    })

#define CUDA_LIST_REMOVE(head, item)                   \
    do {                                               \
        __typeof__(head)* cuda_list_link = &(head);    \
        while (*cuda_list_link != (item)) {            \
            cuda_list_link = &(*cuda_list_link)->next; \
        }                                              \
        *cuda_list_link = (item)->next;                \
    } while (0)

typedef enum CudaAllocationKind {
    CUDA_DEVICE,
    CUDA_INTERNAL,
    CUDA_POOLED,
    CUDA_MANAGED,
    CUDA_BACKING,
} CudaAllocationKind;

typedef struct Allocation {
    struct Allocation* next; /* Only while cached in a pool. */
    uint64_t base;
    size_t size, capacity;
    CudaAllocationKind kind;
    bool readonly;
    unsigned mappings;
    bool released;
    _Alignas(16) uint8_t data[];
} Allocation;

struct CUmemoryPool_st {
    Allocation* cached;
    uint64_t release_threshold;
    size_t bytes;
};

/* Capture stores addresses, not borrowed mappings or the contents of
 * host buffers. Validate the device spans again on each graph launch. */
typedef enum CudaOp {
    CUDA_KERNEL,
    CUDA_HTOD,
    CUDA_DTOH,
    CUDA_DTOD,
    CUDA_FILL8,
    CUDA_FILL32,
    CUDA_JOIN,
} CudaOp;

typedef struct CudaNode {
    struct CudaNode* next;
    struct CudaNode *previous, *dependency; /* Temporary capture edges. */
    bool joined;
    CudaOp op;
    union {
        struct {
            CUfunction function;
            GridShape shape;
            unsigned shared, param_bytes;
        };
        struct {
            uintptr_t dst, src;
            size_t count;
            unsigned value;
        };
    };
    uint8_t params[];
} CudaNode;

typedef struct Capture {
    CUgraph graph;
    CudaNode* last;
} Capture;

struct CUstream_st {
    CUstream next;
    Capture capture;
};

struct CUevent_st {
    CUevent next;
    unsigned flags;
    uint64_t stamp;
    Capture capture;
};

struct CUctx_st {
    B200 engine;
    struct CudaDispatch* dispatch;
    unsigned pending_launches; /* Shared by all nested grids on this context. */
    bool grid_saved;
    CUresult pending_error; /* First execution failure since the last synchronization. */
    Allocation** allocs;    /* Live allocations ordered by device address. */
    size_t alloc_count, alloc_capacity;
    struct CudaReservation* reservations;
    size_t used;
    CUmodule modules;
    CUstream streams;
    CUevent events;
    CUgraph graphs;
    CUgraphExec executables;
    struct CUmemoryPool_st pool;
};

extern CUcontext cuda_current;

/* CB0 has a read-only shader alias immediately below the allocation
 * arena. Its lifetime is exactly one launch. */
#define CUDA_ARENA UINT64_C(0x100000000)
#define CUDA_CB0_BASE (CUDA_ARENA - sizeof(((B200*)0)->constants))

CUresult cuda_check_stream(CUstream stream);
CUresult cuda_dispatch(const CudaNode* first, bool device_graph);
CUresult cuda_execute(const CudaNode* node);
CUresult cuda_prepare_kernel(CUfunction f, GridShape shape, unsigned shared, CudaNode** out);
CUresult cuda_child_function(CUfunction parent, uint64_t entry, CUfunction* child);
bool cuda_device_call(void* opaque, B200DeviceCall call, Warp* w, unsigned lane);
bool cuda_uploaded_graph(CUgraphExec exec);
CUresult cuda_memory(const CudaNode* node, bool execute);
CUresult cuda_capture(CUstream stream, CudaNode* node);
CUresult cuda_join(CUstream stream, CUevent event);
void cuda_invalidate(CUgraph graph);
void cuda_abort_capture(CUstream stream);
void cuda_graph_unload(CUfunction function);

uint8_t* cuda_map_range(void* opaque, uint64_t addr, unsigned size, DMAAccess access,
                        GpuMapping* range);
static inline uint8_t* cuda_map(void* opaque, uint64_t addr, unsigned size, DMAAccess access) {
    return cuda_map_range(opaque, addr, size, access, NULL);
}
CUdeviceptr cuda_reserve_va(size_t bytes, size_t alignment);
uint8_t* cuda_vmm_translate(CUcontext ctx, uint64_t addr, unsigned size, DMAAccess access, GpuMapping* range);
void cuda_vmm_destroy(CUcontext ctx);
Allocation* cuda_allocate(size_t bytes, CudaAllocationKind kind);
Allocation* cuda_find_allocation(CUcontext ctx, CUdeviceptr addr, size_t size);
void cuda_release(Allocation* a);
typedef struct CudaImage {
    const uint8_t* data;
    size_t size; /* Bytes after decompression. */
    size_t compressed;
    unsigned codec;
} CudaImage;

CUresult cuda_copy_image(void* dst, const CudaImage* image);
CUresult cuda_load_elf(CUmodule* mod, const CudaImage* image);

#endif
