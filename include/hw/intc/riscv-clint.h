#ifndef AEMU_RISCV_CLINT_H
#define AEMU_RISCV_CLINT_H

#include "hw/core/machine.h"

bool riscv_clint_init(MachineState* machine, IoResource resource);

#endif
