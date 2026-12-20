#ifndef AEMU_RISCV_APLIC_H
#define AEMU_RISCV_APLIC_H

#include "hw/core/machine.h"

enum { RISCV_APLIC_SOURCES = 31,
       RISCV_APLIC_SIZE = 0x8000 };

/* Two domains, one hart. Sources start delegated to the supervisor, so
 * direct kernel boot and firmware boot can use the same device model. */
bool riscv_aplic_init(MachineState* machine, IoResource m, IoResource s,
                      IoResource m_imsic, IoResource s_imsic,
                      void (*send_msi)(void* opaque, uint64_t address, uint32_t data),
                      void* opaque, IRQState* input);

#endif
