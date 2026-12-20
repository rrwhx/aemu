#ifndef AEMU_LOONGARCH_PCH_H
#define AEMU_LOONGARCH_PCH_H

#include "hw/core/machine.h"

/* The PCI-capable board uses a 64-input PCH PIC and routes the remaining
 * external interrupt vectors to the MSI doorbell. */
enum {
    LA_PIC_BASE = 0x10000000,
    LA_PIC_SIZE = 0x400,
    LA_EIO_BASE = 0x1fe01400,
    LA_EIO_SIZE = 0x900,
    LA_MSI_BASE = 0x2ff00000,
    LA_MSI_SIZE = 8,
    LA_PIC_LINES = 64,
    LA_EIO_VECTORS = 256,
    LA_HWI0 = 2,
};

typedef struct LoongArchPCH LoongArchPCH;

LoongArchPCH* loongarch_pch_init(MachineState* machine, IRQState cpu_irq);
IRQState loongarch_pch_input(LoongArchPCH* pch, unsigned pin);
void loongarch_pch_msi(void* opaque, uint64_t address, uint32_t value);
uint64_t loongarch_pch_iocsr_read(LoongArchPCH* pch, uint64_t address, unsigned size);
void loongarch_pch_iocsr_write(LoongArchPCH* pch, uint64_t address, uint64_t value, unsigned size);

#endif
