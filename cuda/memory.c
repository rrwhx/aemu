/* GPU virtual addresses identify live allocations. Pool reuse retains
 * backing memory, while pooled allocations get fresh device addresses. */
#include "qemu/osdep.h"
#include "internal.h"
#include <sys/mman.h>

static uint64_t next_address = CUDA_ARENA;
static uint64_t arena_end = UINT64_C(1) << 48;

/* The first base above addr is both the insertion point and the right
 * edge of a lookup. Ordinary allocations append. Managed addresses can
 * arrive in either order and stay above the synthetic address arena. */
static size_t allocation_upper_bound(CUcontext ctx, CUdeviceptr addr) {
    size_t lo = 0, hi = ctx->alloc_count;
    if (hi && ctx->allocs[hi - 1]->base <= addr) {
        return hi;
    }
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (ctx->allocs[mid]->base <= addr) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

Allocation* cuda_find_allocation(CUcontext ctx, CUdeviceptr addr, size_t size) {
    size_t end = allocation_upper_bound(ctx, addr);
    if (!end) {
        return NULL;
    }
    Allocation* a = ctx->allocs[end - 1];
    return size <= a->size && addr - a->base <= a->size - size ? a : NULL;
}

uint8_t* cuda_map_range(void* opaque, uint64_t addr, unsigned size, DMAAccess access,
                        GpuMapping* range) {
    CUcontext ctx = opaque;
    if (addr < CUDA_ARENA) {
        B200* s = &ctx->engine;
        ConstantBank bank = s->grid.bank[0];
        uint64_t offset = addr - CUDA_CB0_BASE;
        if (s->parent.cmd.status != AEMU_ACCEL_BUSY || access != DMA_READ ||
            offset >= bank.size || size > bank.size - offset) {
            return NULL;
        }
        if (range) {
            *range = (GpuMapping){CUDA_CB0_BASE, s->constants, bank.size};
        }
        return s->constants + offset;
    }
    Allocation* a = cuda_find_allocation(ctx, addr, size);
    if (!a) {
        return cuda_vmm_translate(ctx, addr, size, access, range);
    }
    if (a->kind == CUDA_BACKING || (a->readonly && (access & DMA_WRITE))) {
        return NULL;
    }
    uint8_t* data = a->kind == CUDA_MANAGED ? (uint8_t*)(uintptr_t)a->base : a->data;
    if (range) {
        *range = (GpuMapping){a->base, data, a->size};
    }
    return data + (addr - a->base);
}

CUresult cuDeviceGetDefaultMemPool(CUmemoryPool* pool, CUdevice dev) {
    if (!cuda_current) {
        return CUDA_ERROR_INVALID_CONTEXT;
    }
    if (dev || !pool) {
        return dev ? CUDA_ERROR_INVALID_DEVICE : CUDA_ERROR_INVALID_VALUE;
    }
    *pool = &cuda_current->pool;
    return CUDA_SUCCESS;
}

CUresult cuMemPoolTrimTo(CUmemoryPool pool, size_t minimum) {
    if (!cuda_current || pool != &cuda_current->pool) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    while (pool->cached && pool->bytes > minimum) {
        Allocation* a = pool->cached;
        pool->cached = a->next;
        pool->bytes -= a->capacity;
        cuda_current->used -= a->capacity;
        free(a);
    }
    return CUDA_SUCCESS;
}

static CUresult pool_attribute(CUmemoryPool pool, int attr, void* value, bool set) {
    if (!cuda_current || pool != &cuda_current->pool) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    if (!value || attr != CU_MEMPOOL_ATTR_RELEASE_THRESHOLD) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    if (set) {
        memcpy(&pool->release_threshold, value, sizeof(pool->release_threshold));
    } else {
        memcpy(value, &pool->release_threshold, sizeof(pool->release_threshold));
    }
    return CUDA_SUCCESS;
}

CUresult cuMemPoolSetAttribute(CUmemoryPool pool, int attr, void* value) {
    return pool_attribute(pool, attr, value, true);
}

CUresult cuMemPoolGetAttribute(CUmemoryPool pool, int attr, void* value) {
    return pool_attribute(pool, attr, value, false);
}

/* Ordinary buffers and explicit VA reservations share a monotonically
 * increasing arena below any CPU-accessible managed mappings. */
CUdeviceptr cuda_reserve_va(size_t bytes, size_t alignment) {
    uint64_t base = ROUND_UP(next_address, alignment);
    if (base < next_address || base >= arena_end || bytes > arena_end - base) {
        return 0;
    }
    next_address = base + bytes;
    return base;
}

static bool reserve_slot(CUcontext ctx) {
    if (ctx->alloc_count < ctx->alloc_capacity) {
        return true;
    }
    enum { INITIAL_CAPACITY = 16 };
    size_t capacity = ctx->alloc_capacity ? 2 * ctx->alloc_capacity : INITIAL_CAPACITY;
    Allocation** items = reallocarray(ctx->allocs, capacity, sizeof(*items));
    if (!items) {
        return false;
    }
    ctx->allocs = items;
    ctx->alloc_capacity = capacity;
    return true;
}

Allocation* cuda_allocate(size_t bytes, CudaAllocationKind kind) {
    CUcontext ctx = cuda_current;
    CUmemoryPool pool = &ctx->pool;
    Allocation* a = NULL;
    if (!bytes || bytes > MEMORY_LIMIT || !reserve_slot(ctx)) {
        return NULL;
    }
    /* CUDA device allocations have at least 256-byte alignment. */
    CUdeviceptr base = kind == CUDA_MANAGED ? 0 : cuda_reserve_va(bytes, 256);
    if (kind != CUDA_MANAGED && !base) {
        return NULL;
    }
    if (kind == CUDA_POOLED) {
        for (Allocation** p = &pool->cached; *p; p = &(*p)->next) {
            if ((*p)->capacity >= bytes) {
                a = *p;
                *p = a->next;
                pool->bytes -= a->capacity;
                break;
            }
        }
    }
    if (!a) {
        if (bytes > MEMORY_LIMIT - ctx->used) {
            cuMemPoolTrimTo(pool, 0);
        }
        size_t inline_bytes = kind == CUDA_MANAGED ? 0 : bytes;
        if (bytes > MEMORY_LIMIT - ctx->used || !(a = calloc(1, sizeof(*a) + inline_bytes))) {
            return NULL;
        }
        if (kind == CUDA_MANAGED) {
            /* One eager CPU thread owns both views. The device may only access
             * this host pointer through the normal allocation bounds check.
             * Keep synthetic addresses below every shared mapping. */
            void* ptr = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (ptr == MAP_FAILED || (uintptr_t)ptr < next_address) {
                if (ptr != MAP_FAILED) {
                    munmap(ptr, bytes);
                }
                free(a);
                return NULL;
            }
            base = (uintptr_t)ptr;
            arena_end = MIN(arena_end, base);
        }
        ctx->used += bytes;
        a->capacity = bytes;
    }
    a->base = base;
    a->size = bytes;
    a->kind = kind;
    size_t pos = allocation_upper_bound(ctx, base);
    memmove(ctx->allocs + pos + 1, ctx->allocs + pos, (ctx->alloc_count - pos) * sizeof(*ctx->allocs));
    ctx->allocs[pos] = a;
    ctx->alloc_count++;
    return a;
}

void cuda_release(Allocation* a) {
    if (!a) {
        return;
    }
    CUcontext ctx = cuda_current;
    size_t end = allocation_upper_bound(ctx, a->base);
    assert(end && ctx->allocs[end - 1] == a);
    memmove(ctx->allocs + end - 1, ctx->allocs + end, (ctx->alloc_count - end) * sizeof(*ctx->allocs));
    ctx->alloc_count--;
    if (a->kind == CUDA_POOLED) {
        a->next = ctx->pool.cached;
        ctx->pool.cached = a;
        ctx->pool.bytes += a->capacity;
    } else {
        if (a->kind == CUDA_MANAGED) {
            munmap((void*)(uintptr_t)a->base, a->capacity);
        }
        ctx->used -= a->capacity;
        free(a);
    }
}

static CUresult alloc_user(CUdeviceptr* out, size_t bytes, CudaAllocationKind kind) {
    if (!cuda_current) {
        return CUDA_ERROR_INVALID_CONTEXT;
    }
    if (!out || !bytes) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    Allocation* a = cuda_allocate(bytes, kind);
    if (!a) {
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    *out = a->base;
    return CUDA_SUCCESS;
}

CUresult cuMemGetInfo(size_t* available, size_t* total) {
    if (!cuda_current) {
        return CUDA_ERROR_INVALID_CONTEXT;
    }
    if (!available || !total) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    *available = MEMORY_LIMIT - cuda_current->used;
    *total = MEMORY_LIMIT;
    return CUDA_SUCCESS;
}

CUresult cuMemAlloc(CUdeviceptr* out, size_t bytes) {
    return alloc_user(out, bytes, CUDA_DEVICE);
}

CUresult cuMemAllocManaged(CUdeviceptr* out, size_t bytes, unsigned flags) {
    if (flags != CU_MEM_ATTACH_GLOBAL) {
        return flags == CU_MEM_ATTACH_HOST ? CUDA_ERROR_NOT_SUPPORTED : CUDA_ERROR_INVALID_VALUE;
    }
    return alloc_user(out, bytes, CUDA_MANAGED);
}

CUresult cuMemPrefetchAsync_v2(CUdeviceptr ptr, size_t bytes, CUmemLocation location,
                               unsigned flags, CUstream stream) {
    CUresult rc = cuStreamQuery(stream);
    if (rc) {
        return rc;
    }
    if (flags || !bytes || (location.type != CU_MEM_LOCATION_TYPE_HOST && (location.type != CU_MEM_LOCATION_TYPE_DEVICE || location.id))) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    /* Managed data is already resident and coherent on the execution thread. */
    Allocation* a = cuda_find_allocation(cuda_current, ptr, bytes);
    return a && a->kind == CUDA_MANAGED ? CUDA_SUCCESS : CUDA_ERROR_INVALID_VALUE;
}

CUresult cuMemFree(CUdeviceptr addr) {
    if (!cuda_current) {
        return CUDA_ERROR_INVALID_CONTEXT;
    }
    Allocation* a = cuda_find_allocation(cuda_current, addr, 1);
    if (!a || a->base != addr || a->kind == CUDA_INTERNAL || a->kind == CUDA_BACKING) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    cuda_release(a);
    return CUDA_SUCCESS;
}

static void* device_span(CUdeviceptr addr, size_t bytes, DMAAccess access) {
    return cuda_current && bytes && bytes <= MEMORY_LIMIT ? cuda_map(cuda_current, addr, bytes, access) : NULL;
}

/* Eager execution and graph replay resolve the same device ranges.
 * Capture validates the request but does not move any data. */
CUresult cuda_memory(const CudaNode* node, bool execute) {
    if (!cuda_current) {
        return CUDA_ERROR_INVALID_CONTEXT;
    }
    if (!node->count) {
        return CUDA_SUCCESS;
    }
    bool fill = node->op == CUDA_FILL8 || node->op == CUDA_FILL32;
    size_t bytes = node->count;
    if (node->op == CUDA_FILL32) {
        if ((node->dst & 3) || bytes > MEMORY_LIMIT / 4) {
            return CUDA_ERROR_INVALID_VALUE;
        }
        bytes *= 4;
    }
    void* dst = node->op == CUDA_DTOH ? (void*)node->dst : device_span(node->dst, bytes, DMA_WRITE);
    const void* src = NULL;
    if (!fill) {
        src = node->op == CUDA_HTOD ? (const void*)node->src : device_span(node->src, bytes, DMA_READ);
    }
    if (!dst || (!fill && !src)) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    if (execute) {
        if (node->op == CUDA_FILL32) {
            for (size_t i = 0; i < node->count; i++) {
                ((uint32_t*)dst)[i] = node->value;
            }
        } else if (fill) {
            memset(dst, node->value, bytes);
        } else {
            memmove(dst, src, bytes);
        }
    }
    return CUDA_SUCCESS;
}

static CUresult submit_memory(CUstream stream, CudaOp op, uintptr_t dst, uintptr_t src,
                              size_t count, unsigned value) {
    CUresult rc = cuda_check_stream(stream);
    if (rc) {
        return rc;
    }
    CudaNode command = {.op = op, .dst = dst, .src = src, .count = count, .value = value};
    if (!stream || !stream->capture.graph) {
        return cuda_memory(&command, true);
    }
    rc = cuda_memory(&command, false);
    if (rc) {
        return rc;
    }
    CudaNode* node = malloc(sizeof(*node));
    if (!node) {
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    *node = command;
    return cuda_capture(stream, node);
}

CUresult cuMemcpyHtoDAsync(CUdeviceptr dst, const void* src, size_t bytes, CUstream stream) {
    return submit_memory(stream, CUDA_HTOD, dst, (uintptr_t)src, bytes, 0);
}

CUresult cuMemcpyDtoHAsync(void* dst, CUdeviceptr src, size_t bytes, CUstream stream) {
    return submit_memory(stream, CUDA_DTOH, (uintptr_t)dst, src, bytes, 0);
}

CUresult cuMemcpyDtoDAsync(CUdeviceptr dst, CUdeviceptr src, size_t bytes, CUstream stream) {
    return submit_memory(stream, CUDA_DTOD, dst, src, bytes, 0);
}

CUresult cuMemsetD8Async(CUdeviceptr dst, unsigned char value, size_t count, CUstream stream) {
    return submit_memory(stream, CUDA_FILL8, dst, 0, count, value);
}

CUresult cuMemsetD32Async(CUdeviceptr dst, unsigned value, size_t count, CUstream stream) {
    return submit_memory(stream, CUDA_FILL32, dst, 0, count, value);
}

CUresult cuMemcpyHtoD(CUdeviceptr dst, const void* src, size_t bytes) {
    return cuMemcpyHtoDAsync(dst, src, bytes, NULL);
}

CUresult cuMemcpyDtoH(void* dst, CUdeviceptr src, size_t bytes) {
    return cuMemcpyDtoHAsync(dst, src, bytes, NULL);
}

CUresult cuMemcpyDtoD(CUdeviceptr dst, CUdeviceptr src, size_t bytes) {
    return cuMemcpyDtoDAsync(dst, src, bytes, NULL);
}

CUresult cuMemsetD8(CUdeviceptr dst, unsigned char value, size_t count) {
    return cuMemsetD8Async(dst, value, count, NULL);
}

CUresult cuMemsetD32(CUdeviceptr dst, unsigned value, size_t count) {
    return cuMemsetD32Async(dst, value, count, NULL);
}

CUresult cuMemAllocFromPoolAsync(CUdeviceptr* out, size_t bytes, CUmemoryPool pool, CUstream stream) {
    CUresult rc = cuStreamQuery(stream);
    if (rc) {
        return rc;
    }
    return pool == &cuda_current->pool ? alloc_user(out, bytes, CUDA_POOLED) : CUDA_ERROR_INVALID_HANDLE;
}

CUresult cuMemAllocAsync(CUdeviceptr* out, size_t bytes, CUstream stream) {
    CUresult rc = cuStreamQuery(stream);
    return rc ? rc : alloc_user(out, bytes, CUDA_POOLED);
}

CUresult cuMemFreeAsync(CUdeviceptr addr, CUstream stream) {
    CUresult rc = cuStreamQuery(stream);
    return rc ? rc : cuMemFree(addr);
}
