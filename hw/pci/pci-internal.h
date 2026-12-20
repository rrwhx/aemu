#ifndef AEMU_PCI_INTERNAL_H
#define AEMU_PCI_INTERNAL_H

#include "qemu/bswap.h"
#include "hw/pci/pci.h"
#include <linux/pci_regs.h>

enum { BAR_COUNT = PCI_BAR_COUNT,
       ROM_BAR = BAR_COUNT,
       REGION_COUNT };

typedef struct PCICapList {
    unsigned end, last;
} PCICapList;

typedef struct PCIBar {
    uint64_t size;
    unsigned flags;
    unsigned resize; /* Offset of the ReBAR control register, or zero. */
} PCIBar;

struct PCIState {
    PCIBar bar[REGION_COUNT];
    const uint8_t* rom;
    uint8_t initial[PCI_CFG_SPACE_EXP_SIZE];
    uint8_t writable[PCI_CFG_SPACE_EXP_SIZE];
    PCICapList caps, ext_caps;
    unsigned express, pm;
    unsigned msi, msix;
    unsigned vectors, msix_bar, table, pba;
    uint64_t msix_end;
    uint8_t *entries, *pending;
    bool asserted, routed;
};

struct PCIBus {
    DeviceState* host_device;
    MachineState* machine;
    PCIHostConfig host;
    PCIDevice* devices[PCI_MAX_FUNCTIONS + 1];
    unsigned count;
    unsigned intx_users[4];
    uint32_t address;
};

static inline uint32_t pci_bar_sizes(const PCIDevice* dev, unsigned control) {
    return ldl_le_p(dev->config + control - PCI_REBAR_CTRL + PCI_REBAR_CAP) >> 4;
}

static inline uint64_t pci_min_bar_size(uint32_t sizes) {
    return UINT64_C(1) << (20 + ctz32(sizes));
}

static inline uint16_t pci_command(const PCIDevice* dev) {
    return lduw_le_p(dev->config + PCI_COMMAND);
}

bool pci_config_init(PCIDevice* dev, uint16_t vendor, uint16_t device,
                     uint32_t class_code, uint8_t revision);
uint32_t pci_config_read(PCIDevice* dev, unsigned offset, unsigned size);
void pci_config_write(PCIDevice* dev, unsigned offset, uint32_t data, unsigned size);
void pci_function_reset(PCIDevice* dev);
void pci_update_access(PCIDevice* dev);
void pci_rebar_update(PCIDevice* dev, unsigned offset, unsigned size, bool reset);
void pci_irq_reset(PCIDevice* dev);
void pci_irq_update(PCIDevice* dev);
bool pci_msix_access(PCIDevice* dev, unsigned bar, uint64_t off,
                     unsigned size, uint64_t* value, bool write);

#endif
