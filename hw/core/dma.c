/* Device access to guest physical RAM, independent of the bus. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/core/dma.h"

static uint8_t* dma_span(const DMAAddressSpace* as, uint64_t addr,
                         uint64_t* len, DMAAccess access) {
    if (!as->enabled || !as->memory || !*len || *len > UINT64_MAX - addr ||
        access < DMA_READ || access > DMA_RW) {
        return NULL;
    }

    /* Both directions require RAM. Never expose ROM or dispatch MMIO. */
    uint64_t available;
    uint8_t* ptr = address_space_lookup(as->memory, addr, 1, true, &available);
    if (ptr && *len > available) {
        *len = available;
    }
    return ptr;
}

uint8_t* dma_map(const DMAAddressSpace* as, uint64_t addr, uint64_t len, DMAAccess access) {
    uint64_t span = len;
    uint8_t* ptr = dma_span(as, addr, &span, access);
    return span == len ? ptr : NULL;
}

static bool dma_copy(const DMAAddressSpace* as, uint64_t addr, uint8_t* buf,
                     uint64_t len, DMAAccess access) {
    if (len > SIZE_MAX || (len && !buf)) {
        return false;
    }
    while (len) {
        uint64_t span = len;
        uint8_t* ptr = dma_span(as, addr, &span, access);
        if (!ptr) {
            return false;
        }
        if (access == DMA_READ) {
            memmove(buf, ptr, span);
        } else {
            memmove(ptr, buf, span);
        }
        addr += span;
        buf += span;
        len -= span;
    }
    return true;
}

bool dma_read(const DMAAddressSpace* as, uint64_t addr, void* buf, uint64_t len) {
    return dma_copy(as, addr, buf, len, DMA_READ);
}

bool dma_write(const DMAAddressSpace* as, uint64_t addr, const void* buf, uint64_t len) {
    return dma_copy(as, addr, (uint8_t*)buf, len, DMA_WRITE);
}

/* Guest execution, DMA and the whole update are serialized by the same
 * event loop. No host atomic instructions or alignment are required. */
uint32_t dma_cmpxchg32(uint8_t* ptr, uint32_t expected, uint32_t desired) {
    uint32_t old = ldl_le_p(ptr);
    if (old == expected) {
        stl_le_p(ptr, desired);
    }
    return old;
}

bool dma_atomic_update(uint8_t* ptr, DMAAtomicOp op, unsigned bytes, uint32_t* value,
                       const uint32_t* compare) {
    if (!ptr || !value || !dma_atomic_supported(op, bytes) || (op == DMA_CAS && !compare)) {
        return false;
    }
    if (op == DMA_CAS && bytes == sizeof(*value)) {
        uint32_t expected = *compare;
        *value = dma_cmpxchg32(ptr, expected, *value);
        return *value == expected;
    }
    uint32_t old[4] = {0};
    unsigned words = bytes / 4;
    bool update = true;
    for (unsigned i = 0; i < words; i++) {
        old[i] = ldl_le_p(ptr + 4 * i);
        if (op == DMA_CAS && old[i] != compare[i]) {
            update = false;
        }
    }
    if (op == DMA_FETCH_ADD) {
        uint64_t add = (uint64_t)old[0] + value[0];
        stl_le_p(ptr, add);
        if (words == 2) {
            stl_le_p(ptr + 4, old[1] + value[1] + (add >> 32));
        }
    } else if (update) {
        for (unsigned i = 0; i < words; i++) {
            stl_le_p(ptr + 4 * i, value[i]);
        }
    }
    memcpy(value, old, bytes);
    return update;
}
