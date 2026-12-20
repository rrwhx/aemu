#ifndef AEMU_PLATFORM_H
#define AEMU_PLATFORM_H

#include "block/block.h"
#include "net/backend.h"
#include "hw/core/device.h"
#include "hw/core/machine.h"
#include "hw/pci/pci.h"
#include "hw/nvme/nvme.h"

enum { PLATFORM_MMIO_SIZE = 0x1000,
       VIRTIO_9P_TAG_MAX = 63 };

typedef struct DeviceConfig {
    DeviceKind kind;
    char* path;
    bool readonly;
    union {
        AccelConfig accel;
        NetOptions net;
        struct {
            int fd; /* -1 selects a Unix socket path. */
            uint32_t cid, port;
        };
        char tag[VIRTIO_9P_TAG_MAX + 1];
        struct {
            BlockFormat format;
            bool snapshot, backing;
            char serial[NVME_SERIAL_MAX + 1];
        };
    };
} DeviceConfig;

typedef struct DeviceOptions {
    DeviceConfig mmio[PLATFORM_MAX_DEVICES];
    unsigned mmio_count;
    DeviceConfig pci[PCI_MAX_FUNCTIONS];
    unsigned pci_count;
    FILE* disk_trace;
} DeviceOptions;

bool platform_plan(MachineState* machine, const DeviceOptions* opts,
                   const IoResource* slots, unsigned capacity, PCILayout pci,
                   unsigned phys_bits);
bool platform_attach(MachineState* machine, const DeviceOptions* opts, IRQState irq,
                     PCIHostConfig* host);

#endif
