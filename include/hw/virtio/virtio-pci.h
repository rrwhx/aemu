#ifndef AEMU_VIRTIO_PCI_H
#define AEMU_VIRTIO_PCI_H

#include "hw/pci/pci.h"
#include "hw/virtio/virtio.h"

/* Consumes the backend even if registration fails. */
bool virtio_pci_attach(PCIBus* bus, VirtioDevice device);

#endif
