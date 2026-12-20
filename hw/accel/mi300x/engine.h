#ifndef AEMU_MI300X_ENGINE_H
#define AEMU_MI300X_ENGINE_H

#include "hw/accel/accelerator.h"

/* The transport supplies a GPU address space. These bits match the GFX9
 * PTE, including the requirement for both permissions on atomics. */
enum { MI_EXEC = 16,
       MI_READ = 32,
       MI_WRITE = 64 };

static inline uint64_t mi_pair(uint32_t lo, uint32_t hi) {
    return lo | ((uint64_t)hi << 32);
}

/* GPU instruction fetches read system memory. Atomics need both permissions. */
static inline DMAAccess mi_dma_access(unsigned access) {
    return (access & (MI_READ | MI_EXEC) ? DMA_READ : 0) |
           (access & MI_WRITE ? DMA_WRITE : 0);
}

typedef bool MIEvent(void* opaque, uint32_t id);
typedef uint8_t* MIMap(void* opaque, uint64_t addr, size_t count, unsigned access);

/* A PM4 dispatch has already programmed these values into shader registers.
 * AQL instead reads the initial state from the AMDHSA kernel descriptor. */
typedef struct MIProgram {
    uint64_t entry;
    uint32_t group[3], grid[3], origin[3];
    uint32_t user[16], rsrc1, rsrc2;
} MIProgram;

AccelDevice* mi300x_core_new(MachineState* machine, MIMap* map, MIEvent* event, void* opaque);
bool mi300x_sdma_atomic(uint8_t* p, unsigned tc_op, uint64_t src, uint64_t cmp);
bool mi300x_complete_signal(AccelDevice* dev, uint64_t address);
void mi300x_submit(AccelDevice* dev, uint64_t packet, uint64_t queue, uint64_t index,
                   const MIProgram* program, uint32_t limit);

#endif
