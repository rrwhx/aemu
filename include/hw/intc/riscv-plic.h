#ifndef AEMU_RISCV_PLIC_H
#define AEMU_RISCV_PLIC_H

#include "hw/core/irq.h"
#include "hw/core/ioport.h"

typedef struct PlicState PlicState;

PlicState* riscv_plic_init(IRQState machine, IRQState supervisor);
void riscv_plic_set_irq(void* opaque, int irq, int level);
extern const DeviceClass riscv_plic_io_ops;

#endif
