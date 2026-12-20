#ifndef AEMU_HW_BOOT_H
#define AEMU_HW_BOOT_H

#include "hw/core/boot-file.h"
#include "hw/core/ioport.h"
#include "hw/core/machine.h"
#include "hw/core/platform.h"

#include <stddef.h>
#include <stdint.h>

#define BOOT_FDT_SPACE 0x10000

/* Report a libfdt error at the board boundary. */
bool boot_fdt_check(int result);
struct FdtBoard;
bool boot_fdt_plan(MachineState* machine, const struct FdtBoard* board,
                   const DeviceOptions* devices);

/* Templates provide a memory node with two address/size cells and /chosen. */
bool boot_fdt_build(void* fdt, const struct FdtBoard* board, const MachineState* machine,
                    const char* cmdline, const DeviceOptions* devices,
                    const BootRange* initrd, const BootRange* reserved);
/* Controller nodes live under parents with two address and size cells.
 * A nonzero input phandle reuses a reference from the board template. */
int boot_fdt_irqchip(void* fdt, int parent, IoResource resource, const char* compat,
                     unsigned cells, uint32_t* phandle);
bool boot_fdt_route_irqs(void* fdt, uint32_t old_parent, uint32_t new_parent);
int boot_fdt_isa_io(const void* fdt, IoResource* resource);
int boot_fdt_mmio(const void* fdt, const char* compatible, unsigned reg, IoResource* resource);
typedef struct FdtPoweroff {
    IoResource resource;
    uint32_t mask, value;
} FdtPoweroff;

int boot_fdt_poweroff(const void* fdt, FdtPoweroff* poweroff);
bool boot_fdt_check_mmio(const IoBus* bus, IoResource resource);

#endif
