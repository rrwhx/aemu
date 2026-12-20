#include "qemu/osdep.h"
#include "hw/block/virtio-blk.h"
#include "hw/core/platform.h"
#include "hw/accel/accelerator.h"
#include "hw/virtio/virtio-mmio.h"
#include "hw/virtio/virtio-pci.h"
#include "hw/nvme/nvme.h"
#include "hw/virtio/virtio-9p.h"
#include "hw/virtio/virtio-net.h"
#include "hw/virtio/virtio-rng.h"
#include "hw/virtio/virtio-rtc.h"
#include "hw/virtio/virtio-stream.h"

static BlockOptions disk_options(MachineState* machine, const DeviceConfig* config) {
    return (BlockOptions){
        .file = config->path,
        .format = config->format,
        .readonly = config->readonly,
        .snapshot = config->snapshot,
        .backing = config->backing,
        .write_failed = &machine->disk_write_failed,
    };
}

/* A fixed slot supplies its own range and wire. PCI assigns both on the bus. */
typedef struct DeviceSlot {
    MachineState* machine;
    PCIBus* pci;
    IoResource mmio;
    IRQState irq;
    FILE* disk_trace;
} DeviceSlot;

static bool create_blk(VirtioDevice* dev, const DeviceSlot* slot, const DeviceConfig* cfg) {
    return virtio_blk_init(dev, &(VirtioBlkConfig){
                                    .disk = disk_options(slot->machine, cfg),
                                    .trace = slot->disk_trace,
                                });
}

static bool create_rng(VirtioDevice* dev, const DeviceSlot* slot, const DeviceConfig* cfg) {
    return virtio_rng_init(dev);
}

static bool create_rtc(VirtioDevice* dev, const DeviceSlot* slot, const DeviceConfig* cfg) {
    return virtio_rtc_init(dev, slot->machine);
}

static bool create_net(VirtioDevice* dev, const DeviceSlot* slot, const DeviceConfig* cfg) {
    return virtio_net_init(dev, &cfg->net);
}

static bool create_stream(VirtioDevice* dev, const DeviceSlot* slot, const DeviceConfig* cfg) {
    return virtio_stream_init(dev, cfg->kind, cfg->fd, cfg->path, cfg->cid, cfg->port);
}

static bool create_9p(VirtioDevice* dev, const DeviceSlot* slot, const DeviceConfig* cfg) {
    return virtio_9p_init(dev, cfg->path, cfg->tag, !cfg->readonly);
}

typedef struct DeviceDriver {
    bool (*virtio)(VirtioDevice*, const DeviceSlot*, const DeviceConfig*);
    bool (*disk)(PCIBus*, const BlockOptions*, const char*);
    const AccelOps* mmio;
    bool (*pci)(PCIBus*, AccelConfig);
} DeviceDriver;

static const DeviceDriver drivers[DEVICE_KIND_COUNT] = {
#define VIRTIO(kind, group, type, desc, keys, create) [DEVICE_VIRTIO_##kind] = {.virtio = create},
#define PCI_DISK(kind, type, desc, keys, attach) [DEVICE_##kind] = {.disk = attach},
#define ACCEL(kind, keys, dt, acpi, ...) [DEVICE_##kind] = {__VA_ARGS__},
#define MMIO(ops, ...) .mmio = &ops
#define PCI(attach, ...) .pci = attach
#include "hw/core/device-models.def"
#undef PCI
#undef MMIO
#undef ACCEL
#undef PCI_DISK
#undef VIRTIO
};

static bool attach_device(const DeviceSlot* slot, const DeviceConfig* config) {
    DeviceKind kind = config->kind;
    const DeviceDriver* driver = &drivers[kind];
    const char* name = device_name(kind, slot->pci ? DEVICE_BUS_PCI : DEVICE_BUS_MMIO);
    bool ok;

    if (!name) {
        fputs("unsupported device attachment\n", stderr);
        return false;
    }
    if (driver->virtio) {
        VirtioDevice dev;
        if (!driver->virtio(&dev, slot, config)) {
            if (kind == DEVICE_VIRTIO_NET && errno == ENOSYS) {
                fputs("virtio-net: the user backend requires libslirp\n", stderr);
            } else {
                perror(config->path ? config->path : name);
            }
            return false;
        }
        ok = slot->pci ? virtio_pci_attach(slot->pci, dev)
                       : virtio_mmio_attach(slot->machine, slot->mmio, slot->irq, dev);
    } else if (driver->disk) {
        BlockOptions disk = disk_options(slot->machine, config);
        ok = driver->disk(slot->pci, &disk, config->serial);
        name = config->path;
    } else if (slot->pci) {
        ok = driver->pci(slot->pci, config->accel);
    } else {
        ok = accel_mmio_attach(slot->machine, slot->mmio, slot->irq, kind, driver->mmio);
    }
    if (!ok) {
        perror(name);
    }
    return ok;
}

static bool attach_mmio(MachineState* machine, IRQState irq, const DeviceOptions* opts) {
    DeviceSlot slot = {.machine = machine, .irq = irq, .disk_trace = opts->disk_trace};
    for (unsigned i = 0; i < opts->mmio_count; i++) {
        slot.mmio = machine->layout.slots[i];
        if (!attach_device(&slot, &opts->mmio[i])) {
            return false;
        }
        if (!io_has_resource(&machine->io, IO_MMIO, slot.mmio)) {
            fprintf(stderr, "%s slot %u does not match its MMIO resource\n",
                    device_name(opts->mmio[i].kind, DEVICE_BUS_MMIO), i);
            return false;
        }
    }
    return true;
}

/* Reserve room for a full-size framebuffer and the other BARs of
 * each function. Both ACPI and FDT publish the resulting CPU window. */
static PCIWindow platform_pci_window(const MachineState* machine, unsigned phys_bits, const DeviceOptions* opts) {
    uint64_t requested = (uint64_t)opts->pci_count << 30;
    for (unsigned i = 0; i < opts->pci_count; i++) {
        const DeviceConfig* cfg = &opts->pci[i];
        if (device_models[cfg->kind].properties & (1u << PROP_VRAM)) {
            requested += cfg->accel.vram_size;
        }
    }
    return pci_high_mmio_window(machine, phys_bits, requested);
}

static bool attach_pci(MachineState* machine, const PCIHostConfig* host,
                       const DeviceOptions* opts) {
    PCIBus* bus = pci_host_new(machine, host);
    if (!bus) {
        perror("register PCI host bridge");
        return false;
    }
    DeviceSlot slot = {.machine = machine, .pci = bus, .disk_trace = opts->disk_trace};
    for (unsigned i = 0; i < opts->pci_count; i++) {
        if (!attach_device(&slot, &opts->pci[i])) {
            return false;
        }
    }
    return pci_assign_bars(bus);
}

/* Reject conflicts before acquiring a disk or a host socket. Fixed MMIO
 * devices are checked again once the board has installed its controllers. */
static bool validate_layout(const MachineState* machine, const MachineLayout* layout) {
    IoResource windows[PLATFORM_MAX_DEVICES + 3];
    unsigned count = layout->slot_count;
    memcpy(windows, layout->slots, count * sizeof(*windows));
    if (layout->pci_count) {
        const PCILayout* pci = &layout->pci;
        windows[count++] = (IoResource){.base = pci->ecam, .size = PCI_ECAM_SIZE};
        windows[count++] = (IoResource){.base = pci->mmio.base, .size = pci->mmio.size};
        if (pci->high_mmio.size) {
            windows[count++] = (IoResource){.base = pci->high_mmio.base, .size = pci->high_mmio.size};
        }
    }
    const PhysicalAddressSpace* space = &machine->address_space;
    const IoAddressMap* mmio = &machine->io.maps[IO_MMIO];
    for (unsigned i = 0; i < count; i++) {
        const IoResource* w = &windows[i];
        if (!w->size || w->size > UINT64_MAX - w->base ||
            (i < layout->slot_count &&
             (w->size != PLATFORM_MMIO_SIZE || w->base % PLATFORM_MMIO_SIZE))) {
            errno = EINVAL;
            return false;
        }
        for (unsigned j = 0; j < i; j++) {
            if (memory_ranges_overlap(w->base, w->size, windows[j].base, windows[j].size) ||
                (i < layout->slot_count && w->irq == windows[j].irq)) {
                errno = EEXIST;
                return false;
            }
        }
        if (memory_region_overlaps(space->regions, space->region_count, w->base, w->size) ||
            memory_region_overlaps(mmio->regions, mmio->count, w->base, w->size)) {
            errno = EEXIST;
            return false;
        }
    }
    return true;
}

bool platform_plan(MachineState* machine, const DeviceOptions* opts,
                   const IoResource* slots, unsigned capacity, PCILayout pci,
                   unsigned phys_bits) {
    unsigned limit = MIN(capacity, PLATFORM_MAX_DEVICES);
    if (opts->mmio_count > limit) {
        fprintf(stderr, "this board supports at most %u VirtIO devices and accelerators in total\n",
                limit);
        return false;
    }
    MachineLayout layout = {.slot_count = opts->mmio_count, .pci_count = opts->pci_count};
    if (layout.slot_count) {
        memcpy(layout.slots, slots, layout.slot_count * sizeof(*slots));
    }
    if (layout.pci_count) {
        layout.pci = pci;
        layout.pci.high_mmio = platform_pci_window(machine, phys_bits, opts);
    }
    if (!validate_layout(machine, &layout)) {
        perror("board resource layout");
        return false;
    }
    machine->layout = layout;
    return true;
}

bool platform_attach(MachineState* machine, const DeviceOptions* opts, IRQState irq,
                     PCIHostConfig* host) {
    const MachineLayout* layout = &machine->layout;
    if (!machine_validate_address_space(machine) || !validate_layout(machine, layout)) {
        perror("board resource conflict");
        return false;
    }
    if (layout->pci_count) {
        host->ecam = layout->pci.ecam;
        host->mmio = layout->pci.mmio;
        host->high_mmio = layout->pci.high_mmio;
        for (unsigned i = 0; i < ARRAY_SIZE(host->intx); i++) {
            host->intx[i].n = layout->pci.irq_base + i;
        }
    }
    MachineMark mark = machine_mark(machine);
    if (!attach_mmio(machine, irq, opts) ||
        (layout->pci_count && !attach_pci(machine, host, opts))) {
        machine_rollback(machine, mark);
        return false;
    }
    return true;
}
