#ifndef AEMU_HW_CORE_DMA_H
#define AEMU_HW_CORE_DMA_H

#include "hw/core/address-space.h"

/* Direction from the requesting device's point of view. */
typedef enum DMAAccess {
    DMA_READ = 1,
    DMA_WRITE = 2,
    DMA_RW = DMA_READ | DMA_WRITE,
} DMAAccess;

/* Devices use guest physical addresses. PCI gates access per function. */
typedef struct DMAAddressSpace {
    const PhysicalAddressSpace* memory;
    bool enabled;
} DMAAddressSpace;

/* A mapping borrows a single contiguous RAM span for the current access.
 * Never retain it across device callbacks or changes to the mapping. */
uint8_t* dma_map(const DMAAddressSpace* as, uint64_t addr, uint64_t len, DMAAccess access);

/* Atomics map RAM with DMA_RW. Separating address resolution from the
 * update lets a device validate a whole group before committing any lane.
 * Operands are arrays of 32-bit words, least significant word first.
 * On return value holds the old contents, even on a failed comparison. */
typedef enum DMAAtomicOp {
    DMA_ATOMIC_NONE,
    DMA_FETCH_ADD,
    DMA_SWAP,
    DMA_CAS,
} DMAAtomicOp;

static inline bool dma_atomic_supported(DMAAtomicOp op, unsigned bytes) {
    switch (op) {
    case DMA_FETCH_ADD:
        return bytes == 4 || bytes == 8;
    case DMA_SWAP:
    case DMA_CAS:
        return bytes == 4 || bytes == 8 || bytes == 16;
    default:
        return false;
    }
}

/* Scalar CAS on an already validated mapping. Return the word read. */
uint32_t dma_cmpxchg32(uint8_t* ptr, uint32_t expected, uint32_t desired);
bool dma_atomic_update(uint8_t* ptr, DMAAtomicOp op, unsigned bytes, uint32_t* value,
                       const uint32_t* compare);

/* Copies can cross adjacent RAM regions. If a later span fails,
 * earlier spans may already have been transferred. */
bool dma_read(const DMAAddressSpace* as, uint64_t addr, void* buf, uint64_t len);
bool dma_write(const DMAAddressSpace* as, uint64_t addr, const void* buf, uint64_t len);

#endif
