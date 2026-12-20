#ifndef AEMU_HW_NVME_H
#define AEMU_HW_NVME_H

#include "block/block.h"

struct PCIBus;

enum { NVME_SERIAL_MAX = 20 };

/* A single PCI function presents one block backend as NSID 1. */
bool nvme_attach(struct PCIBus* bus, const BlockOptions* opts, const char* serial);

#endif
