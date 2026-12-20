#ifndef AEMU_PC_H
#define AEMU_PC_H

#include "hw/core/platform.h"

enum {
    PM_EVENT = 0x600,
    PM_CONTROL = 0x604,
    PM_TIMER = 0x608,

    PC_PCI_MMIO = 0xc0000000,
    PC_PCI_ECAM = 0xf0000000,
    PC_PCI_MMIO_SIZE = PC_PCI_ECAM - PC_PCI_MMIO,
    PC_PCI_GSI = 16,
};

extern const IoResource pc_com1;
extern const IoResource pc_platform_mmio[4];
bool pc_acpi_init(MachineState* machine, const DeviceOptions* opts);
bool pc_init(CPUState* cpu, const DeviceOptions* opts);

#endif
