#include "hw/core/machine.h"
#include "qemu/anon-memory.h"

#include <errno.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static bool map_span(MachineState* machine, size_t size, int prot) {
    if (!size || machine->address_space.size) {
        errno = EINVAL;
        return false;
    }
    char* ram = anon_map(size, prot);
    if (!ram) {
        return false;
    }
    machine->address_space.backing = ram;
    machine->address_space.size = size;
    machine->platform_dma = (DMAAddressSpace){
        .memory = &machine->address_space,
        .enabled = true,
    };
    return true;
}

bool machine_map_ram(MachineState* machine, uint64_t base, size_t size) {
    if (size > UINT64_MAX - base) {
        errno = EINVAL;
        return false;
    }
    if (!map_span(machine, size, PROT_READ | PROT_WRITE)) {
        return false;
    }
    machine->address_space.regions[0] = (MemoryRegion){.base = base, .size = size};
    machine->address_space.region_count = 1;
    machine->ram_size = size;
    return true;
}

bool machine_reserve_memory(MachineState* machine, size_t size) {
    return map_span(machine, size, PROT_NONE);
}

static bool map_memory_region(MachineState* machine, uint64_t base, size_t offset,
                              size_t size, MemoryRegionKind kind) {
    size_t page_size = sysconf(_SC_PAGESIZE);
    if (!size || size > UINT64_MAX - base ||
        offset % page_size || size % page_size ||
        offset > machine->address_space.size || size > machine->address_space.size - offset ||
        machine->address_space.region_count ==
            sizeof(machine->address_space.regions) / sizeof(machine->address_space.regions[0])) {
        errno = EINVAL;
        return false;
    }
    for (unsigned i = 0; i < machine->address_space.region_count; i++) {
        const MemoryRegion* range = &machine->address_space.regions[i];
        if (memory_ranges_overlap(base, size, range->base, range->size) ||
            memory_ranges_overlap(offset, size, range->offset, range->size)) {
            errno = EINVAL;
            return false;
        }
    }
    int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED;
    if (kind == MEMORY_RAM) {
        flags |= MAP_NORESERVE;
    }
    if (mmap(machine->address_space.backing + offset, size, PROT_READ | PROT_WRITE,
             flags, -1, 0) == MAP_FAILED) {
        return false;
    }
    machine->address_space.regions[machine->address_space.region_count++] = (MemoryRegion){
        .base = base,
        .size = size,
        .offset = offset,
        .kind = kind,
    };
    if (kind == MEMORY_RAM) {
        machine->ram_size += size;
    }
    return true;
}

bool machine_map_ram_range(MachineState* machine, uint64_t base, size_t offset,
                           size_t size, MemoryRegionKind kind) {
    if (kind != MEMORY_RAM && kind != MEMORY_RAM_RESERVED) {
        errno = EINVAL;
        return false;
    }
    return map_memory_region(machine, base, offset, size, kind);
}

bool machine_map_rom(MachineState* machine, uint64_t base, size_t offset,
                     size_t size, const void* image, size_t image_size) {
    if (image_size > size || (image_size && !image)) {
        errno = EINVAL;
        return false;
    }
    if (!map_memory_region(machine, base, offset, size, MEMORY_ROM)) {
        return false;
    }
    if (image_size) {
        memcpy(machine->address_space.backing + offset, image, image_size);
    }
    return true;
}

int machine_discard_region(MachineState* machine, const MemoryRegion* region) {
    return madvise(machine->address_space.backing + region->offset, region->size, MADV_DONTNEED) < 0
               ? -errno
               : 0;
}

uint8_t* address_space_ptr(const PhysicalAddressSpace* space, uint64_t addr, uint64_t size,
                           bool write) {
    return address_space_lookup(space, addr, size, write, NULL);
}

bool machine_validate_address_space(const MachineState* machine) {
    for (unsigned i = 0; i < machine->address_space.region_count; i++) {
        const MemoryRegion* mem = &machine->address_space.regions[i];
        const IoAddressMap* mmio = &machine->io.maps[IO_MMIO];
        if (memory_region_overlaps(mmio->regions, mmio->count, mem->base, mem->size)) {
            errno = EEXIST;
            return false;
        }
    }
    return true;
}
