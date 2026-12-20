#ifndef AEMU_PL011_H
#define AEMU_PL011_H

#include "hw/char/backend.h"
#include "hw/core/ioport.h"
#include "hw/core/irq.h"

typedef struct PL011State PL011State;

/* The I/O bus owns the device after registration. */
DeviceState* pl011_register(IoBus* bus, IoSpace space, IoResource regs, CharBackend backend);

#endif
