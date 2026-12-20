#ifndef AEMU_RISCV_IMSIC_H
#define AEMU_RISCV_IMSIC_H

#include "hw/core/machine.h"

/* One M and one S interrupt file, 255 usable message identities in each. */
enum { RISCV_IMSIC_IDS = 255,
       RISCV_IMSIC_SIZE = 4096 };

typedef struct RiscvImsic RiscvImsic;

RiscvImsic* riscv_imsic_init(MachineState* machine, IoResource m, IoResource s);
void riscv_imsic_msi(void* opaque, uint64_t address, uint32_t data);

#endif
