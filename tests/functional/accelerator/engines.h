#ifndef AEMU_TEST_ENGINES_H
#define AEMU_TEST_ENGINES_H

#include "hw/core/machine.h"

#define TEST_DMA_BASE UINT64_C(0x180000000)

/* Keep the machine's platform DMA disabled to catch accidental bypasses. */
static inline DMAAddressSpace test_dma(MachineState* machine, void* ram, size_t size) {
    machine->address_space = (PhysicalAddressSpace){
        .backing = ram,
        .size = size,
        .regions = {{.base = TEST_DMA_BASE, .size = size}},
        .region_count = 1,
    };
    return (DMAAddressSpace){.memory = &machine->address_space, .enabled = true};
}

void check_b200(void);

#endif
