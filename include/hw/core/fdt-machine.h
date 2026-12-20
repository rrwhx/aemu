#ifndef AEMU_FDT_MACHINE_H
#define AEMU_FDT_MACHINE_H

#include "hw/char/backend.h"
#include "hw/core/irq.h"
#include "hw/core/machine.h"
#include "hw/core/platform.h"

typedef struct EmuOptions EmuOptions;

typedef struct BootImage {
    uint64_t entry, start, end;
} BootImage;

typedef struct FdtBoard {
    PCILayout pci;
    bool (*describe_irqs)(void* fdt, uint32_t* intx, uint32_t* msi);
    unsigned phys_bits;
    const void* dtb;
    int (*configure_cpu)(void* fdt, const CPUState* cpu);
    const char* uart_compatible;
    DeviceState* (*register_uart)(IoBus*, IoSpace, IoResource, CharBackend);
    bool syscon_poweroff;
} FdtBoard;

extern const FdtBoard fdt_board;
bool board_load_kernel(CPUState* cpu, const EmuOptions* opts, BootImage* image);
bool board_init_irq(MachineState* machine, const void* dt, unsigned uart_irq, IRQState* irq,
                    PCIHostConfig* pci);

#endif
