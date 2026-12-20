/* One PCI Express root bus. CPU windows stay fixed, while each function
 * controls the decoding of its own BARs through configuration space. */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "pci-internal.h"

static unsigned bar_register(unsigned bar) {
    return bar == ROM_BAR ? PCI_ROM_ADDRESS : PCI_BASE_ADDRESS_0 + 4 * bar;
}

static unsigned bar_width(const PCIBar* bar) {
    return bar->flags & PCI_BAR_64 ? 8 : 4;
}

static uint64_t bar_address(const PCIDevice* dev, unsigned index) {
    const PCIBar* bar = &dev->state->bar[index];
    return ldn_le_p(dev->config + bar_register(index), bar_width(bar)) & -bar->size;
}

static void set_bar_address(PCIDevice* dev, unsigned index, uint64_t base) {
    const PCIBar* bar = &dev->state->bar[index];
    stn_le_p(dev->config + bar_register(index), bar_width(bar), (base & -bar->size) | bar->flags);
}

/* The address and sizing probe mask change together on registration
 * and resize. Byte writes use the same mask as full-width writes. */
static void set_bar_size(PCIDevice* dev, unsigned index, uint64_t size, uint64_t base) {
    PCIBar* bar = &dev->state->bar[index];
    uint64_t mask = -size;
    if (index == ROM_BAR) {
        mask |= PCI_ROM_ADDRESS_ENABLE;
    }
    bar->size = size;
    stn_le_p(dev->state->writable + bar_register(index), bar_width(bar), mask);
    set_bar_address(dev, index, base);
}

bool pci_register_bar(PCIDevice* dev, unsigned bar, uint64_t size, unsigned flags) {
    PCIState* s = dev->state;
    bool wide = flags & PCI_BAR_64;
    if (bar >= BAR_COUNT || size < 16 || (size & (size - 1)) ||
        flags & ~(PCI_BAR_64 | PCI_BAR_PREFETCH) ||
        (!wide && size > UINT32_MAX) || s->bar[bar].size ||
        (bar && (s->bar[bar - 1].flags & PCI_BAR_64)) ||
        (wide && (bar + 1 == BAR_COUNT || s->bar[bar + 1].size))) {
        errno = EINVAL;
        return false;
    }
    s->bar[bar].flags = flags;
    set_bar_size(dev, bar, size, 0);
    return true;
}

uint64_t pci_bar_size(const PCIDevice* dev, unsigned bar) {
    return bar < BAR_COUNT ? dev->state->bar[bar].size : 0;
}

/* Register one standard capability containing all resizable regions.
 * A 32-bit BAR must retain at least one writable address bit. */
bool pci_add_rebar(PCIDevice* dev, const uint32_t sizes[PCI_BAR_COUNT]) {
    PCIState* s = dev->state;
    unsigned count = 0;
    for (unsigned i = 0; i < BAR_COUNT; i++) {
        const PCIBar* bar = &s->bar[i];
        if (bar->resize) {
            errno = EEXIST;
            return false;
        }
        if (!sizes[i]) {
            continue;
        }
        uint32_t supported = bar->flags & PCI_BAR_64 ? PCI_REBAR_CAP_SIZES >> 4 : 0xfff;
        uint64_t bytes = (uint64_t)sizes[i] << 20;
        if ((sizes[i] & ~supported) || !(bar->size & bytes) ||
            (s->msix_bar == i && s->msix_end > pci_min_bar_size(sizes[i]))) {
            errno = EINVAL;
            return false;
        }
        count++;
    }
    if (!count) {
        errno = EINVAL;
        return false;
    }
    unsigned cap = pci_add_ext_capability(dev, PCI_EXT_CAP_ID_REBAR, 1, 4 + 8 * count);
    if (!cap) {
        return false;
    }
    /* Only the first control register reports the number of BARs. */
    dev->config[cap + PCI_REBAR_CTRL] = count << PCI_REBAR_CTRL_NBAR_SHIFT;
    for (unsigned i = 0; i < BAR_COUNT; i++) {
        if (sizes[i]) {
            PCIBar* bar = &s->bar[i];
            bar->resize = cap + PCI_REBAR_CTRL;
            stl_le_p(dev->config + cap + PCI_REBAR_CAP, sizes[i] << 4);
            dev->config[bar->resize] |= i;
            dev->config[bar->resize + 1] = ctz64(bar->size) - 20;
            s->writable[bar->resize + 1] = 0x1f; /* Base size codes 0..27. */
            cap += 8;
        }
    }
    return true;
}

void pci_rebar_update(PCIDevice* dev, unsigned offset, unsigned size, bool reset) {
    PCIState* s = dev->state;
    for (unsigned index = 0; index < BAR_COUNT; index++) {
        PCIBar* bar = &s->bar[index];
        unsigned pos = bar->resize;
        if (!pos || (!reset && (pos + 1 < offset || pos + 1 >= offset + size))) {
            continue;
        }
        unsigned code = dev->config[pos + 1];
        uint32_t supported = pci_bar_sizes(dev, pos);
        if (!reset && (!pci_in_d0(dev) || (pci_command(dev) & PCI_COMMAND_MEMORY) ||
                       !(supported & (1u << code)))) {
            dev->config[pos + 1] = ctz64(bar->size) - 20;
            continue;
        }
        /* Reset has already restored the firmware base. Read all its
         * bits before applying the new alignment. */
        uint64_t base = ldn_le_p(dev->config + bar_register(index), bar_width(bar));
        set_bar_size(dev, index, UINT64_C(1) << (20 + code), base);
    }
}

bool pci_register_rom(PCIDevice* dev, const uint8_t* data, uint32_t size) {
    if (!data || size < 2048 || (size & (size - 1)) || dev->state->rom) {
        errno = EINVAL;
        return false;
    }
    dev->state->rom = data;
    set_bar_size(dev, ROM_BAR, size, 0);
    return true;
}

static const DeviceClass pci_function_class;

PCIDevice* pci_device_new(PCIBus* bus, size_t size, const PCIDeviceOps* ops,
                          uint16_t vendor, uint16_t device, uint32_t class_code, uint8_t revision) {
    if (bus->count == ARRAY_SIZE(bus->devices) || size < sizeof(PCIDevice)) {
        errno = ENOSPC;
        return NULL;
    }
    PCIDevice* dev = calloc(1, size);
    PCIState* s = calloc(1, sizeof(*s));
    if (!dev || !s) {
        free(dev);
        free(s);
        return NULL;
    }
    dev->parent_obj.machine = bus->machine;
    dev->parent_obj.opaque = dev;
    dev->parent_obj.ops = &pci_function_class;
    dev->bus = bus;
    dev->ops = ops;
    dev->parent_obj.model = ops->kind ? device_name(ops->kind, DEVICE_BUS_PCI) : ops->name;
    dev->devfn = bus->count << 3;
    dev->state = s;
    dev->dma.memory = &bus->machine->address_space;
    if (!pci_config_init(dev, vendor, device, class_code, revision)) {
        free(s);
        free(dev);
        return NULL;
    }
    return dev;
}

bool pci_device_finish(PCIDevice* dev, bool success) {
    if (!dev) {
        return false;
    }
    PCIBus* bus = dev->bus;
    if (!success) {
        int error = errno;
        device_unrealize(&dev->parent_obj);
        errno = error;
        return false;
    }
    assert(dev->devfn == bus->count << 3);
    device_realize(&dev->parent_obj, &pci_function_class, dev, bus->machine, bus->host_device);
    bus->devices[bus->count++] = dev;
    return true;
}

bool pci_timer_init(PCIDevice* dev, DeviceTimer* timer, DeviceWork* run,
                    void* opaque, bool host_fp) {
    DeviceState* parent = &dev->parent_obj;
    if (!device_timer_init(parent->machine, timer, parent->model, run, opaque, host_fp)) {
        return false;
    }
    device_bind_timer(parent, timer);
    device_timer_set_paused(timer, !pci_in_d0(dev));
    return true;
}

static bool memory_enabled(const PCIDevice* dev) {
    return pci_in_d0(dev) && (pci_command(dev) & PCI_COMMAND_MEMORY);
}

/* Configuration remains accessible in D3hot. Suspend work at the
 * function boundary, preserving the individual queues and deadlines. */
void pci_update_access(PCIDevice* dev) {
    bool awake = pci_in_d0(dev);
    bool master = awake && (pci_command(dev) & PCI_COMMAND_MASTER);
    dev->parent_obj.suspended = !awake;
    work_pause(&dev->parent_obj.work, !master);
    for (DeviceTimer* t = dev->parent_obj.timers; t; t = t->next) {
        device_timer_set_paused(t, !awake);
    }
    if (dev->dma.enabled != master) {
        dev->dma.enabled = master;
        if (dev->ops->dma_changed) {
            dev->ops->dma_changed(dev);
        }
    }
}

uint8_t* pci_dma_atomic_map(PCIDevice* dev, uint64_t addr, unsigned bytes, DMAAtomicOp op) {
    if (!pci_atomic_enabled(dev) || !pci_atomic_supported(op, bytes) || (addr & (bytes - 1))) {
        return NULL;
    }
    return pci_dma_map(dev, addr, bytes, DMA_RW);
}

/* The one-megabyte ECAM and CF8/CFC both address bus zero. */
static PCIDevice* lookup(PCIBus* bus, unsigned devfn) {
    return !(devfn & 7) && (devfn >> 3) < bus->count ? bus->devices[devfn >> 3] : NULL;
}

static IoResult config_read_mmio(void* opaque, uint64_t off, unsigned size, uint64_t* value) {
    PCIDevice* dev = lookup(opaque, off >> 12);
    *value = dev ? pci_config_read(dev, off & 0xfff, size) : UINT32_MAX >> (32 - 8 * size);
    return IO_OK;
}

static IoResult config_write_mmio(void* opaque, uint64_t off, uint64_t value, unsigned size) {
    PCIDevice* dev = lookup(opaque, off >> 12);
    if (dev) {
        pci_config_write(dev, off & 0xfff, value, size);
    }
    return IO_OK;
}

static uint32_t legacy_offset(const PCIBus* bus, uint64_t port) {
    return ((bus->address & 0xff00) << 4) | (bus->address & 0xfc) | (port & 3);
}

static IoResult legacy_read(void* opaque, uint64_t port, unsigned size, uint64_t* value) {
    PCIBus* bus = opaque;
    if (port < 4) {
        *value = size == 4 ? bus->address : UINT32_MAX;
    } else if ((bus->address & 0x80ff0000) == 0x80000000) {
        return config_read_mmio(bus, legacy_offset(bus, port), size, value);
    } else {
        *value = UINT32_MAX;
    }
    return IO_OK;
}

static IoResult legacy_write(void* opaque, uint64_t port, uint64_t value, unsigned size) {
    PCIBus* bus = opaque;
    if (port < 4) {
        if (size == 4) {
            bus->address = value & ~3u;
        }
    } else if ((bus->address & 0x80ff0000) == 0x80000000) {
        return config_write_mmio(bus, legacy_offset(bus, port), value, size);
    }
    return IO_OK;
}

typedef struct PCIAddress {
    PCIDevice* dev;
    unsigned bar;
    uint64_t offset;
} PCIAddress;

static PCIAddress decode_address(PCIBus* bus, uint64_t addr) {
    PCIAddress rom = {0};
    for (unsigned i = 1; i < bus->count; i++) {
        PCIDevice* dev = bus->devices[i];
        if (!memory_enabled(dev)) {
            continue;
        }
        for (unsigned bar = 0; bar < REGION_COUNT; bar++) {
            const PCIBar* b = &dev->state->bar[bar];
            if (!b->size) {
                continue;
            }
            /* Zero means unassigned. A large aperture at zero would
             * otherwise shadow live BARs throughout the low window. */
            MemoryRegion aperture = {
                .base = bar_address(dev, bar),
                .size = b->size,
                .kind = MEMORY_PCI_BAR,
            };
            MemoryRegionSection section;
            if (!aperture.base || !memory_region_section(&aperture, addr, &section)) {
                continue;
            }
            PCIAddress match = {dev, bar, section.offset};
            if (bar != ROM_BAR) {
                return match;
            }
            /* Ordinary BARs in later slots still take precedence. */
            if (!rom.dev && (dev->config[PCI_ROM_ADDRESS] & PCI_ROM_ADDRESS_ENABLE)) {
                rom = match;
            }
        }
    }
    return rom;
}

PCIDevice* pci_peer_bar(PCIDevice* requester, uint64_t address, unsigned bar, uint64_t offset) {
    if (!requester->dma.enabled || bar >= BAR_COUNT) {
        return NULL;
    }
    PCIAddress a = decode_address(requester->bus, address);
    return a.bar == bar && a.offset == offset ? a.dev : NULL;
}

static bool memory_accepts(void* opaque, uint64_t addr, unsigned size, bool write, uint64_t value) {
    /* Aligned cycles cannot straddle a BAR. Keep unaligned data accesses
     * intact so they never turn into multiple register or doorbell writes. */
    if (!(addr & (size - 1))) {
        return true;
    }
    PCIAddress a = decode_address(opaque, addr);
    if (!a.dev) {
        return false;
    }
    const PCIState* s = a.dev->state;
    if (size > s->bar[a.bar].size - a.offset) {
        return false;
    }
    return a.bar == ROM_BAR || ((a.dev->ops->unaligned_bars & (1u << a.bar)) &&
                                !(s->msix && s->msix_bar == a.bar));
}

static IoResult memory_access(PCIBus* bus, uint64_t addr, unsigned size, uint64_t* value, bool write) {
    PCIAddress a = decode_address(bus, addr);
    PCIDevice* dev = a.dev;
    if (!dev || a.bar == ROM_BAR) {
        if (!write) {
            *value = dev ? ldn_le_p(dev->state->rom + a.offset, size)
                         : UINT64_MAX >> (64 - 8 * size);
        }
    } else if (!pci_msix_access(dev, a.bar, a.offset, size, value, write)) {
        if (write) {
            dev->ops->write(dev, a.bar, a.offset, *value, size);
        } else {
            *value = dev->ops->read(dev, a.bar, a.offset, size);
        }
    }
    return IO_OK;
}

static IoResult memory_read(void* opaque, uint64_t addr, unsigned size, uint64_t* value) {
    return memory_access(opaque, addr, size, value, false);
}

static IoResult memory_write(void* opaque, uint64_t addr, uint64_t value, unsigned size) {
    return memory_access(opaque, addr, size, &value, true);
}

/* The firmware snapshot includes its initial BAR assignments. FLR
 * resets only this function and leaves address assignment to software. */
static void reset_device(PCIDevice* dev, bool flr) {
    PCIState* s = dev->state;
    memcpy(dev->config, s->initial, sizeof(dev->config));
    pci_rebar_update(dev, 0, 0, true);
    if (flr) {
        stw_le_p(dev->config + PCI_COMMAND, 0);
        dev->config[PCI_INTERRUPT_LINE] = 0;
        for (unsigned i = 0; i < REGION_COUNT; i++) {
            if (s->bar[i].size) {
                set_bar_address(dev, i, 0);
            }
        }
    }
    dev->dma.enabled = pci_command(dev) & PCI_COMMAND_MASTER;
    if (dev->ops->reset) {
        dev->ops->reset(dev);
    }
}

static void function_quiesce(void* opaque) {
    pci_irq_reset(opaque);
}

static void function_reset(void* opaque) {
    reset_device(opaque, false);
}

static void function_resume(void* opaque) {
    PCIDevice* dev = opaque;
    pci_update_access(dev);
    pci_irq_update(dev);
}

/* A function reset follows the same phases but only for this subtree,
 * and clears rather than restores firmware BAR assignments. */
void pci_function_reset(PCIDevice* dev) {
    device_reset_phase(&dev->parent_obj, RESET_ENTER);
    reset_device(dev, true);
    device_reset_phase(&dev->parent_obj, RESET_EXIT);
}

static void function_destroy(void* opaque) {
    PCIDevice* dev = opaque;
    if (dev->ops->destroy) {
        dev->ops->destroy(dev);
    }
    free(dev->state->entries);
    free(dev->state);
    free(dev);
}

static void function_poll_prepare(void* opaque, IoPoll* poll) {
    PCIDevice* dev = opaque;
    if (dev->ops->poll_prepare) {
        dev->ops->poll_prepare(dev, poll);
    }
}

static void function_poll_dispatch(void* opaque, const IoPoll* poll) {
    PCIDevice* dev = opaque;
    if (dev->ops->poll_dispatch) {
        dev->ops->poll_dispatch(dev, poll);
    }
}

static const DeviceClass pci_function_class = {
    .name = "pci-function",
    .reset_enter = function_quiesce,
    .reset = function_reset,
    .reset_exit = function_resume,
    .fini = function_destroy,
    .poll_prepare = function_poll_prepare,
    .poll_dispatch = function_poll_dispatch,
    .checkpoint_policy = IO_CHECKPOINT_BLOCKED,
};

static void bus_reset(void* opaque) {
    PCIBus* bus = opaque;
    bus->address = 0;
}

/* Leave the low 4 GiB to the board. Grow the 32 GiB default window
 * for resizable apertures and shrink it if the address space is tight. */
PCIWindow pci_high_mmio_window(const MachineState* machine, unsigned phys_bits, uint64_t requested) {
    uint64_t limit = phys_bits < 64 ? UINT64_C(1) << phys_bits : UINT64_MAX;
    uint64_t end = SZ_4G;
    const PhysicalAddressSpace* space = &machine->address_space;
    for (unsigned i = 0; i < space->region_count; i++) {
        const MemoryRegion* r = &space->regions[i];
        end = MAX(end, r->base + r->size);
    }
    uint64_t size = 32ULL * SZ_1G;
    while (size < requested && size <= limit / 2) {
        size <<= 1;
    }
    for (; size >= SZ_1G; size >>= 1) {
        if (size <= limit && end <= QEMU_ALIGN_DOWN(limit - size, size)) {
            return (PCIWindow){QEMU_ALIGN_UP(end, size), size};
        }
    }
    return (PCIWindow){0};
}

typedef struct BARPlacement {
    PCIDevice* dev;
    unsigned index;
    uint64_t base;
} BARPlacement;

/* Pack largest first, top down. Revisit alignment gaps for smaller BARs. */
static uint64_t free_address(PCIWindow window, const PCIBar* bar,
                             const BARPlacement* placed, unsigned count) {
    uint64_t size = bar->size;
    uint64_t top = window.base + window.size;
    if (!(bar->flags & PCI_BAR_64)) {
        top = MIN(top, SZ_4G);
    }
    while (top >= size) {
        uint64_t base = (top - size) & -size;
        if (base < window.base) {
            break;
        }
        uint64_t next = top;
        for (unsigned i = 0; i < count; i++) {
            const BARPlacement* p = &placed[i];
            uint64_t span = p->dev->state->bar[p->index].size;
            if (p->base < base + size && base < p->base + span) {
                next = MIN(next, p->base);
            }
        }
        if (top == next) {
            return base;
        }
        top = next;
    }
    return 0;
}

/* Plan all placements before updating config space. A 32-bit guest may
 * need a second pass to move large BARs out of the way of low-only BARs. */
static unsigned place_bars(BARPlacement* bars, unsigned count, PCIWindow low, PCIWindow high) {
    const unsigned prefetch64 = PCI_BAR_64 | PCI_BAR_PREFETCH;
    for (unsigned i = 0; i < count; ++i) {
        BARPlacement* p = &bars[i];
        PCIBar* bar = &p->dev->state->bar[p->index];
        uint64_t addr = 0;
        if (high.size && (bar->flags & prefetch64) == prefetch64) {
            addr = free_address(high, bar, bars, i);
        }
        if (!addr) {
            addr = free_address(low, bar, bars, i);
        }
        if (!addr) {
            return i;
        }
        p->base = addr;
    }
    return count;
}

bool pci_assign_bars(PCIBus* bus) {
    BARPlacement bars[PCI_MAX_FUNCTIONS * REGION_COUNT];
    unsigned count = 0;
    for (uint64_t size = UINT64_C(1) << 63; size >= 16; size >>= 1) {
        for (unsigned i = 1; i < bus->count; i++) {
            PCIDevice* dev = bus->devices[i];
            for (unsigned j = 0; j < REGION_COUNT; j++) {
                if (dev->state->bar[j].size == size) {
                    bars[count++] = (BARPlacement){.dev = dev, .index = j};
                }
            }
        }
    }

    const PCIHostConfig* host = &bus->host;
    PCIWindow high = host->prefer_low ? (PCIWindow){0} : host->high_mmio;
    unsigned n = place_bars(bars, count, host->mmio, high);
    if (n < count && host->prefer_low && host->high_mmio.size) {
        n = place_bars(bars, count, host->mmio, host->high_mmio);
    }
    if (n < count) {
        const BARPlacement* p = &bars[n];
        fprintf(stderr, "PCI device %s at 00:%02x.0 has no space for BAR%u\n",
                p->dev->parent_obj.model, p->dev->devfn >> 3, p->index);
        errno = ENOSPC;
        return false;
    }
    for (unsigned i = 0; i < count; i++) {
        PCIDevice* dev = bars[i].dev;
        set_bar_address(dev, bars[i].index, bars[i].base);
        dev->config[PCI_COMMAND] |= PCI_COMMAND_MEMORY;
    }
    for (unsigned i = 0; i < bus->count; i++) {
        PCIDevice* dev = bus->devices[i];
        memcpy(dev->state->initial, dev->config, sizeof(dev->config));
    }
    return true;
}

static void dump_children(void* opaque, FILE* out, bool brief) {
    PCIBus* bus = opaque;
    fprintf(out, "    bus: pcie.0  ECAM=0x%" PRIx64 "\n", bus->host.ecam);
    for (unsigned i = 0; i < bus->count; i++) {
        PCIDevice* dev = bus->devices[i];
        PCIState* s = dev->state;
        fprintf(out, "      00:%02x.0 %04x:%04x %s", i,
                lduw_le_p(dev->config + PCI_VENDOR_ID), lduw_le_p(dev->config + PCI_DEVICE_ID),
                dev->parent_obj.model);
        fputc('\n', out);
        if (brief || !i) {
            continue;
        }
        fprintf(out, "        power=%s memory=%s bus-master=%s ",
                pci_in_d0(dev) ? "D0" : "D3hot",
                memory_enabled(dev) ? "on" : "off",
                dev->dma.enabled ? "on" : "off");
        if (pci_msix_enabled(dev)) {
            fprintf(out, "MSI-X vectors=%u\n", s->vectors);
        } else if (pci_msi_enabled(dev)) {
            fputs("MSI\n", out);
        } else {
            const IRQState* irq = &bus->host.intx[i & 3];
            fprintf(out, "INTA -> %s[%d] level=%u\n", irq->target, irq->n, s->routed);
        }
        for (unsigned j = 0; j < BAR_COUNT; j++) {
            if (s->bar[j].size) {
                fprintf(out, "        BAR%u base=0x%" PRIx64 " size=0x%" PRIx64 "%s%s\n",
                        j, bar_address(dev, j), s->bar[j].size,
                        s->bar[j].flags & PCI_BAR_64 ? " 64-bit" : " 32-bit",
                        s->bar[j].flags & PCI_BAR_PREFETCH ? " prefetch" : "");
            }
        }
        if (s->rom) {
            fprintf(out, "        ROM base=0x%" PRIx64 " size=0x%" PRIx64 " %s\n",
                    bar_address(dev, ROM_BAR), s->bar[ROM_BAR].size,
                    dev->config[PCI_ROM_ADDRESS] & PCI_ROM_ADDRESS_ENABLE ? "enabled" : "disabled");
        }
    }
}

PCIBus* pci_host_new(MachineState* machine, const PCIHostConfig* cfg) {
    static const PCIDeviceOps bridge = {.name = "pcie-host"};
    static const DeviceClass ops = {
        .name = "pcie-host",
        .child_bus = "pci",
        .dump_children = dump_children,
        .reset = bus_reset,
        .fini = free,
        .checkpoint_policy = IO_CHECKPOINT_BLOCKED,
    };
    static const MemoryRegionOps ecam = {
        .read = config_read_mmio,
        .write = config_write_mmio,
        .widths = IO_WIDTH_1 | IO_WIDTH_2 | IO_WIDTH_4,
    };
    static const MemoryRegionOps mem = {
        .read = memory_read,
        .write = memory_write,
        .widths = IO_WIDTH_ALL,
        .unaligned = true,
        .accepts = memory_accepts,
    };
    static const MemoryRegionOps port = {
        .read = legacy_read,
        .write = legacy_write,
        .widths = IO_WIDTH_1 | IO_WIDTH_2 | IO_WIDTH_4,
    };
    IoRegionConfig regions[4] = {
        {IO_MMIO, {cfg->ecam, PCI_ECAM_SIZE}, &ecam, .primary = true},
    };
    if (!cfg->mmio.size || (cfg->high_mmio.size && cfg->high_mmio.base < SZ_4G)) {
        errno = EINVAL;
        return NULL;
    }
    /* Both CPU windows map the same PCI memory space at identity offsets. */
    const PCIWindow windows[] = {cfg->mmio, cfg->high_mmio};
    unsigned count = 1;
    for (unsigned i = 0; i < ARRAY_SIZE(windows); i++) {
        PCIWindow w = windows[i];
        if (!w.size) {
            continue;
        }
        regions[count++] = (IoRegionConfig){IO_MMIO, {w.base, w.size}, &mem, .offset = w.base};
    }
    if (cfg->legacy_config) {
        regions[count++] = (IoRegionConfig){IO_PORT, {0xcf8, 8}, &port};
    }
    if (machine->line_count + ARRAY_SIZE(cfg->intx) > ARRAY_SIZE(machine->lines)) {
        errno = ENOSPC;
        return NULL;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(cfg->intx); i++) {
        if (!cfg->intx[i].handler || !cfg->intx[i].target) {
            errno = EINVAL;
            return NULL;
        }
    }
    PCIBus* bus = calloc(1, sizeof(*bus));
    if (!bus) {
        return NULL;
    }
    bus->machine = machine;
    bus->host = *cfg;
    MachineMark mark = machine_mark(machine);
    DeviceState* host = io_register_device_regions(machine_io_bus(machine), bus, &ops, regions, count);
    if (!host) {
        return NULL;
    }
    bus->host_device = host;
    static const char* const sources[] = {"pci.inta", "pci.intb", "pci.intc", "pci.intd"};
    for (unsigned i = 0; i < 4; i++) {
        bus->host.intx[i] = machine_connect_irq(machine, sources[i], cfg->intx[i]);
    }
    PCIDevice* root = pci_device_new(bus, sizeof(*root), &bridge, 0x1b36, 0x0008, 0x060000, 0);
    if (!pci_device_finish(root, true)) {
        machine_rollback(machine, mark);
        return NULL;
    }
    return bus;
}
