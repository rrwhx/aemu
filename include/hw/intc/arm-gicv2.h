#ifndef AEMU_ARM_GICV2_H
#define AEMU_ARM_GICV2_H

#include <stdio.h>

#include "hw/core/ioport.h"
#include "hw/core/irq.h"

typedef struct GICv2State GICv2State;
/* The bus owns both interfaces and the optional MSI frame. */
GICv2State* gicv2_init(IoBus* bus, IoResource dist, IoResource cpu,
                       IRQState output, const IoResource* frame);
IRQState gicv2_spi(GICv2State* s, unsigned irq);
IRQState gicv2_ppi(GICv2State* s, unsigned irq);

void gicv2m_msi(void* opaque, uint64_t address, uint32_t data);

#endif
