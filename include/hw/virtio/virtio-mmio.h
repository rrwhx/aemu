#ifndef AEMU_VIRTIO_MMIO_H
#define AEMU_VIRTIO_MMIO_H

#include "hw/core/machine.h"
#include "hw/virtio/virtio.h"

/* Consumes the initialized backend, including on registration failure. */
bool virtio_mmio_attach(MachineState* machine, IoResource resource, IRQState irq,
                        VirtioDevice device);

#endif
