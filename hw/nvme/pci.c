/* NVMe over PCIe. BAR0 holds the controller registers and doorbells.
 * The PCI core handles the MSI-X table and pending bits in BAR4. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/pci/pci.h"
#include "ctrl.h"
#include <linux/pci_regs.h>

typedef struct NvmePCI {
    PCIDevice parent;
    NvmeCtrl ctrl;
} NvmePCI;

static NvmeCtrl* controller(PCIDevice* dev) {
    return &((NvmePCI*)dev)->ctrl;
}

static void irq_changed(PCIDevice* dev) {
    NvmeIrqMode mode = pci_msix_enabled(dev) ? NVME_IRQ_VECTORED : pci_msi_enabled(dev) ? NVME_IRQ_MESSAGE
                                                                                        : NVME_IRQ_LINE;
    nvme_set_irq_mode(controller(dev), mode);
}

static void reset(PCIDevice* dev) {
    nvme_reset(controller(dev));
    irq_changed(dev);
}

static uint64_t read_bar(PCIDevice* dev, unsigned bar, uint64_t reg, unsigned size) {
    NvmeCtrl* s = controller(dev);
    if (bar || (reg & 3) || (size != 4 && size != 8)) {
        return 0;
    }
    return size == 8 ? PCI_REG_READ64(nvme_read32, s, reg) : nvme_read32(s, reg);
}

static void write_bar(PCIDevice* dev, unsigned bar, uint64_t reg, uint64_t value, unsigned size) {
    NvmeCtrl* s = controller(dev);
    if (bar || (reg & 3) || (size != 4 && size != 8)) {
        return;
    }
    if (size == 8) {
        PCI_REG_WRITE64(nvme_write32, s, reg, value);
    } else {
        nvme_write32(s, reg, value);
    }
}

static void destroy(PCIDevice* dev) {
    block_close(controller(dev)->disk);
}

bool nvme_attach(PCIBus* bus, const BlockOptions* opts, const char* serial) {
    static const PCIDeviceOps ops = {
        .kind = DEVICE_NVME,
        .read = read_bar,
        .write = write_bar,
        .irq_changed = irq_changed,
        .reset = reset,
        .destroy = destroy,
    };
    BlockBackend* disk = block_open(opts);
    if (!disk) {
        return false;
    }
    if (block_length(disk) < BLOCK_BYTES || block_length(disk) % BLOCK_BYTES) {
        block_close(disk);
        errno = EINVAL;
        return false;
    }
    PCIDevice* dev = pci_device_new(bus, sizeof(NvmePCI), &ops, 0x1234, 0x4e56, 0x010802, 1);
    if (!dev) {
        int error = errno;
        block_close(disk);
        errno = error;
        return false;
    }
    NvmeCtrl* s = controller(dev);
    *s = (NvmeCtrl){
        .dma = &dev->dma,
        .vid = lduw_le_p(dev->config + PCI_VENDOR_ID),
        .ssvid = lduw_le_p(dev->config + PCI_SUBSYSTEM_VENDOR_ID),
        .eui = {0x02, 0x41, 0x45, 0x4d, 0x55, 0, 0, dev->devfn},
        .disk = disk,
        .blocks = block_length(disk) / BLOCK_BYTES,
        .readonly = opts->readonly,
    };
    for (unsigned i = 0; i < ARRAY_SIZE(s->irq); i++) {
        s->irq[i] = pci_irq(dev, i);
    }
    if (serial && *serial) {
        snprintf(s->serial, sizeof(s->serial), "%s", serial);
    } else {
        snprintf(s->serial, sizeof(s->serial), "AEMU%08x", dev->devfn);
    }
    if (!pci_register_bar(dev, 0, 8192, PCI_BAR_64) ||
        !pci_register_bar(dev, 4, 4096, PCI_BAR_64) ||
        !pci_add_msi(dev) || !pci_add_msix(dev, MAX_QID + 1, 4, 0, 2048)) {
        return pci_device_finish(dev, false);
    }
    s->work = &dev->parent_obj.work;
    work_init(s->work, &dev->parent_obj.machine->events, nvme_run, s);
    return pci_device_finish(dev, true);
}
