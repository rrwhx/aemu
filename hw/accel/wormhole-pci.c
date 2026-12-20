/* Native Wormhole B0 PCIe endpoint. The bus owns config space and BAR
 * relocation. Only offsets within each BAR reach the chip. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/accel/accelerator.h"
#include "hw/pci/pci.h"
#include "wormhole/chip.h"
#include <linux/pci_regs.h>

typedef struct WormholePCI {
    PCIDevice parent;
    WhEndpoint endpoint;
    DeviceTimer timer;
} WormholePCI;

static void reset(PCIDevice* dev) {
    WormholePCI* s = (WormholePCI*)dev;
    wh_endpoint_close(&s->endpoint);
}

static bool endpoint_msi(void* opaque, uint64_t address, uint32_t data) {
    return pci_dma_msi(opaque, address, data);
}

static void record_error(PCIDevice* dev, unsigned code) {
    uint8_t* status = dev->config + PCI_STATUS;
    uint16_t flag = code == AEMU_ACCEL_DMA_ERROR
                        ? PCI_STATUS_REC_MASTER_ABORT
                        : PCI_STATUS_SIG_TARGET_ABORT;
    stw_le_p(status, lduw_le_p(status) | flag);
}

/* PCIe tiles run autonomously until all cores and pipes are idle. */
static uint32_t run(void* opaque) {
    WormholePCI* s = opaque;
    WhRequest req = {.operation = AEMU_WH_STEP};
    WhError error = wh_transfer(s->endpoint.chip, &req, NULL, WH_STEP_BATCH);
    if (error.code) {
        record_error(&s->parent, error.code);
        return 0;
    }
    return wh_active(s->endpoint.chip) ? WH_STEP_BATCH : 0;
}

static bool access_bar(PCIDevice* dev, unsigned bar, uint64_t offset, unsigned size,
                       bool write, uint8_t* data) {
    static const uint64_t base[] = {
        [0] = AEMU_WH_BAR0,
        [2] = AEMU_WH_BAR2,
        [4] = AEMU_WH_BAR4,
    };
    WormholePCI* s = (WormholePCI*)dev;
    WhChip* chip = wh_endpoint_open(&s->endpoint, &dev->dma, endpoint_msi, dev);
    if (!chip) {
        record_error(dev, AEMU_ACCEL_NO_MEMORY);
        return false;
    }
    WhRequest req = {
        .operation = write ? AEMU_WH_BAR_WRITE : AEMU_WH_BAR_READ,
        .address = base[bar] + offset,
    };
    WhError error = wh_transfer(chip, &req, data, size);
    if (error.code) {
        record_error(dev, error.code);
        return false;
    }
    if (write && wh_active(chip)) {
        device_timer_kick(&s->timer);
    }
    return true;
}

static uint64_t read_bar(PCIDevice* dev, unsigned bar, uint64_t offset, unsigned size) {
    uint8_t data[8];
    if (!access_bar(dev, bar, offset, size, false, data)) {
        return UINT64_MAX >> (64 - 8 * size);
    }
    return ldn_le_p(data, size);
}

static void write_bar(PCIDevice* dev, unsigned bar, uint64_t offset, uint64_t value, unsigned size) {
    uint8_t data[8];
    stn_le_p(data, size, value);
    access_bar(dev, bar, offset, size, true, data);
}

bool wormhole_pci_attach(PCIBus* bus, AccelConfig config) {
    static const PCIDeviceOps ops = {
        .kind = DEVICE_WORMHOLE,
        .reset = reset,
        .destroy = reset,
        .read = read_bar,
        .write = write_bar,
    };
    PCIDevice* dev = pci_device_new(bus, sizeof(WormholePCI), &ops,
                                    AEMU_WORMHOLE_ID & 0xffff, AEMU_WORMHOLE_ID >> 16,
                                    AEMU_WH_PCI_CLASS, AEMU_WH_PCI_REVISION);
    if (!dev) {
        return false;
    }
    if (!pci_register_bar(dev, 0, AEMU_WH_BAR0_SIZE, PCI_BAR_64 | PCI_BAR_PREFETCH) ||
        !pci_register_bar(dev, 2, AEMU_WH_BAR2_SIZE, 0) ||
        !pci_register_bar(dev, 4, AEMU_WH_BAR4_SIZE, PCI_BAR_64 | PCI_BAR_PREFETCH) ||
        !pci_add_msi(dev)) {
        return pci_device_finish(dev, false);
    }
    WormholePCI* s = (WormholePCI*)dev;
    bool ok = pci_timer_init(dev, &s->timer, run, s, true);
    return pci_device_finish(dev, ok);
}
