#ifndef AEMU_ADDRESS_SPACE_H
#define AEMU_ADDRESS_SPACE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum IoResult {
    IO_OK,
    IO_UNMAPPED,
    IO_ACCESS_ERROR,
} IoResult;

typedef struct IoResource {
    uint64_t base, size;
    unsigned irq;
    uint32_t clock_hz; /* Fixed input clock, if supplied by the board. */
} IoResource;

typedef IoResult (*ioport_read_func)(void*, uint64_t offset, unsigned size, uint64_t* value);
typedef IoResult (*ioport_write_func)(void*, uint64_t offset, uint64_t value, unsigned size);

enum {
    IO_WIDTH_1 = 1,
    IO_WIDTH_2 = 2,
    IO_WIDTH_4 = 4,
    IO_WIDTH_8 = 8,
    IO_WIDTH_ALL = IO_WIDTH_1 | IO_WIDTH_2 | IO_WIDTH_4 | IO_WIDTH_8,
};

typedef struct MemoryRegionOps {
    ioport_read_func read;
    ioport_write_func write;
    unsigned widths;
    bool unaligned;
    /* Validate device-specific rules without invoking the read or write. */
    bool (*accepts)(void* opaque, uint64_t offset, unsigned size, bool write, uint64_t value);
} MemoryRegionOps;

typedef enum MemoryRegionKind {
    MEMORY_RAM,
    MEMORY_RAM_RESERVED,
    MEMORY_ROM,
    MEMORY_MMIO,
    MEMORY_PORT,
    MEMORY_PCI_BAR,
} MemoryRegionKind;

typedef struct MemoryRegion {
    uint64_t base, size, offset; /* Address in the parent, length, offset in the target. */
    MemoryRegionKind kind;
    unsigned irq;
    const struct MemoryRegionOps* ops;
    struct DeviceState* device;
} MemoryRegion;

typedef struct PhysicalAddressSpace {
    char* backing;
    size_t size;
    MemoryRegion regions[8];
    unsigned region_count;
} PhysicalAddressSpace;

/* A section never spans a region boundary. The same bounds and offset
 * rules apply to host-backed memory, I/O windows and PCI apertures. */
typedef struct MemoryRegionSection {
    const MemoryRegion* region;
    uint64_t offset, size;
} MemoryRegionSection;

static inline bool memory_ranges_overlap(uint64_t a, uint64_t n, uint64_t b, uint64_t m) {
    return n && m && (a <= b ? b - a < n : a - b < m);
}

static inline bool memory_region_overlaps(const MemoryRegion* regions, unsigned count,
                                          uint64_t base, uint64_t size) {
    for (unsigned i = 0; i < count; i++) {
        if (memory_ranges_overlap(base, size, regions[i].base, regions[i].size)) {
            return true;
        }
    }
    return false;
}

static inline bool memory_region_section(const MemoryRegion* r, uint64_t addr,
                                         MemoryRegionSection* section) {
    uint64_t delta = addr - r->base;
    if (delta >= r->size) {
        return false;
    }
    *section = (MemoryRegionSection){r, r->offset + delta, r->size - delta};
    return true;
}

static inline bool memory_region_find(const MemoryRegion* regions, unsigned count,
                                      uint64_t addr, MemoryRegionSection* section) {
    for (unsigned i = 0; i < count; i++) {
        if (memory_region_section(&regions[i], addr, section)) {
            return true;
        }
    }
    return false;
}

/* RAM stays in a small direct-lookup bank. DMA cannot fall through into
 * device callbacks. ROM may be read by the CPU but never mapped for DMA. */
static inline uint8_t* address_space_lookup(const PhysicalAddressSpace* space,
                                            uint64_t addr, uint64_t size, bool write,
                                            uint64_t* available) {
    MemoryRegionSection section;
    if (!memory_region_find(space->regions, space->region_count, addr, &section)) {
        /* A slow split transfer may need the distance to the next RAM
         * window. Full-page translations never request this calculation. */
        if (available) {
            *available = UINT64_MAX;
            for (unsigned i = 0; i < space->region_count; i++) {
                uint64_t base = space->regions[i].base;
                if (base > addr && base - addr < *available) {
                    *available = base - addr;
                }
            }
        }
        return NULL;
    }
    if (available) {
        *available = section.size;
    }
    if (size > section.size || (write && section.region->kind == MEMORY_ROM)) {
        return NULL;
    }
    return (uint8_t*)space->backing + section.offset;
}

uint8_t* address_space_ptr(const PhysicalAddressSpace* space, uint64_t addr, uint64_t size,
                           bool write);

#endif
