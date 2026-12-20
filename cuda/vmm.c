/* CUDA Driver VMM: virtual reservations consume no device memory. A mapped
 * alias owns a reference to its backing and its own access permissions. */
#include "qemu/osdep.h"
#include "internal.h"

enum { VMM_GRANULE = 64 << 10 };

typedef struct CudaMapping {
    struct CudaMapping* next;
    CUdeviceptr base;
    size_t size;
    Allocation* backing;
    uint8_t access[]; /* One permission byte per mapped granule. */
} CudaMapping;

typedef struct CudaReservation {
    struct CudaReservation* next;
    CUdeviceptr base;
    size_t size;
    CudaMapping* maps;
} CudaReservation;

static bool device_location(CUmemLocation location) {
    return location.type == CU_MEM_LOCATION_TYPE_DEVICE && !location.id;
}

static bool supported_prop(const CUmemAllocationProp* prop) {
    return prop && prop->type == CU_MEM_ALLOCATION_TYPE_PINNED &&
           device_location(prop->location) && !prop->requestedHandleTypes &&
           !prop->win32HandleMetaData && !prop->allocFlags.compressionType &&
           !prop->allocFlags.gpuDirectRDMACapable && !prop->allocFlags.usage;
}

CUresult cuMemGetAllocationGranularity(size_t* size, const CUmemAllocationProp* prop, int option) {
    if (!size || !supported_prop(prop) ||
        (option != CU_MEM_ALLOC_GRANULARITY_MINIMUM && option != CU_MEM_ALLOC_GRANULARITY_RECOMMENDED)) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    *size = VMM_GRANULE;
    return CUDA_SUCCESS;
}

static CudaReservation* reservation(CUcontext ctx, CUdeviceptr address, size_t size) {
    for (CudaReservation* r = ctx->reservations; r; r = r->next) {
        if (size <= r->size && address - r->base <= r->size - size) {
            return r;
        }
    }
    return NULL;
}

CUresult cuMemAddressReserve(CUdeviceptr* address, size_t size, size_t alignment,
                             CUdeviceptr hint, cuuint64_t flags) {
    if (!cuda_current) {
        return CUDA_ERROR_INVALID_CONTEXT;
    }
    if (!address || flags || !size || size % VMM_GRANULE || hint % getpagesize() ||
        (alignment & (alignment - 1))) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    CudaReservation* r = calloc(1, sizeof(*r));
    if (!r) {
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    /* The requested address is only a hint. Use the same monotonic VA
     * allocator as ordinary device buffers. */
    r->base = cuda_reserve_va(size, MAX(alignment, VMM_GRANULE));
    if (!r->base) {
        free(r);
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    r->size = size;
    r->next = cuda_current->reservations;
    cuda_current->reservations = r;
    *address = r->base;
    return CUDA_SUCCESS;
}

CUresult cuMemAddressFree(CUdeviceptr address, size_t size) {
    if (!cuda_current) {
        return CUDA_ERROR_INVALID_CONTEXT;
    }
    CudaReservation* r = reservation(cuda_current, address, size);
    if (!r || r->size != size || r->maps) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    CUDA_LIST_REMOVE(cuda_current->reservations, r);
    free(r);
    return CUDA_SUCCESS;
}

CUresult cuMemCreate(CUmemGenericAllocationHandle* out, size_t size,
                     const CUmemAllocationProp* prop, cuuint64_t flags) {
    if (!cuda_current) {
        return CUDA_ERROR_INVALID_CONTEXT;
    }
    if (!out || flags || !supported_prop(prop) || !size || size % VMM_GRANULE) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    Allocation* a = cuda_allocate(size, CUDA_BACKING);
    if (!a) {
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    *out = a->base;
    return CUDA_SUCCESS;
}

static Allocation* backing(CUmemGenericAllocationHandle handle) {
    Allocation* a = cuda_find_allocation(cuda_current, handle, 1);
    return a && a->kind == CUDA_BACKING && a->base == handle && !a->released ? a : NULL;
}

CUresult cuMemRelease(CUmemGenericAllocationHandle handle) {
    if (!cuda_current) {
        return CUDA_ERROR_INVALID_CONTEXT;
    }
    Allocation* a = backing(handle);
    if (!a) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    a->released = true;
    if (!a->mappings) {
        cuda_release(a);
    }
    return CUDA_SUCCESS;
}

CUresult cuMemMap(CUdeviceptr address, size_t size, size_t offset,
                  CUmemGenericAllocationHandle handle, cuuint64_t flags) {
    if (!cuda_current) {
        return CUDA_ERROR_INVALID_CONTEXT;
    }
    Allocation* a = backing(handle);
    if (!a) {
        return CUDA_ERROR_INVALID_HANDLE;
    }
    CudaReservation* r = reservation(cuda_current, address, size);
    if (!r || offset || flags || !size || (address | size) % VMM_GRANULE || size > a->size) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    for (CudaMapping* m = r->maps; m; m = m->next) {
        if (address < m->base + m->size && m->base < address + size) {
            return CUDA_ERROR_INVALID_VALUE;
        }
    }
    CudaMapping* m = calloc(1, sizeof(*m) + size / VMM_GRANULE);
    if (!m) {
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    *m = (CudaMapping){.base = address, .size = size, .backing = a, .next = r->maps};
    r->maps = m;
    ++a->mappings;
    return CUDA_SUCCESS;
}

static CudaMapping* mapping(CudaReservation* r, CUdeviceptr address) {
    for (CudaMapping* m = r ? r->maps : NULL; m; m = m->next) {
        if (address - m->base < m->size) {
            return m;
        }
    }
    return NULL;
}

CUresult cuMemUnmap(CUdeviceptr address, size_t size) {
    if (!cuda_current) {
        return CUDA_ERROR_INVALID_CONTEXT;
    }
    CudaReservation* r = reservation(cuda_current, address, size);
    CudaMapping* m = mapping(r, address);
    if (!m || m->base != address || m->size != size) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    Allocation* a = m->backing;
    CUDA_LIST_REMOVE(r->maps, m);
    free(m);
    if (!--a->mappings && a->released) {
        cuda_release(a);
    }
    return CUDA_SUCCESS;
}

void cuda_vmm_destroy(CUcontext ctx) {
    while (ctx->reservations) {
        CudaReservation* r = ctx->reservations;
        while (r->maps) {
            cuMemUnmap(r->maps->base, r->maps->size);
        }
        cuMemAddressFree(r->base, r->size);
    }
}

CUresult cuMemSetAccess(CUdeviceptr address, size_t size, const CUmemAccessDesc* access, size_t count) {
    if (!cuda_current) {
        return CUDA_ERROR_INVALID_CONTEXT;
    }
    CudaReservation* r = reservation(cuda_current, address, size);
    if (!r || !size || (address | size) % VMM_GRANULE || count != 1 || !access ||
        !device_location(access->location) ||
        (access->flags != CU_MEM_ACCESS_FLAGS_PROT_NONE && access->flags != CU_MEM_ACCESS_FLAGS_PROT_READ &&
         access->flags != CU_MEM_ACCESS_FLAGS_PROT_READWRITE)) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    /* Walk twice so a hole cannot leave a partially updated range. */
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (uint64_t at = address; at < address + size;) {
            CudaMapping* m = mapping(r, at);
            if (!m) {
                return CUDA_ERROR_INVALID_VALUE;
            }
            uint64_t end = MIN(address + size, m->base + m->size);
            if (pass) {
                memset(m->access + (at - m->base) / VMM_GRANULE, access->flags, (end - at) / VMM_GRANULE);
            }
            at = end;
        }
    }
    return CUDA_SUCCESS;
}

CUresult cuMemGetAccess(cuuint64_t* flags, const CUmemLocation* location, CUdeviceptr address) {
    if (!cuda_current) {
        return CUDA_ERROR_INVALID_CONTEXT;
    }
    CudaMapping* m = mapping(reservation(cuda_current, address, 1), address);
    if (!m || !flags || !location || !device_location(*location)) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    *flags = m->access[(address - m->base) / VMM_GRANULE];
    return CUDA_SUCCESS;
}

uint8_t* cuda_vmm_translate(CUcontext ctx, uint64_t addr, unsigned size, DMAAccess access, GpuMapping* range) {
    CudaMapping* m = mapping(reservation(ctx, addr, size), addr);
    if (!m || !size || size > m->size - (addr - m->base)) {
        return NULL;
    }
    size_t offset = addr - m->base;
    size_t first = offset / VMM_GRANULE, last = (offset + size - 1) / VMM_GRANULE;
    for (size_t i = first; i <= last; ++i) {
        if ((m->access[i] & access) != access) {
            return NULL;
        }
    }
    if (range) {
        size_t start = first * VMM_GRANULE;
        *range = (GpuMapping){m->base + start, m->backing->data + start, (last - first + 1) * VMM_GRANULE};
    }
    return m->backing->data + offset;
}
