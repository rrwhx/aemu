/* An AEMU PCI transport, deliberately separate from NVIDIA's RM/GSP ABI. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/pci/pci.h"
#include "internal.h"
#include "qemu/anon-memory.h"

typedef struct B200PCI {
    PCIDevice parent;
    B200 gpu;
    AnonMemory vram;
} B200PCI;

/* BAR2 is local storage. A DMA span must not straddle the aperture. */
static uint8_t* map_gpu_exact(void* opaque, uint64_t addr, unsigned size, DMAAccess access) {
    B200PCI* s = opaque;
    uint64_t off = addr - AEMU_B200_VRAM_BASE;
    if (off < AEMU_B200_VRAM_SIZE) {
        return anon_memory_span(&s->vram, off, size);
    }
    if (addr < AEMU_B200_VRAM_BASE && size > AEMU_B200_VRAM_BASE - addr) {
        return NULL;
    }
    return accel_dma(&s->gpu.parent, addr, size, access);
}

static uint8_t* map_gpu(void* opaque, uint64_t addr, unsigned bytes,
                        DMAAccess access, GpuMapping* range) {
    return b200_map_page(map_gpu_exact, opaque, addr, bytes, access, range);
}

static uint64_t pci_read(PCIDevice* dev, unsigned bar, uint64_t off, unsigned size) {
    B200PCI* s = (B200PCI*)dev;
    if (bar == 2) {
        return ldn_le_p(s->vram.data + off, size);
    }
    return accel_read(&s->gpu.parent, off, size);
}

static void pci_write(PCIDevice* dev, unsigned bar, uint64_t off, uint64_t val, unsigned size) {
    B200PCI* s = (B200PCI*)dev;
    if (bar == 2) {
        stn_le_p(s->vram.data + off, size, val);
    } else {
        accel_write(&s->gpu.parent, off, val, size);
    }
}

static void pci_reset(PCIDevice* dev) {
    B200PCI* s = (B200PCI*)dev;
    accel_reset(&s->gpu.parent);
    anon_memory_reset(&s->vram);
}

static void pci_destroy(PCIDevice* dev) {
    B200PCI* s = (B200PCI*)dev;
    accel_cleanup(&s->gpu.parent);
    anon_memory_destroy(&s->vram);
}

bool b200_pci_attach(PCIBus* bus, AccelConfig config) {
    static const PCIDeviceOps ops = {
        .kind = DEVICE_B200,
        .reset = pci_reset,
        .destroy = pci_destroy,
        .unaligned_bars = 1 << 2,
        .read = pci_read,
        .write = pci_write,
    };
    PCIDevice* dev = pci_device_new(bus, sizeof(B200PCI), &ops, AEMU_B200_ID & 0xffff,
                                    AEMU_B200_ID >> 16, 0x120000, 1);
    if (!dev) {
        return false;
    }
    B200PCI* s = (B200PCI*)dev;
    AccelDevice* gpu = &s->gpu.parent;
    accel_init(gpu, &b200_ops, dev->parent_obj.machine, &dev->dma);
    if (!anon_memory_init(&s->vram, AEMU_B200_VRAM_SIZE)) {
        return pci_device_finish(dev, false);
    }
    s->gpu.map_gpu = map_gpu;
    s->gpu.opaque = s;
    gpu->irq = pci_irq(dev, 0);
    bool ok = pci_register_bar(dev, 0, 4096, 0) &&
              pci_register_bar(dev, 2, AEMU_B200_VRAM_SIZE, PCI_BAR_64 | PCI_BAR_PREFETCH) &&
              pci_add_msi(dev) && pci_add_msix(dev, 1, 0, 0x800, 0x900) &&
              pci_timer_init(dev, &gpu->timer, accel_run, gpu, true);
    return pci_device_finish(dev, ok);
}
