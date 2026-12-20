#include "qemu/osdep.h"
#include "hw/core/boot.h"
#include "hw/core/fdt-machine.h"

#include <inttypes.h>
#include <libfdt.h>
#include <stdio.h>

bool boot_fdt_check(int result) {
    if (result >= 0) {
        return true;
    }
    fprintf(stderr, "device tree: %s\n", fdt_strerror(result));
    return false;
}

static int boot_fdt_init(void* fdt, const void* board_template, const MachineState* machine,
                         const char* cmdline) {
    int ret = fdt_open_into(board_template, fdt, BOOT_FDT_SPACE);
    if (ret < 0) {
        return ret;
    }
    int node = fdt_node_offset_by_prop_value(fdt, -1, "device_type", "memory", sizeof("memory"));
    if (node < 0) {
        return node;
    }
    ret = fdt_setprop(fdt, node, "reg", NULL, 0);
    if (ret < 0) {
        return ret;
    }
    for (unsigned i = 0; i < machine->address_space.region_count; i++) {
        const MemoryRegion* range = &machine->address_space.regions[i];
        if (range->kind != MEMORY_RAM) {
            continue;
        }
        fdt64_t reg[] = {cpu_to_fdt64(range->base), cpu_to_fdt64(range->size)};
        ret = fdt_appendprop(fdt, node, "reg", reg, sizeof(reg));
        if (ret < 0) {
            return ret;
        }
    }
    node = fdt_path_offset(fdt, "/chosen");
    return node < 0 ? node : fdt_setprop_string(fdt, node, "bootargs", cmdline);
}

static int boot_fdt_initrd(void* fdt, const BootRange* initrd) {
    int node = fdt_path_offset(fdt, "/chosen");
    if (node < 0) {
        return node;
    }
    int ret = fdt_setprop_u64(fdt, node, "linux,initrd-start", initrd->start);
    return ret < 0 ? ret : fdt_setprop_u64(fdt, node, "linux,initrd-end", initrd->end);
}

static uint64_t read_cells(const fdt32_t* cells, int count) {
    uint64_t value = 0;
    for (int i = 0; i < count; i++) {
        value = (value << 32) | fdt32_to_cpu(cells[i]);
    }
    return value;
}

/* A single ISA I/O range starting at port 0 on the root bus. */
int boot_fdt_isa_io(const void* fdt, IoResource* resource) {
    int node = fdt_node_offset_by_compatible(fdt, -1, "isa");
    if (node < 0) {
        return node;
    }
    int len;
    const fdt32_t* range = fdt_getprop(fdt, node, "ranges", &len);
    if (!range) {
        return len;
    }
    if (fdt_parent_offset(fdt, node) != 0 || fdt_address_cells(fdt, 0) != 2 ||
        fdt_address_cells(fdt, node) != 2 || fdt_size_cells(fdt, node) != 1 ||
        len != 5 * sizeof(*range) || fdt32_to_cpu(range[0]) != 1 || range[1]) {
        return -FDT_ERR_BADVALUE;
    }
    *resource = (IoResource){.base = read_cells(range + 2, 2), .size = fdt32_to_cpu(range[4])};
    return 0;
}

static int mmio_reg(const void* fdt, int node, unsigned index, IoResource* resource) {
    if (node < 0) {
        return node;
    }
    int parent = fdt_parent_offset(fdt, node);
    if (parent < 0) {
        return parent;
    }
    int addr_cells = fdt_address_cells(fdt, parent);
    int size_cells = fdt_size_cells(fdt, parent);
    if (addr_cells < 1 || addr_cells > 2 || size_cells < 1 || size_cells > 2) {
        return -FDT_ERR_BADNCELLS;
    }
    int len;
    const fdt32_t* reg = fdt_getprop(fdt, node, "reg", &len);
    unsigned width = addr_cells + size_cells;
    if (!reg) {
        return len;
    }
    if (index >= len / sizeof(*reg) / width) {
        return -FDT_ERR_BADVALUE;
    }
    reg += index * width;
    *resource = (IoResource){
        .base = read_cells(reg, addr_cells),
        .size = read_cells(reg + addr_cells, size_cells),
    };
    return 0;
}

static int mmio_resource(const void* fdt, int node, unsigned reg, IoResource* resource) {
    int ret = mmio_reg(fdt, node, reg, resource);
    if (ret < 0) {
        return ret;
    }
    int len;
    const fdt32_t* clock = fdt_getprop(fdt, node, "clock-frequency", &len);
    if (clock && len == sizeof(*clock)) {
        resource->clock_hz = fdt32_to_cpu(*clock);
    }
    const fdt32_t* irq = fdt_getprop(fdt, node, "interrupts", &len);
    if (!irq) {
        return len == -FDT_ERR_NOTFOUND ? 0 : len;
    }
    if (len == sizeof(*irq)) {
        resource->irq = fdt32_to_cpu(irq[0]);
    } else if (len == 3 * sizeof(*irq) && fdt32_to_cpu(irq[0]) == 0 && fdt32_to_cpu(irq[1]) < 32) {
        resource->irq = 32 + fdt32_to_cpu(irq[1]); /* GIC SPI */
    } else {
        return -FDT_ERR_BADVALUE;
    }
    return 0;
}

int boot_fdt_mmio(const void* fdt, const char* compatible, unsigned reg, IoResource* resource) {
    int node = fdt_node_offset_by_compatible(fdt, -1, compatible);
    return mmio_resource(fdt, node, reg, resource);
}

static bool add_fixed_clock(void* fdt, const char* name, unsigned frequency, fdt32_t* cell) {
    uint32_t phandle;
    int node = fdt_add_subnode(fdt, 0, name);
    if (!boot_fdt_check(node) || !boot_fdt_check(fdt_generate_phandle(fdt, &phandle)) ||
        !boot_fdt_check(fdt_setprop_u32(fdt, node, "phandle", phandle)) ||
        !boot_fdt_check(fdt_setprop_string(fdt, node, "compatible", "fixed-clock")) ||
        !boot_fdt_check(fdt_setprop_u32(fdt, node, "#clock-cells", 0)) ||
        !boot_fdt_check(fdt_setprop_u32(fdt, node, "clock-frequency", frequency))) {
        return false;
    }
    *cell = cpu_to_fdt32(phandle);
    return true;
}

static bool configure_accelerator(void* fdt, int node, DeviceKind kind, uint64_t base,
                                  const fdt32_t clocks[2]) {
    char name[48];
    snprintf(name, sizeof(name), "%s@%" PRIx64, kind == DEVICE_ETHOS_U65 ? "npu" : "accelerator", base);
    if (!boot_fdt_check(fdt_set_name(fdt, node, name)) ||
        !boot_fdt_check(fdt_setprop_string(fdt, node, "compatible", device_models[kind].compatible)) ||
        !boot_fdt_check(fdt_setprop(fdt, node, "dma-coherent", NULL, 0))) {
        return false;
    }
    if (kind == DEVICE_ETHOS_U65) {
        static const char names[] = "core\0apb";
        return boot_fdt_check(fdt_setprop(fdt, node, "clock-names", names, sizeof(names))) &&
               boot_fdt_check(fdt_setprop(fdt, node, "clocks", clocks, 2 * sizeof(*clocks)));
    }
    return true;
}

bool boot_fdt_plan(MachineState* machine, const FdtBoard* board, const DeviceOptions* devices) {
    IoResource slots[PLATFORM_MAX_DEVICES];
    int node = -1;
    unsigned count = 0;
    while (count < devices->mmio_count && count < PLATFORM_MAX_DEVICES) {
        node = fdt_node_offset_by_compatible(board->dtb, node, "virtio,mmio");
        if (node == -FDT_ERR_NOTFOUND) {
            break;
        }
        if (!boot_fdt_check(node) || !boot_fdt_check(mmio_resource(board->dtb, node, 0, &slots[count]))) {
            return false;
        }
        count++;
    }
    return platform_plan(machine, devices, slots, count, board->pci, board->phys_bits);
}

static bool boot_fdt_configure_slots(void* fdt, const DeviceOptions* opts, const MachineLayout* layout) {
    fdt32_t clocks[2] = {0};
    for (unsigned i = 0; i < opts->mmio_count; i++) {
        if (opts->mmio[i].kind == DEVICE_ETHOS_U65) {
            if (!add_fixed_clock(fdt, "npu-clock", 800000000, &clocks[0]) ||
                !add_fixed_clock(fdt, "npu-apb-clock", 133000000, &clocks[1])) {
                return false;
            }
            break;
        }
    }
    int node = -1;
    for (unsigned i = 0;; i++) {
        node = fdt_node_offset_by_compatible(fdt, node, "virtio,mmio");
        if (node == -FDT_ERR_NOTFOUND) {
            return i >= layout->slot_count;
        }
        bool enabled = i < layout->slot_count;
        if (!boot_fdt_check(node) ||
            !boot_fdt_check(fdt_setprop_string(fdt, node, "status", enabled ? "okay" : "disabled"))) {
            return false;
        }
        if (enabled && device_is_accelerator(opts->mmio[i].kind) &&
            !configure_accelerator(fdt, node, opts->mmio[i].kind, layout->slots[i].base, clocks)) {
            return false;
        }
    }
}

int boot_fdt_irqchip(void* fdt, int parent, IoResource resource, const char* compat,
                     unsigned cells, uint32_t* phandle) {
    if (!boot_fdt_check(parent) ||
        (!*phandle && !boot_fdt_check(fdt_generate_phandle(fdt, phandle)))) {
        return -1;
    }
    char name[48];
    snprintf(name, sizeof(name), "interrupt-controller@%" PRIx64, resource.base);
    int node = fdt_add_subnode(fdt, parent, name);
    const fdt64_t reg[] = {cpu_to_fdt64(resource.base), cpu_to_fdt64(resource.size)};
    if (!boot_fdt_check(node) ||
        !boot_fdt_check(fdt_setprop_string(fdt, node, "compatible", compat)) ||
        !boot_fdt_check(fdt_setprop(fdt, node, "reg", reg, sizeof(reg))) ||
        !boot_fdt_check(fdt_setprop_u32(fdt, node, "phandle", *phandle)) ||
        !boot_fdt_check(fdt_setprop_u32(fdt, node, "#address-cells", 0)) ||
        !boot_fdt_check(fdt_setprop_u32(fdt, node, "#interrupt-cells", cells)) ||
        !boot_fdt_check(fdt_setprop(fdt, node, "interrupt-controller", NULL, 0))) {
        return -1;
    }
    return node;
}

/* Move the UART and platform slots from a single-cell controller to
 * a controller that also takes a trigger type. Keep their line numbers. */
bool boot_fdt_route_irqs(void* fdt, uint32_t old_parent, uint32_t new_parent) {
    fdt32_t old = cpu_to_fdt32(old_parent);
    int node = -1;
    for (;;) {
        node = fdt_node_offset_by_prop_value(fdt, node, "interrupt-parent", &old, sizeof(old));
        if (node == -FDT_ERR_NOTFOUND) {
            return true;
        }
        if (!boot_fdt_check(node)) {
            return false;
        }
        if (fdt_getprop(fdt, node, "interrupt-controller", NULL)) {
            continue;
        }
        int len;
        const fdt32_t* irq = fdt_getprop(fdt, node, "interrupts", &len);
        if (!irq || len != sizeof(*irq) ||
            !boot_fdt_check(fdt_setprop_u32(fdt, node, "interrupt-parent", new_parent)) ||
            !boot_fdt_check(fdt_appendprop_u32(fdt, node, "interrupts", 4))) {
            return false;
        }
    }
}

/* Identity mapping from three PCI address cells to two parent address
 * cells, followed by two size cells. PCI phys.hi encodes the space. */
static void pci_mmio_range(fdt32_t range[7], uint32_t flags, PCIWindow window) {
    range[0] = cpu_to_fdt32(flags);
    fdt64_st(range + 1, window.base);
    fdt64_st(range + 3, window.base);
    fdt64_st(range + 5, window.size);
}

static bool boot_fdt_pci(void* fdt, const FdtBoard* board, const PCILayout* pci) {
    const PCIWindow high_mmio = pci->high_mmio;
    uint32_t phandle = 0, msi = 0;
    if (!board->describe_irqs || !board->describe_irqs(fdt, &phandle, &msi)) {
        return false;
    }
    int parent = fdt_node_offset_by_phandle(fdt, phandle);
    if (!boot_fdt_check(parent)) {
        return false;
    }
    int len;
    const fdt32_t* ac = fdt_getprop(fdt, parent, "#address-cells", &len);
    int naddr = ac && len == 4 ? fdt32_to_cpu(*ac) : 0;
    const fdt32_t* prop = fdt_getprop(fdt, parent, "#interrupt-cells", &len);
    unsigned cells = prop && len == 4 ? fdt32_to_cpu(*prop) : 0;
    if (!phandle || naddr < 0 || naddr > 2 || !cells || cells > 3) {
        fputs("invalid PCI interrupt parent\n", stderr);
        return false;
    }

    /* Keep just the low two slot bits and the pin number. PCI slot 1
     * INTA maps to the second input, as in the bus IRQ arbitration. */
    const fdt32_t mask[] = {cpu_to_fdt32(0x1800), 0, 0, cpu_to_fdt32(7)};
    fdt32_t map[16 * (5 + 2 + 3)];
    unsigned n = 0;
    for (unsigned slot = 0; slot < 4; slot++) {
        for (unsigned pin = 1; pin <= 4; pin++) {
            unsigned irq = pci->irq_base + ((slot + pin - 1) & 3);
            map[n++] = cpu_to_fdt32(slot << 11);
            map[n++] = 0;
            map[n++] = 0;
            map[n++] = cpu_to_fdt32(pin);
            map[n++] = cpu_to_fdt32(phandle);
            for (int i = 0; i < naddr; i++) {
                map[n++] = 0;
            }
            if (cells == 3) {
                map[n++] = 0; /* GIC SPI */
                irq -= 32;
            }
            map[n++] = cpu_to_fdt32(irq);
            if (cells > 1) {
                map[n++] = cpu_to_fdt32(4); /* level high */
            }
        }
    }
    char name[48];
    snprintf(name, sizeof(name), "pcie@%x", pci->ecam);
    int node = fdt_add_subnode(fdt, 0, name);
    const fdt32_t reg[] = {0, cpu_to_fdt32(pci->ecam), 0, cpu_to_fdt32(PCI_ECAM_SIZE)};
    fdt32_t ranges[2][7];
    unsigned nranges = 1;
    pci_mmio_range(ranges[0], 0x02000000, pci->mmio);
    if (high_mmio.size) {
        /* 64-bit prefetchable memory. */
        pci_mmio_range(ranges[nranges++], 0x43000000, high_mmio);
    }
    return boot_fdt_check(node) &&
           boot_fdt_check(fdt_setprop_string(fdt, node, "compatible", "pci-host-ecam-generic")) &&
           boot_fdt_check(fdt_setprop_string(fdt, node, "device_type", "pci")) &&
           boot_fdt_check(fdt_setprop_u32(fdt, node, "#address-cells", 3)) &&
           boot_fdt_check(fdt_setprop_u32(fdt, node, "#size-cells", 2)) &&
           boot_fdt_check(fdt_setprop_u32(fdt, node, "#interrupt-cells", 1)) &&
           boot_fdt_check(fdt_setprop_u32(fdt, node, "linux,pci-domain", 0)) &&
           boot_fdt_check(fdt_setprop_u64(fdt, node, "bus-range", 0)) &&
           boot_fdt_check(fdt_setprop(fdt, node, "dma-coherent", NULL, 0)) &&
           boot_fdt_check(fdt_setprop(fdt, node, "reg", reg, sizeof(reg))) &&
           boot_fdt_check(fdt_setprop(fdt, node, "ranges", ranges, nranges * sizeof(ranges[0]))) &&
           boot_fdt_check(fdt_setprop(fdt, node, "interrupt-map-mask", mask, sizeof(mask))) &&
           boot_fdt_check(fdt_setprop(fdt, node, "interrupt-map", map, n * sizeof(*map))) &&
           (!msi || boot_fdt_check(fdt_setprop_u32(fdt, node, "msi-parent", msi)));
}

bool boot_fdt_build(void* fdt, const FdtBoard* board, const MachineState* machine,
                    const char* cmdline, const DeviceOptions* devices,
                    const BootRange* initrd, const BootRange* reserved) {
    return boot_fdt_check(boot_fdt_init(fdt, board->dtb, machine, cmdline)) &&
           (!board->configure_cpu || boot_fdt_check(board->configure_cpu(fdt, machine->cpu))) &&
           boot_fdt_configure_slots(fdt, devices, &machine->layout) &&
           (!machine->layout.pci_count || boot_fdt_pci(fdt, board, &machine->layout.pci)) &&
           (!initrd || boot_fdt_check(boot_fdt_initrd(fdt, initrd))) &&
           (!reserved || boot_fdt_check(fdt_add_mem_rsv(fdt, reserved->start,
                                                        reserved->end - reserved->start))) &&
           boot_fdt_check(fdt_pack(fdt));
}

int boot_fdt_poweroff(const void* fdt, FdtPoweroff* poweroff) {
    int node = fdt_node_offset_by_compatible(fdt, -1, "syscon-poweroff");
    if (node < 0) {
        return node;
    }
    int regmap_len, offset_len, value_len, mask_len;
    const fdt32_t* regmap = fdt_getprop(fdt, node, "regmap", &regmap_len);
    const fdt32_t* reg_offset = fdt_getprop(fdt, node, "offset", &offset_len);
    const fdt32_t* value = fdt_getprop(fdt, node, "value", &value_len);
    const fdt32_t* mask = fdt_getprop(fdt, node, "mask", &mask_len);
    if (!regmap || !reg_offset || !value || regmap_len != sizeof(*regmap) ||
        offset_len != sizeof(*reg_offset) || value_len != sizeof(*value) ||
        (mask && mask_len != sizeof(*mask))) {
        return -FDT_ERR_BADVALUE;
    }
    IoResource* resource = &poweroff->resource;
    uint32_t phandle = fdt32_to_cpu(*regmap);
    uint32_t offset = fdt32_to_cpu(*reg_offset);
    int ret = mmio_reg(fdt, fdt_node_offset_by_phandle(fdt, phandle), 0, resource);
    if (ret < 0) {
        return ret;
    }
    if (offset > resource->size || sizeof(uint32_t) > resource->size - offset ||
        offset > UINT64_MAX - resource->base) {
        return -FDT_ERR_BADVALUE;
    }
    resource->base += offset;
    resource->size = sizeof(uint32_t);
    poweroff->mask = mask ? fdt32_to_cpu(*mask) : UINT32_MAX;
    poweroff->value = fdt32_to_cpu(*value) & poweroff->mask;
    return 0;
}

bool boot_fdt_check_mmio(const IoBus* bus, IoResource resource) {
    if (io_has_resource(bus, IO_MMIO, resource)) {
        return true;
    }
    fprintf(stderr,
            "device tree: MMIO resource at %#" PRIx64 " (size %#" PRIx64
            ", IRQ %u) differs from the device registration\n",
            resource.base, resource.size, resource.irq);
    return false;
}
