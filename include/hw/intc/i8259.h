#ifndef AEMU_HW_I8259_H
#define AEMU_HW_I8259_H

#include "hw/core/ioport.h"
#include "hw/core/irq.h"

typedef struct I8259State {
    IRQState output;
    uint8_t base, mask, irr, isr, init, irq_levels;
    bool expect_icw4, read_isr, auto_eoi;
} I8259State;

extern const DeviceClass i8259_io_ops;
void i8259_init(I8259State* pic, IRQState output);
void i8259_set_irq(void* opaque, int irq, int level);
int i8259_acknowledge(void* opaque);
bool i8259_can_raise(const I8259State* pic, unsigned irq);

#endif
