/* One synthetic endpoint exposes a data register, an interrupt request
 * and a table large enough to exercise a second MSI-X PBA word. All
 * guest transactions go through the machine's real MMIO and PIO maps. */
#include "qemu/osdep.h"
#include "host.h"
#include "qemu/units.h"
#include "qemu/bswap.h"
#include <unistd.h>

enum {
    BAR_FLAGS = PCI_BAR_64 | PCI_BAR_PREFETCH,
    BAR_SIZE = 0x4000,
    MSIX_TABLE = 0x100,
    PBA = 0x800,
    VECTORS = 65,
};

typedef struct Endpoint {
    PCIDevice pci;
    uint64_t data, fence;
    unsigned prepared, dispatched;
} Endpoint;

static PCIDevice *first, *peer;
static unsigned resets, destroyed;

static uint64_t read_reg(PCIDevice* dev, unsigned bar, uint64_t offset, unsigned size) {
    assert(!bar);
    if (offset == 12 && size == 8) {
        return ((Endpoint*)dev)->fence;
    }
    return offset ? offset : ((Endpoint*)dev)->data;
}

static void write_reg(PCIDevice* dev, unsigned bar, uint64_t offset, uint64_t data, unsigned size) {
    assert(!bar);
    if (offset == 12 && size == 8) {
        ((Endpoint*)dev)->fence = data;
    } else {
        assert(!offset);
        ((Endpoint*)dev)->data = data;
    }
}

static void reset(PCIDevice* dev) {
    ((Endpoint*)dev)->data = 0;
    ((Endpoint*)dev)->fence = 0;
    resets++;
}

static void destroy(PCIDevice* dev) {
    destroyed++;
}

static void prepare(PCIDevice* dev, IoPoll* poll) {
    ((Endpoint*)dev)->prepared++;
}

static void dispatch(PCIDevice* dev, const IoPoll* poll) {
    ((Endpoint*)dev)->dispatched++;
}

static const PCIDeviceOps endpoint_ops = {
    .name = "pci-test",
    .atomic_requester = true,
    .unaligned_bars = 1,
    .reset = reset,
    .destroy = destroy,
    .read = read_reg,
    .write = write_reg,
    .poll_prepare = prepare,
    .poll_dispatch = dispatch,
};

static PCIDevice* endpoint(PCIBus* bus, unsigned slot) {
    PCIDevice* dev = pci_device_new(bus, sizeof(Endpoint), &endpoint_ops,
                                    0x1234, slot, 0xff0000, 7);
    assert(pci_device_finish(dev, true));
    assert(dev && dev->parent_obj.machine == &machine && dev->devfn == slot << 3);
    return dev;
}

static void large_bars(PCIDevice* dev) {
    assert(pci_register_bar(dev, 0, SZ_512M, BAR_FLAGS));
    assert(pci_register_bar(dev, 2, SZ_1M, 0));
    assert(pci_register_bar(dev, 4, SZ_32M, BAR_FLAGS));
}

static void populate(const PCIHostConfig* host, unsigned count, bool large_bar) {
    PCIBus* bus = pci_host_new(&machine, host);
    assert(bus);
    for (unsigned slot = 1; slot <= count; slot++) {
        PCIDevice* dev = endpoint(bus, slot);
        if (large_bar && slot == 1) {
            large_bars(dev);
        } else if (slot == 1) {
            first = dev;
            assert(pci_register_bar(dev, 0, BAR_SIZE, BAR_FLAGS));
            assert(pci_register_bar(dev, 2, 4096, 0));
            assert(!pci_register_bar(dev, 1, 4096, 0)); /* Upper half of BAR0. */
            assert(!pci_register_bar(dev, 3, 3072, 0));
            assert(!pci_register_bar(dev, 5, 4096, PCI_BAR_64));
            assert(!pci_add_msix(dev, VECTORS, 2, MSIX_TABLE, MSIX_TABLE + 16));
            assert(!pci_add_msix(dev, VECTORS, 2, MSIX_TABLE, 4088));
            assert(!pci_msix_configured(dev, 0));
            assert(pci_add_msi(dev));
            assert(!pci_add_msi(dev) && errno == EEXIST);
            assert(pci_add_msix(dev, VECTORS, 2, MSIX_TABLE, PBA));
            assert(!pci_add_msix(dev, 1, 2, MSIX_TABLE, PBA) && errno == EEXIST);
        } else {
            assert(pci_register_bar(dev, 0, 4096, 0));
            if (slot == 5) {
                peer = dev;
            }
        }
    }
    if (count == PCI_MAX_FUNCTIONS) {
        assert(!pci_device_new(bus, sizeof(Endpoint), &endpoint_ops, 0x1234, 0, 0xff0000, 7));
        assert(errno == ENOSPC);
    }
    assert(pci_assign_bars(bus));
}

static void test_config(void) {
    IoBus* io = &machine.io;
    const unsigned tag = 0x80000800; /* 00:01.0 */
    assert(load(ECAM + PCI_CLASS_DEVICE, 2) == 0x0600);
    assert(load(CFG, 4) == 0x00011234);
    assert(load(CFG + 0x1000, 1) == 0xff); /* Absent function. */
    assert(load(ECAM + PCI_ECAM_SIZE - 2, 2) == 0xffff);
    assert(!io_can_read(io, IO_MMIO, ECAM + PCI_ECAM_SIZE - 1, 2));
    assert(!io_can_read(io, IO_MMIO, CFG, 8));
    assert(!io_can_write(io, IO_MMIO, CFG + 0xfff, 0, 4));
    assert(load(CFG + PCI_INTERRUPT_PIN, 1) == 1);
    assert(load(CFG + PCI_INTERRUPT_LINE, 1) == FIRST_IRQ + 1);
    assert(load(CFG + PCI_STATUS, 2) & PCI_STATUS_CAP_LIST);
    assert(capability(PCI_CAP_ID_EXP, 0));

    /* W1C clears only the reported errors the guest acknowledges. */
    first->config[PCI_STATUS + 1] |= (PCI_STATUS_SIG_TARGET_ABORT | PCI_STATUS_PARITY) >> 8;
    store(CFG + PCI_STATUS, PCI_STATUS_SIG_TARGET_ABORT | PCI_STATUS_CAP_LIST, 2);
    assert(load(CFG + PCI_STATUS, 2) == (PCI_STATUS_PARITY | PCI_STATUS_CAP_LIST));
    store(CFG + PCI_STATUS + 1, PCI_STATUS_PARITY >> 8, 1);
    assert(load(CFG + PCI_STATUS, 2) == PCI_STATUS_CAP_LIST);

    /* One dword reaches both the writable Command and the W1C Status. */
    first->config[PCI_STATUS + 1] |= (PCI_STATUS_REC_TARGET_ABORT | PCI_STATUS_REC_MASTER_ABORT |
                                      PCI_STATUS_SIG_SYSTEM_ERROR | PCI_STATUS_DETECTED_PARITY) >>
                                     8;
    uint16_t command = load(CFG + PCI_COMMAND, 2);
    store(CFG + PCI_COMMAND, UINT32_C(0xffff0000) | (command ^ PCI_COMMAND_PARITY), 4);
    assert(load(CFG + PCI_STATUS, 2) == PCI_STATUS_CAP_LIST);
    assert(load(CFG + PCI_COMMAND, 2) == (command ^ PCI_COMMAND_PARITY));
    store(CFG + PCI_COMMAND, command, 2);

    assert(io_port_read(io, CFC, 4) == UINT32_MAX);
    io_port_write(io, CF8, tag | 3, 4);
    assert(io_port_read(io, CF8, 4) == tag);
    io_port_write(io, CFC, 0, 4);
    assert(io_port_read(io, CFC, 2) == 0x1234);
    assert(io_port_read(io, CFC + 2, 2) == 1);
    io_port_write(io, CF8, tag | PCI_INTERRUPT_LINE, 4);
    io_port_write(io, CFC, 0x29, 1);
    assert(load(CFG + PCI_INTERRUPT_LINE, 1) == 0x29);
    store(CFG + PCI_INTERRUPT_LINE, FIRST_IRQ + 1, 1);
    assert(io_port_read(io, CFC, 1) == FIRST_IRQ + 1);
    io_port_write(io, CF8, tag | 0x10000, 4); /* No second bus. */
    assert(io_port_read(io, CFC, 4) == UINT32_MAX);
    io_port_write(io, CFC, 0, 4);
    assert(load(CFG, 4) == 0x00011234);
}

/* Exercise the final dword with read-only and writable fields. */
enum {
    DSN = PCI_CFG_SPACE_SIZE,
    VSEC1 = DSN + PCI_EXT_CAP_DSN_SIZEOF,
    VSEC2 = VSEC1 + 12,
    LAST = PCI_CFG_SPACE_EXP_SIZE - 4,
};

static void add_ext_caps(PCIDevice* dev) {
    /* Each append must leave the chain intact on error. A nine-byte
     * capability also tests alignment of the next header. */
    const unsigned id = PCI_EXT_CAP_ID_VNDR;
    assert(!pci_add_ext_capability(dev, id, 1, 3));
    assert(!pci_add_ext_capability(dev, id, 16, 4));
    assert(pci_add_ext_capability(dev, id, 2, 9) == VSEC1);
    assert(!pci_add_ext_capability(dev, id, 1, UINT_MAX));
    assert(pci_add_ext_capability(dev, id, 1, PCI_CFG_SPACE_EXP_SIZE - VSEC2) == VSEC2);
    assert(!pci_add_ext_capability(dev, id, 1, 4));
    pci_config_writable(dev, LAST, 1);
    dev->config[LAST + 1] = 0xff;
    dev->config[LAST + 2] = 0x5a;
    pci_config_writable(dev, LAST + 3, 1);
}

static uint64_t serial_number(unsigned cfg) {
    return load(cfg + DSN + 4, 4) | (load(cfg + DSN + 8, 4) << 32);
}

static void test_ext_config(uint64_t other) {
    uint32_t dsn = load(CFG + DSN, 4);
    assert(PCI_EXT_CAP_ID(dsn) == PCI_EXT_CAP_ID_DSN && PCI_EXT_CAP_VER(dsn) == 1);
    assert(PCI_EXT_CAP_NEXT(dsn) == VSEC1);
    uint32_t vendor = load(CFG + VSEC1, 4);
    assert(PCI_EXT_CAP_ID(vendor) == PCI_EXT_CAP_ID_VNDR && PCI_EXT_CAP_VER(vendor) == 2);
    assert(PCI_EXT_CAP_NEXT(vendor) == VSEC2);
    assert(!PCI_EXT_CAP_NEXT(load(CFG + VSEC2, 4)));

    /* No register or capability can alias the same offset on a peer. */
    uint64_t serial = serial_number(CFG);
    assert(serial && serial != serial_number(other));
    store(CFG + DSN, 0, 4);
    store(CFG + DSN + 4, ~(uint32_t)serial, 4);
    assert(load(CFG + DSN, 4) == dsn && serial_number(CFG) == serial);
    assert(!PCI_EXT_CAP_NEXT(load(other + DSN, 4)));
    assert(load(CFG + LAST, 4) == 0x005aff00);
    store(CFG + LAST, 0x12345678, 4);
    assert(load(CFG + LAST, 4) == 0x125aff78);
    store(CFG + LAST + 3, 0xab, 1);
    store(CFG + LAST, 0x0fcd, 2);
    assert(load(CFG + LAST, 4) == 0xab5affcd);
    assert(!load(other + LAST, 4) && load(CFG + PCI_CFG_SPACE_EXP_SIZE, 1) == UINT8_MAX);
}

static void test_bars(uint32_t original, uint32_t msix) {
    const unsigned reg = CFG + PCI_BASE_ADDRESS_0;
    uint32_t target = original ^ 0x10000000;
    assert(original >= MMIO && original <= (uint64_t)MMIO + WINDOW - BAR_SIZE);
    assert(!(original & (BAR_SIZE - 1)));
    assert(msix < original || msix >= original + BAR_SIZE);

    /* Peer requests follow host BAR relocation, power and decode rules. */
    unsigned requester = ECAM + (peer->devfn << 12) + PCI_COMMAND;
    assert(!pci_peer_bar(peer, original, 0, 0));
    store(requester, PCI_COMMAND_MASTER, 2);
    assert(pci_peer_bar(peer, original + 32, 0, 32) == first);
    assert(!pci_peer_bar(peer, original + 32, 0, 0));
    assert(!pci_peer_bar(peer, original, 1, 0));
    store(original, UINT64_C(0xfeed123456789abc), 8);
    store(CFG + PCI_COMMAND, 0, 2);
    assert(!pci_peer_bar(peer, original, 0, 0));
    assert(load(original, 8) == UINT64_MAX);
    store(original, 0, 8);
    store(reg, UINT32_MAX, 4);
    store(reg + 4, UINT32_MAX, 4);
    store(reg + 8, UINT32_MAX, 4);
    assert(load(reg, 4) == ((0u - BAR_SIZE) | BAR_FLAGS));
    assert(load(reg + 4, 4) == UINT32_MAX);
    assert(load(reg + 8, 4) == 0xfffff000);
    store(reg + 8, msix, 4);
    store(reg, target | 0x123, 4);
    assert(load(reg, 4) == (target | BAR_FLAGS));
    store(CFG + PCI_COMMAND, PCI_COMMAND_MEMORY, 2);
    assert(load(target, 4) == UINT32_MAX); /* Nonzero upper half. */
    store(reg + 4, 0, 4);
    assert(load(target, 8) == UINT64_C(0xfeed123456789abc));
    assert(!pci_peer_bar(peer, original, 0, 0));
    assert(pci_peer_bar(peer, target, 0, 0) == first);
    store(requester, 0, 2);
    assert(!pci_peer_bar(peer, target, 0, 0));
    /* Linux amdgpu writes the 64-bit GPCOM fence address at byte 12.
     * Permit this on the data BAR only and issue one transaction. */
    assert(io_can_write(&machine.io, IO_MMIO, target + 12, RAM_BASE, 8));
    store(target + 12, RAM_BASE, 8);
    assert(load(target + 12, 8) == RAM_BASE);
    assert(!io_can_read(&machine.io, IO_MMIO, msix + 12, 8));
    assert(io_write(&machine.io, IO_MMIO, msix + 12, RAM_BASE, 8) == IO_ACCESS_ERROR);
    assert(io_write(&machine.io, IO_MMIO, target + BAR_SIZE - 4, 0, 8) == IO_ACCESS_ERROR);
    assert(load(original, 4) == UINT32_MAX);
    assert(load(target + BAR_SIZE - 4, 4) == BAR_SIZE - 4);
    assert(!io_can_write(&machine.io, IO_MMIO, target + BAR_SIZE - 1, 0, 2));
    assert(!io_can_read(&machine.io, IO_MMIO, (uint64_t)MMIO + WINDOW, 1));
    store(reg, original, 4);
    assert(load(target, 1) == 0xff);
    assert(load(original, 8) == UINT64_C(0xfeed123456789abc));
}

static void test_dma(size_t page) {
    assert(!pci_dma_map(first, RAM_BASE, 1, DMA_RW));
    store(CFG + PCI_COMMAND, PCI_COMMAND_MASTER, 2);
    uint8_t* buf = pci_dma_map(first, RAM_BASE, page, DMA_RW);
    assert(buf && !pci_dma_map(peer, RAM_BASE, 1, DMA_RW));
    buf[page - 1] = 0x55;
    assert(*machine_ram_ptr(&machine, RAM_BASE + page - 1, 1) == 0x55);
    assert(!pci_dma_map(first, RAM_BASE + page - 1, 2, DMA_RW)); /* RAM to ROM. */
    assert(!pci_dma_map(first, RAM_BASE + page, 1, DMA_RW));
    assert(!pci_dma_map(first, RAM_BASE, 0, DMA_RW));
    assert(!pci_dma_map(first, UINT64_MAX - 3, 8, DMA_RW));
    assert(!pci_dma_map(first, ECAM, 4, DMA_RW));
    assert(!pci_dma_map(first, MMIO, 4, DMA_RW));
    store(CFG + PCI_COMMAND, ENABLE, 2);
}

static void test_atomic(size_t page) {
    unsigned exp = capability(PCI_CAP_ID_EXP, 0);
    unsigned ctrl = exp + PCI_EXP_DEVCTL2;
    assert(!pci_atomic_enabled(first));
    assert(!pci_dma_atomic_map(first, RAM_BASE, 8, DMA_FETCH_ADD));
    store(ctrl, UINT32_MAX, 2);
    assert(load(ctrl, 2) == PCI_EXP_DEVCTL2_ATOMIC_REQ);
    assert(!load(exp + PCI_EXP_DEVCAP2, 4)); /* Not a peer completer. */
    assert(pci_atomic_enabled(first));
    assert(!pci_dma_atomic_map(first, RAM_BASE + 4, 8, DMA_FETCH_ADD));
    assert(dma_atomic_supported(DMA_SWAP, 16) && !pci_atomic_supported(DMA_SWAP, 16));
    assert(!pci_dma_atomic_map(first, RAM_BASE, 16, DMA_SWAP));
    assert(!pci_dma_atomic_map(first, RAM_BASE, 16, DMA_FETCH_ADD));
    assert(!pci_dma_atomic_map(first, RAM_BASE, 2, DMA_CAS));
    assert(!pci_dma_atomic_map(first, RAM_BASE, 4, DMA_ATOMIC_NONE));
    assert(!pci_dma_atomic_map(first, RAM_BASE + page, 4, DMA_CAS)); /* ROM. */
    assert(!pci_dma_atomic_map(first, MMIO, 4, DMA_SWAP));
    store(CFG + PCI_COMMAND, PCI_COMMAND_MEMORY, 2);
    assert(!pci_dma_atomic_map(first, RAM_BASE, 4, DMA_CAS));
    store(CFG + PCI_COMMAND, ENABLE, 2);
    unsigned pm = capability(PCI_CAP_ID_PM, 0) + PCI_PM_CTRL;
    store(pm, 3, 1);
    assert(!pci_dma_atomic_map(first, RAM_BASE, 4, DMA_CAS));
    store(pm, 0, 1);

    uint8_t* p = pci_dma_atomic_map(first, RAM_BASE, 8, DMA_FETCH_ADD);
    assert(p);
    stq_le_p(p, 0x2fffffffeULL);
    uint32_t value[4] = {4, 0, 0, 0};
    assert(dma_atomic_update(p, DMA_FETCH_ADD, 8, value, NULL));
    assert(value[0] == 0xfffffffe && value[1] == 2 && ldq_le_p(p) == 0x300000002ULL);
    p = pci_dma_atomic_map(first, RAM_BASE, 4, DMA_SWAP);
    assert(dma_atomic_update(p, DMA_SWAP, 4, value, NULL));
    assert(value[0] == 2 && ldq_le_p(p) == 0x3fffffffeULL);
    p = pci_dma_atomic_map(first, RAM_BASE, 16, DMA_CAS);
    assert(p);
    stq_le_p(p + 8, 0x1234567887654321ULL);
    uint32_t compare[4] = {0xfffffffe, 3, 0x87654321, 0x12345679};
    assert(!dma_atomic_update(p, DMA_CAS, 16, value, compare));
    assert(value[3] == 0x12345678 && ldq_le_p(p) == 0x3fffffffeULL);
    assert(dma_atomic_update(p, DMA_CAS, 16, compare, value));
    assert(compare[3] == 0x12345678 && ldq_le_p(p + 8) == 0x1234567987654321ULL);
    p = pci_dma_atomic_map(first, RAM_BASE, 4, DMA_CAS);
    assert(p);
    stl_le_p(p, 42);
    uint32_t desired = 7, expected = 6;
    assert(!dma_atomic_update(p, DMA_CAS, sizeof(desired), &desired, &expected));
    assert(desired == 42 && ldl_le_p(p) == 42);
    expected = desired;
    desired = 7;
    assert(dma_atomic_update(p, DMA_CAS, sizeof(desired), &desired, &expected));
    assert(desired == 42 && ldl_le_p(p) == 7);
    store(ctrl, 0, 2);
    assert(!pci_dma_atomic_map(first, RAM_BASE, 16, DMA_CAS));
}

static void test_intx(void) {
    /* Slots 1 and 5 share the same wire. Each has its own status bit. */
    pci_notify(first, 0);
    pci_set_irq(peer, true);
    pci_set_irq(first, false);
    assert(pins[1] && !(load(CFG + PCI_STATUS, 2) & PCI_STATUS_INTERRUPT));
    pci_set_irq(peer, false);
    assert(!pins[1]);
    pci_set_irq(first, true);
    store(CFG + PCI_COMMAND, ENABLE | PCI_COMMAND_INTX_DISABLE, 2);
    assert(!pins[1] && (load(CFG + PCI_STATUS, 2) & PCI_STATUS_INTERRUPT));
    store(CFG + PCI_COMMAND, ENABLE, 2);
    assert(pins[1] && !pins[0] && !pins[2] && !pins[3]);
}

static void enable_msi(uint64_t cap) {
    store(cap + PCI_MSI_ADDRESS_LO, (uint32_t)MSG_ADDR | 3, 4);
    store(cap + PCI_MSI_ADDRESS_HI, MSG_ADDR >> 32, 4);
    store(cap + PCI_MSI_DATA_64, 0xabcd, 2);
    store(cap + PCI_MSI_FLAGS, PCI_MSI_FLAGS_ENABLE, 2);
}

static void test_msi(uint64_t cap) {
    enable_msi(cap);
    assert(load(cap + PCI_MSI_FLAGS, 2) == (PCI_MSI_FLAGS_64BIT | PCI_MSI_FLAGS_ENABLE));
    assert(!pins[1] && pci_msi_enabled(first));
    pci_notify(first, 0);
    assert(messages == 1 && message_address == MSG_ADDR && message_data == 0xabcd);
    store(CFG + PCI_COMMAND, PCI_COMMAND_MEMORY, 2);
    pci_notify(first, 0);
    assert(!pci_dma_msi(first, MSG_ADDR, 0xabcd));
    assert(messages == 1);
    store(CFG + PCI_COMMAND, ENABLE, 2);
    assert(!pci_dma_msi(first, MSG_ADDR + 4, 0xabcd));
    assert(!pci_dma_msi(first, MSG_ADDR, 0x1234));
    assert(pci_dma_msi(first, MSG_ADDR, 0xabcd));
    assert(messages == 2 && message_address == MSG_ADDR && message_data == 0xabcd);
}

static void test_msix(uint64_t cap, uint32_t bar) {
    const unsigned vector = VECTORS - 1;
    unsigned sent = messages;
    uint64_t entry = bar + MSIX_TABLE + vector * PCI_MSIX_ENTRY_SIZE;
    uint64_t mask = entry + PCI_MSIX_ENTRY_VECTOR_CTRL;
    uint64_t pending = bar + PBA + 8;
    uint64_t flags = cap + PCI_MSIX_FLAGS;
    assert(load(cap + PCI_MSIX_TABLE, 4) == (MSIX_TABLE | 2));
    assert(load(cap + PCI_MSIX_PBA, 4) == (PBA | 2));
    store(flags, PCI_MSIX_FLAGS_ENABLE, 2);
    assert(load(flags, 2) == (PCI_MSIX_FLAGS_ENABLE | vector));
    assert(!pci_msi_enabled(first) && pci_msix_enabled(first));
    assert(!pci_dma_msi(first, MSG_ADDR, 0xabcd));
    store(entry, MSG_ADDR + 0x1000, 8);
    store(entry + PCI_MSIX_ENTRY_DATA, 0x12345678, 4);
    assert(load(mask, 4) == 1);
    pci_notify(first, VECTORS); /* Ignore an out-of-range index. */
    assert(!load(pending, 8));
    pci_notify(first, vector);
    pci_notify(first, vector);
    store(pending, 0, 8); /* Read-only PBA. */
    assert(messages == sent && !load(bar + PBA, 8) && load(pending, 8) == 1);

    /* Unmask a vector underneath the function mask. A single message
     * must be replayed once both masks are clear. */
    store(flags, PCI_MSIX_FLAGS_ENABLE | PCI_MSIX_FLAGS_MASKALL, 2);
    store(mask, 0, 4);
    assert(messages == sent && load(pending, 8) == 1);
    store(flags, PCI_MSIX_FLAGS_ENABLE, 2);
    assert(messages == sent + 1 && !load(pending, 8));
    assert(message_address == MSG_ADDR + 0x1000 && message_data == 0x12345678);
    store(mask, 1, 4);
    pci_notify(first, vector);
    assert(messages == sent + 1);
    store(mask, 0, 4);
    assert(messages == sent + 2 && !load(pending, 8));
    store(CFG + PCI_COMMAND, PCI_COMMAND_MEMORY, 2);
    pci_notify(first, vector);
    assert(messages == sent + 2 && load(pending, 8) == 1);
    store(CFG + PCI_COMMAND, ENABLE, 2);
    assert(messages == sent + 3 && !load(pending, 8));

    store(flags, 0, 2);
    assert(!pins[1] && pci_msi_enabled(first));
    store(capability(PCI_CAP_ID_MSI, 0) + PCI_MSI_FLAGS, 0, 2);
    assert(pins[1]); /* INTx request survived both delivery modes. */

    /* Leave a masked pending message for reset to discard. */
    store(flags, PCI_MSIX_FLAGS_ENABLE, 2);
    store(mask, 1, 4);
    pci_notify(first, vector);
    assert(load(pending, 8) == 1);
}

static void test_aperture(PCIHostConfig host) {
    /* In the PC's 768 MiB window, a 512 MiB BAR fits only at the
     * bottom. All smaller BARs must reuse the upper alignment gap. */
    host.mmio = (PCIWindow){0xc0000000, 0x30000000};
    host.legacy_config = false;
    populate(&host, PCI_MAX_FUNCTIONS, true);
    io_bus_reset(&machine.io);
    assert(!io_can_read(&machine.io, IO_PORT, CF8, 4));
    uint32_t bar0 = load(CFG + PCI_BASE_ADDRESS_0, 4);
    uint32_t bar2 = load(CFG + PCI_BASE_ADDRESS_2, 4);
    uint32_t bar4 = load(CFG + PCI_BASE_ADDRESS_4, 4) & PCI_BASE_ADDRESS_MEM_MASK;
    assert(bar0 == (host.mmio.base | BAR_FLAGS));
    assert(bar2 >= 0xe0000000 && bar2 <= 0xeff00000 && !(bar2 & 0xfffff));
    assert(bar4 >= 0xe0000000 && bar4 <= 0xee000000 && !(bar4 & 0x1ffffff));
    assert(bar2 < bar4 || bar2 >= bar4 + (32 << 20));
    /* No aliasing between the small functions, including slot 31. */
    for (unsigned i = 2; i <= PCI_MAX_FUNCTIONS; i++) {
        unsigned cfg = ECAM + (i << 15);
        assert(load(cfg + PCI_DEVICE_ID, 2) == i);
        store(load(cfg + PCI_BASE_ADDRESS_0, 4), i, 4);
    }
    for (unsigned i = 2; i <= PCI_MAX_FUNCTIONS; i++) {
        assert(load(load(ECAM + (i << 15) + PCI_BASE_ADDRESS_0, 4), 4) == i);
    }
    machine_destroy(&machine);
    assert(destroyed == 5 + PCI_MAX_FUNCTIONS);
}

static uint64_t bar64(unsigned reg) {
    return (load(reg + 4, 4) << 32) | (load(reg, 4) & PCI_BASE_ADDRESS_MEM_MASK);
}

static bool in_low_window(uint64_t addr) {
    return addr - MMIO < WINDOW;
}

static uint32_t tick(void* opaque) {
    (*(unsigned*)opaque)++;
    return 0;
}

static void test_power(DeviceTimer* timer, unsigned* ticks, uint64_t bar, uint32_t rom) {
    unsigned pm = capability(PCI_CAP_ID_PM, 0);
    unsigned ctrl = pm + PCI_PM_CTRL;
    unsigned devctl = capability(PCI_CAP_ID_EXP, 0) + PCI_EXP_DEVCTL;
    unsigned before = resets;
    uint16_t pmc = load(pm + PCI_PM_PMC, 2);
    assert((pmc & PCI_PM_CAP_VER_MASK) == 3);
    assert(!(pmc & (PCI_PM_CAP_D1 | PCI_PM_CAP_D2 | PCI_PM_CAP_PME_MASK)));
    assert(load(ctrl, 2) == PCI_PM_CTRL_NO_SOFT_RESET && pci_in_d0(first));
    store(ctrl, 1, 1);
    assert(pci_in_d0(first));
    store(devctl + PCI_EXP_DEVCTL2 - PCI_EXP_DEVCTL, PCI_EXP_DEVCTL2_ATOMIC_REQ, 2);
    assert(pci_dma_atomic_map(first, RAM_BASE, 4, DMA_SWAP) == machine_ram_ptr(&machine, RAM_BASE, 4));
    assert(!pci_dma_atomic_map(first, MMIO, 4, DMA_FETCH_ADD));
    uint8_t byte = 0x83;
    assert(dma_write(&first->dma, RAM_BASE, &byte, 1));
    assert(!pci_dma_map(first, bar, 1, DMA_READ));
    assert(!pci_dma_map(peer, rom, 1, DMA_WRITE));
    store(bar, 0x4455, 4);
    assert(load(rom, 2) == 0xaa55);
    pci_set_irq(first, true);
    pci_set_irq(peer, true);
    assert(pins[1] && pins[2]);
    device_timer_schedule(timer, 8);
    now += 3;

    /* A combined 32-bit write must ignore read-only PME and data bits. */
    store(ctrl, UINT32_MAX, 4);
    store(ctrl, 2, 1);
    assert(load(ctrl, 4) == (PCI_PM_CTRL_NO_SOFT_RESET | 3) && !pci_in_d0(first));
    assert(!pins[1] && pins[2]);
    assert(load(bar, 4) == UINT32_MAX && load(rom, 2) == UINT16_MAX);
    store(bar, 0, 4);
    assert(!pci_dma_map(first, RAM_BASE, 1, DMA_WRITE));
    assert(!pci_dma_atomic_map(first, RAM_BASE, 4, DMA_SWAP));
    byte = 0;
    assert(dma_read(&peer->dma, RAM_BASE, &byte, 1) && byte == 0x83);
    store(devctl, PCI_EXP_DEVCTL_BCR_FLR, 2);
    assert(!(load(devctl, 2) & PCI_EXP_DEVCTL_BCR_FLR));
    assert(!pci_in_d0(first) && resets == before);
    assert(machine_timer_deadline(&machine, now, true) == UINT64_MAX);
    now += 100;
    machine_run_events(&machine, now);
    assert(!*ticks);
    assert(io_bus_poll(&machine.io, -1, 0) == 0);
    Endpoint *a = (Endpoint*)first, *b = (Endpoint*)peer;
    assert(!a->prepared && !a->dispatched && b->prepared == 1 && b->dispatched == 1);

    store(ctrl, 0, 1);
    assert(pci_in_d0(first) && resets == before && pins[1] && pins[2]);
    assert(load(bar, 4) == 0x4455 && load(rom, 2) == 0xaa55);
    assert(pci_dma_map(first, RAM_BASE, 1, DMA_WRITE));
    assert(io_bus_poll(&machine.io, -1, 0) == 0);
    assert(a->prepared == 1 && a->dispatched == 1);
    assert(machine_timer_deadline(&machine, now, true) == now + 5);
    now += 5;
    machine_run_events(&machine, now);
    assert(*ticks == 1);
}

static void test_power_irqs(uint32_t msix) {
    unsigned pm = capability(PCI_CAP_ID_PM, 0) + PCI_PM_CTRL;
    unsigned flags = capability(PCI_CAP_ID_MSIX, 0) + PCI_MSIX_FLAGS;
    unsigned entry = msix + MSIX_TABLE, pending = msix + PBA;
    unsigned sent = messages;
    enable_msi(capability(PCI_CAP_ID_MSI, 0));
    store(pm, 3, 2);
    pci_notify(first, 0);
    assert(!pci_dma_msi(first, MSG_ADDR, 0xabcd));
    store(pm, 0, 2);
    assert(messages == sent && !pins[1]);

    /* A pending MSI-X must wait for both D0 and bus mastering. */
    store(flags, PCI_MSIX_FLAGS_ENABLE, 2);
    store(entry, MSG_ADDR, 8);
    store(entry + PCI_MSIX_ENTRY_DATA, 0x12345678, 4);
    store(entry + PCI_MSIX_ENTRY_VECTOR_CTRL, 0, 4);
    store(pm, 3, 1);
    pci_notify(first, 0);
    assert(load(pending, 8) == UINT64_MAX);
    store(pm, 0, 1);
    assert(messages == sent + 1 && !load(pending, 8));
    assert(message_address == MSG_ADDR && message_data == 0x12345678);
    store(pm, 3, 1);
    pci_notify(first, 0);
    store(CFG + PCI_COMMAND, PCI_COMMAND_MEMORY, 2);
    store(pm, 0, 1);
    assert(messages == sent + 1 && load(pending, 8) == 1);
    store(CFG + PCI_COMMAND, ENABLE, 2);
    assert(messages == sent + 2 && !load(pending, 8));
    store(flags, PCI_MSIX_FLAGS_ENABLE | PCI_MSIX_FLAGS_MASKALL, 2);
    pci_notify(first, 0);
    assert(load(pending, 8) == 1);
}

static void test_lifecycle(PCIHostConfig host, size_t page) {
    static const uint8_t image[4096] = {0x55, 0xaa};
    const unsigned other = ECAM + (2 << 15);
    DeviceTimer timer, second;
    unsigned ticks = 0;
    assert(machine_map_ram(&machine, RAM_BASE, page));
    host.high_mmio = pci_high_mmio_window(&machine, 40, 0);
    PCIBus* bus = pci_host_new(&machine, &host);
    assert(bus);
    first = endpoint(bus, 1);
    peer = endpoint(bus, 2);
    assert(pci_register_bar(first, 0, BAR_SIZE, BAR_FLAGS));
    assert(pci_register_bar(first, 2, SZ_4K, 0));
    assert(pci_register_bar(peer, 0, SZ_4K, 0));
    assert(pci_register_rom(first, image, sizeof(image)));
    assert(pci_add_msi(first) && pci_add_msix(first, 1, 2, MSIX_TABLE, PBA));
    assert(pci_timer_init(first, &timer, tick, &ticks, false));
    assert(pci_timer_init(first, &second, tick, &ticks, false));
    assert(!pci_timer_init(first, &timer, tick, &ticks, false) && errno == EEXIST);
    assert(!pci_timer_init(peer, &second, tick, &ticks, false) && errno == EEXIST);
    assert(second.next == &timer && machine.timer_count == 2);
    add_ext_caps(first);
    assert(pci_assign_bars(bus));
    io_bus_reset(&machine.io);
    unsigned before = resets;
    unsigned exp = capability(PCI_CAP_ID_EXP, 0);
    uint64_t bar = bar64(CFG + PCI_BASE_ADDRESS_0);
    unsigned rom = load(CFG + PCI_ROM_ADDRESS, 4);
    unsigned msix = load(CFG + PCI_BASE_ADDRESS_2, 4);
    unsigned sibling = load(other + PCI_BASE_ADDRESS_0, 4);
    assert(load(exp + PCI_EXP_DEVCAP, 4) & PCI_EXP_DEVCAP_FLR);
    store(CFG + PCI_COMMAND, ENABLE, 2);
    store(other + PCI_COMMAND, ENABLE, 2);
    store(CFG + PCI_ROM_ADDRESS, rom | PCI_ROM_ADDRESS_ENABLE, 4);
    store(sibling, 0x1122, 4);
    test_ext_config(other);
    device_timer_schedule(&second, 64);
    device_timer_kick(&second);
    assert(guest_timer_expire(&second.guest) == now + 1);
    ++now;
    device_timer_kick(&second);
    assert(guest_timer_expire(&second.guest) == now);
    device_timer_schedule(&second, 64);
    device_timer_set_paused(&second, true);
    device_timer_kick(&second);
    assert(second.remaining == 1 && !device_timer_pending(&second));
    device_timer_set_paused(&second, false);
    assert(guest_timer_expire(&second.guest) == now + 1);
    device_timer_schedule(&second, 12);
    test_power(&timer, &ticks, bar, rom);
    assert(machine_timer_deadline(&machine, now, true) == now + 4);
    test_power_irqs(msix);

    /* Issue FLR by byte. Only this function loses its runtime state. */
    unsigned sent = messages;
    uint64_t serial = serial_number(CFG);
    device_timer_schedule(&timer, 1);
    store(exp + PCI_EXP_DEVCTL + 1, PCI_EXP_DEVCTL_BCR_FLR >> 8, 1);
    assert(resets == before + 1 && !pins[1] && pins[2]);
    assert(load(sibling, 4) == 0x1122 && pci_dma_map(peer, RAM_BASE, 1, DMA_READ));
    assert(!(load(exp + PCI_EXP_DEVCTL, 2) & PCI_EXP_DEVCTL_BCR_FLR));
    assert(serial_number(CFG) == serial);
    assert(!load(CFG + PCI_COMMAND, 2) && !pci_dma_map(first, RAM_BASE, 1, DMA_WRITE));
    assert(!pci_msi_enabled(first) && !pci_msix_enabled(first));
    assert(load(CFG + PCI_BASE_ADDRESS_0, 4) == BAR_FLAGS && !bar64(CFG + PCI_BASE_ADDRESS_0));
    assert(!load(CFG + PCI_BASE_ADDRESS_2, 4) && !load(CFG + PCI_ROM_ADDRESS, 4));
    assert(load(bar, 4) == UINT32_MAX && load(rom, 2) == UINT16_MAX);
    assert(load(CFG + LAST, 4) == 0x005aff00);
    assert(machine_timer_deadline(&machine, now, true) == UINT64_MAX);
    machine_run_events(&machine, ++now);
    assert(ticks == 1);
    store(CFG + PCI_BASE_ADDRESS_0, bar, 4);
    store(CFG + PCI_BASE_ADDRESS_1, bar >> 32, 4);
    store(CFG + PCI_BASE_ADDRESS_2, msix, 4);
    store(CFG + PCI_COMMAND, ENABLE, 2);
    assert(!load(bar, 4) && !load(msix + PBA, 8) && !load(msix + MSIX_TABLE, 8));
    assert(load(msix + MSIX_TABLE + PCI_MSIX_ENTRY_VECTOR_CTRL, 4) == 1);
    assert(messages == sent && !pins[1]);

    /* A machine reset restores the firmware map even from D3hot. */
    store(CFG + LAST, 0, 4);
    device_timer_schedule(&timer, 5);
    store(capability(PCI_CAP_ID_PM, 0) + PCI_PM_CTRL, 3, 2);
    io_bus_reset(&machine.io);
    assert(resets == before + 3 && pci_in_d0(first) && !pins[2]);
    assert(machine_timer_deadline(&machine, now, true) == UINT64_MAX);
    assert(load(CFG + LAST, 4) == 0x005aff00);
    assert(load(CFG + PCI_ROM_ADDRESS, 4) == rom);
    assert(bar64(CFG + PCI_BASE_ADDRESS_0) == bar && !load(sibling, 4));
    machine_destroy(&machine);
}

static void test_high_window(size_t page) {
    /* A low reserved mapping can follow the highest RAM bank. */
    const uint64_t limit = UINT64_C(1) << 36;
    assert(!pci_high_mmio_window(&machine, 32, 0).size);
    PCIWindow big = pci_high_mmio_window(&machine, 40, 257ULL * SZ_1G);
    assert(big.base == 512ULL * SZ_1G && big.size == big.base);
    assert(machine_reserve_memory(&machine, 4 * page));
    assert(machine_map_ram_range(&machine, limit / 2, 0, page, MEMORY_RAM));
    assert(machine_map_ram_range(&machine, 0, page, page, MEMORY_RAM_RESERVED));
    PCIWindow high = pci_high_mmio_window(&machine, 40, 0);
    assert(high.size == limit / 2 && high.base == limit);
    high = pci_high_mmio_window(&machine, 36, 0);
    assert(high.size == limit / 4 && high.base + high.size == limit);
    assert(machine_map_ram_range(&machine, limit - SZ_1G - page, 2 * page, page, MEMORY_RAM));
    high = pci_high_mmio_window(&machine, 36, 0);
    assert(high.size == SZ_1G && high.base == limit - SZ_1G);
    assert(machine_map_rom(&machine, high.base, 3 * page, page, NULL, 0));
    assert(!pci_high_mmio_window(&machine, 36, 0).size);
    machine_destroy(&machine);
}

static void test_high_decode(PCIHostConfig host) {
    host.high_mmio = (PCIWindow){SZ_2G, SZ_1G};
    assert(!pci_host_new(&machine, &host) && errno == EINVAL);
    assert(!io_region_count(&machine.io) && !machine.line_count);
    host.high_mmio = pci_high_mmio_window(&machine, 40, 0);
    const uint64_t high = host.high_mmio.base, end = high + host.high_mmio.size;
    const unsigned reg = CFG + PCI_BASE_ADDRESS_0;
    populate(&host, 1, false);
    io_bus_reset(&machine.io);
    uint64_t bar = bar64(reg);
    assert(bar >= high && bar <= end - BAR_SIZE && !(bar & (BAR_SIZE - 1)));
    assert(in_low_window(load(CFG + PCI_BASE_ADDRESS_2, 4)));
    assert(!io_can_read(&machine.io, IO_MMIO, high - 1, 1));
    assert(!io_can_write(&machine.io, IO_MMIO, end - 4, 0, 8));
    assert(!io_can_read(&machine.io, IO_MMIO, end, 1));
    store(bar, 0x11223344, 4);
    store(bar + 12, RAM_BASE, 8);
    assert(load(bar + 12, 8) == RAM_BASE);
    assert(!io_can_read(&machine.io, IO_MMIO, bar + BAR_SIZE - 4, 8));

    /* Hold the low dword constant while moving between the two windows
     * and an unmapped gap. A truncated high dword would alias the low BAR. */
    uint64_t target = high + SZ_4G + MMIO;
    store(reg, MMIO, 4);
    io_port_write(&machine.io, CF8, 0x80000800 | PCI_BASE_ADDRESS_1, 4);
    io_port_write(&machine.io, CFC, target >> 32, 4);
    assert(bar64(reg) == target && load(target, 4) == 0x11223344);
    assert(load(MMIO, 4) == UINT32_MAX && load(bar, 4) == UINT32_MAX);
    store(reg + 4, 1, 4);
    assert(io_write(&machine.io, IO_MMIO, SZ_4G + MMIO, 1, 4) == IO_UNMAPPED);
    assert(load(target, 4) == UINT32_MAX && load(MMIO, 4) == UINT32_MAX);
    store(reg + 4, 0, 4);
    assert(load(MMIO, 4) == 0x11223344);
    io_bus_reset(&machine.io);
    assert(bar64(reg) == bar && !load(bar, 8) && load(MMIO, 4) == UINT32_MAX);
    machine_destroy(&machine);
}

static void test_high_assignment(PCIHostConfig host) {
    static const uint8_t image[4096] = {0x55, 0xaa};
    host.high_mmio = pci_high_mmio_window(&machine, 40, 0);
    PCIBus* bus = pci_host_new(&machine, &host);
    assert(bus);
    PCIDevice* dev = endpoint(bus, 1);
    const uint64_t size = 2 * SZ_4G;
    assert(pci_register_bar(dev, 0, size, BAR_FLAGS));
    assert(pci_register_bar(dev, 2, SZ_4K, PCI_BAR_64));
    assert(pci_register_bar(dev, 4, SZ_4K, PCI_BAR_PREFETCH));
    assert(pci_register_rom(dev, image, sizeof(image)));
    PCIDevice* other = endpoint(bus, 2);
    unsigned second = ECAM + (other->devfn << 12);
    assert(pci_register_bar(other, 0, SZ_4K, 0));
    assert(pci_assign_bars(bus));
    uint64_t base = bar64(CFG + PCI_BASE_ADDRESS_0);
    assert(base >= host.high_mmio.base && !(base & (size - 1)));
    assert(load(base + size - 8, 8) == size - 8);
    assert(in_low_window(bar64(CFG + PCI_BASE_ADDRESS_2)));
    assert(in_low_window(load(CFG + PCI_BASE_ADDRESS_4, 4)));
    uint32_t rom = load(CFG + PCI_ROM_ADDRESS, 4);
    assert(in_low_window(rom));
    store(CFG + PCI_ROM_ADDRESS, rom | PCI_ROM_ADDRESS_ENABLE, 4);
    assert(load(rom, 2) == 0xaa55);

    /* An unassigned 8 GiB BAR must not shadow the low ROM or another
     * function. Peer requests use the same live BAR decode. */
    uint32_t sibling = load(second + PCI_BASE_ADDRESS_0, 4);
    store(second + PCI_COMMAND, ENABLE, 2);
    store(sibling, 0x12345678, 4);
    assert(pci_peer_bar(other, base + size - 1, 0, size - 1) == dev);
    store(CFG + PCI_BASE_ADDRESS_1, 0, 4);
    assert(!bar64(CFG + PCI_BASE_ADDRESS_0));
    assert(load(rom, 2) == 0xaa55 && load(sibling, 4) == 0x12345678);
    assert(!pci_peer_bar(other, rom, 0, rom));
    assert(!pci_peer_bar(other, base, 0, 0));
    machine_destroy(&machine);

    /* Two 512 MiB BARs exactly fill one aperture. With a low preference,
     * retry before the 32-bit BARs run out of space. Smaller prefetchable
     * BARs may then use the low window once the high one is full. */
    host.high_mmio.size = SZ_1G;
    host.prefer_low = true;
    populate(&host, 1, true);
    assert(in_low_window(bar64(CFG + PCI_BASE_ADDRESS_0)));
    machine_destroy(&machine);
    bus = pci_host_new(&machine, &host);
    assert(bus);
    large_bars(endpoint(bus, 1));
    large_bars(endpoint(bus, 2));
    assert(pci_assign_bars(bus));
    for (unsigned slot = 1; slot <= 2; slot++) {
        unsigned cfg = ECAM + (slot << 15);
        uint64_t large = bar64(cfg + PCI_BASE_ADDRESS_0);
        assert(large >= host.high_mmio.base && large < host.high_mmio.base + SZ_1G);
        assert(in_low_window(load(cfg + PCI_BASE_ADDRESS_2, 4)));
        assert(in_low_window(bar64(cfg + PCI_BASE_ADDRESS_4)));
        store(large, slot, 4);
    }
    assert(load(bar64(CFG + PCI_BASE_ADDRESS_0), 4) == 1);
    machine_destroy(&machine);

    /* A ROM and a 32-bit BAR cannot share a lone 4 KiB low page. */
    host.mmio.size = SZ_4K;
    bus = pci_host_new(&machine, &host);
    assert(bus);
    dev = endpoint(bus, 1);
    assert(pci_register_bar(dev, 0, SZ_4K, 0));
    assert(pci_register_rom(dev, image, sizeof(image)));
    assert(!pci_assign_bars(bus) && errno == ENOSPC);
    assert(!load(CFG + PCI_BASE_ADDRESS_0, 4) && !load(CFG + PCI_ROM_ADDRESS, 4));
    assert(!(load(CFG + PCI_COMMAND, 2) & PCI_COMMAND_MEMORY));
    machine_destroy(&machine);
}

static void test_rebar(PCIHostConfig host) {
    const unsigned reg = CFG + PCI_BASE_ADDRESS_0, cap = CFG + VSEC1;
    const unsigned ctrl = cap + PCI_REBAR_CTRL;
    const uint64_t large = 8ULL * SZ_1G;
    host.high_mmio = pci_high_mmio_window(&machine, 40, 0);
    PCIBus* bus = pci_host_new(&machine, &host);
    assert(bus);
    PCIDevice* dev = endpoint(bus, 1);
    assert(pci_register_bar(dev, 0, SZ_2M, BAR_FLAGS));
    assert(pci_register_bar(dev, 2, SZ_1M, 0));
    uint32_t mask[PCI_BAR_COUNT] = {[0] = 1 << 13, [2] = 3};
    assert(!pci_add_rebar(dev, mask)); /* Missing reset size. */
    mask[0] |= 3;
    mask[2] |= 1 << 12;
    assert(!pci_add_rebar(dev, mask)); /* 4 GiB in a 32-bit BAR. */
    mask[2] = 3;
    assert(pci_add_rebar(dev, mask));
    assert(!pci_add_rebar(dev, mask));
    assert(!pci_add_msix(dev, 1, 0, SZ_1M, PBA)); /* Beyond smallest size. */
    assert(pci_add_msix(dev, 1, 0, MSIX_TABLE, PBA));

    PCIDevice* other = endpoint(bus, 2);
    assert(pci_register_bar(other, 0, SZ_2M, BAR_FLAGS));
    assert(pci_add_msix(other, 1, 0, 0, SZ_1M));
    mask[2] = 0;
    assert(!pci_add_rebar(other, mask)); /* Same check if registered last. */
    assert(pci_assign_bars(bus));
    io_bus_reset(&machine.io);
    const uint64_t original = bar64(reg);
    assert(ext_capability(PCI_EXT_CAP_ID_REBAR) == cap);
    assert(load(cap + PCI_REBAR_CAP, 4) == mask[0] << 4);
    assert(load(ctrl, 4) == ((2 << PCI_REBAR_CTRL_NBAR_SHIFT) | 0x100));
    assert(load(ctrl + 8, 4) == 2);
    store(ctrl, UINT32_MAX, 4);
    store(ctrl + 1, 13, 1); /* Must first disable memory decode. */
    assert(load(ctrl + 1, 1) == 1 && pci_bar_size(dev, 0) == SZ_2M);
    store(CFG + PCI_COMMAND, 0, 2);
    store(ctrl, 2 << 8, 4);
    assert(load(ctrl + 1, 1) == 1); /* Unsupported. */
    const unsigned pm = capability(PCI_CAP_ID_PM, 0) + PCI_PM_CTRL;
    store(pm, 3, 1);
    store(ctrl, 13 << 8, 4);
    assert(load(ctrl + 1, 1) == 1);
    store(pm, 0, 1);
    store(reg, 0xffffffff, 4);
    store(reg + 4, 0xffffffff, 4);
    store(ctrl + 1, 13, 1);
    assert(load(ctrl + 1, 1) == 13 && pci_bar_size(dev, 0) == large);
    assert(bar64(reg) == -large && load(reg, 4) == BAR_FLAGS);
    store(ctrl + 8, 0x1ff, 2);
    store(reg + 8, 0xffffffff, 4);
    assert(load(ctrl + 8, 4) == 0x102 && load(reg + 8, 4) == (uint32_t)-SZ_2M);
    const uint64_t base = host.high_mmio.base + large;
    store(reg + 4, base >> 32, 4);
    store(CFG + PCI_COMMAND, ENABLE, 2);
    assert(load(base + large - 8, 8) == large - 8);
    assert(load(base + large, 8) == UINT64_MAX);

    /* Restoring the smaller firmware BAR must recover all address bits.
     * Growing a low assignment can subsequently align it back to zero. */
    io_bus_reset(&machine.io);
    assert(bar64(reg) == original && pci_bar_size(dev, 0) == SZ_2M);
    store(CFG + PCI_COMMAND, 0, 2);
    store(reg, MMIO, 4);
    store(reg + 4, 0, 4);
    store(ctrl + 1, 13, 1);
    store(CFG + PCI_COMMAND, ENABLE, 2);
    assert(!bar64(reg) && pci_bar_size(dev, 0) == large);
    assert(load(MMIO, 4) == UINT32_MAX);

    unsigned flr = capability(PCI_CAP_ID_EXP, 0) + PCI_EXP_DEVCTL;
    store(flr, PCI_EXP_DEVCTL_BCR_FLR, 2);
    assert(!bar64(reg) && pci_bar_size(dev, 0) == SZ_2M && pci_bar_size(dev, 2) == SZ_1M);
    store(ctrl, 0, 4);
    store(reg, 0xffffffff, 4);
    assert(load(reg, 4) == ((uint32_t)-SZ_1M | BAR_FLAGS));
    io_bus_reset(&machine.io);
    assert(bar64(reg) == original && pci_bar_size(dev, 0) == SZ_2M);
    machine_destroy(&machine);
}

static void test_rom(PCIHostConfig host) {
    static const PCIDeviceOps ops = {
        .name = "rom-test",
        .read = read_reg,
        .write = write_reg,
    };
    static const uint8_t image[4096] = {
        0x55,
        0xaa,
        [0x18] = 0x20,
        [0x20] = 'P',
        'C',
        'I',
        'R',
        [0x2a] = 0x18,
        [0x30] = 8,
        [0x35] = 0x80,
        [4095] = 0x42,
    };
    uint32_t reg = CFG + PCI_ROM_ADDRESS;
    uint32_t second = CFG + (1 << 15);
    PCIBus* bus = pci_host_new(&machine, &host);
    assert(bus);
    PCIDevice* dev = pci_device_new(bus, sizeof(Endpoint), &ops, 0x1234, 1, 0xff0000, 0);
    assert(pci_device_finish(dev, true));
    PCIDevice* other = pci_device_new(bus, sizeof(Endpoint), &ops, 0x1234, 2, 0xff0000, 0);
    assert(pci_device_finish(other, true));
    assert(dev && other);
    assert(!pci_register_rom(dev, NULL, sizeof(image)));
    assert(!pci_register_rom(dev, image, 1024));
    assert(!pci_register_rom(dev, image, 3072));
    assert(pci_register_rom(dev, image, sizeof(image)));
    assert(!pci_register_rom(dev, image, sizeof(image)));
    assert(!pci_register_bar(dev, 6, 4096, 0));
    assert(!pci_add_msix(dev, 1, 6, 0, 256));
    assert(pci_register_bar(dev, 0, sizeof(image), 0));
    assert(pci_register_bar(other, 0, sizeof(image), 0));
    assert(pci_assign_bars(bus));
    io_bus_reset(&machine.io);

    uint32_t base = load(reg, 4);
    uint32_t bar = load(second + PCI_BASE_ADDRESS_0, 4);
    assert(base >= MMIO && base <= (uint64_t)MMIO + WINDOW - sizeof(image));
    assert(!(base & (sizeof(image) - 1)) && base != bar);
    assert(base != load(CFG + PCI_BASE_ADDRESS_0, 4));
    assert(load(base, 4) == UINT32_MAX); /* Assigned but disabled. */
    store(second + PCI_ROM_ADDRESS, UINT32_MAX, 4);
    assert(!load(second + PCI_ROM_ADDRESS, 4));

    /* Linux sizes PCI_ROM_RESOURCE with the enable bit clear. */
    store(reg, PCI_ROM_ADDRESS_MASK, 4);
    assert(load(reg, 4) == 0xfffff000);
    store(reg, UINT32_MAX, 4);
    assert(load(reg, 4) == 0xfffff001);
    store(reg, base | 0xfff, 4);
    assert(load(reg, 4) == (base | PCI_ROM_ADDRESS_ENABLE));
    assert(load(base, 2) == 0xaa55);
    assert(load(base + 1, 2) == 0xaa);
    assert(!io_can_read(&machine.io, IO_MMIO, base + sizeof(image) - 3, 4));
    uint32_t pcir = base + load(base + 0x18, 2);
    assert(load(pcir, 4) == 0x52494350);
    assert(load(pcir + 0x10, 2) * 512 == sizeof(image));
    assert(load(pcir + 0x15, 1) == 0x80);
    store(base + sizeof(image) - 8, 0, 8);
    assert(load(base + sizeof(image) - 8, 8) == UINT64_C(0x4200000000000000));
    store(CFG + PCI_COMMAND, PCI_COMMAND_MASTER, 2);
    assert(load(base, 2) == 0xffff);
    store(CFG + PCI_COMMAND, PCI_COMMAND_MEMORY, 2);
    assert(load(base, 2) == 0xaa55);
    io_port_write(&machine.io, CF8, 0x80000800 | PCI_ROM_ADDRESS, 4);
    io_port_write(&machine.io, CFC, 0, 1);
    assert(load(reg, 4) == base && load(base, 2) == 0xffff);

    /* Relocation must not hide an ordinary BAR on a later function. */
    store(reg, bar | PCI_ROM_ADDRESS_ENABLE, 4);
    store(bar, 0x12345678, 4);
    assert(load(bar, 4) == 0x12345678);
    store(second + PCI_COMMAND, 0, 2);
    assert(load(bar, 2) == 0xaa55);
    io_bus_reset(&machine.io);
    assert(load(reg, 4) == base && load(base, 2) == 0xffff);
    store(reg, PCI_ROM_ADDRESS_ENABLE, 1);
    assert(load(base, 2) == 0xaa55);
    machine_destroy(&machine);

    /* A 64-bit BAR can use the upper half of this window. The ROM cannot. */
    host.mmio = (PCIWindow){SZ_4G - sizeof(image), 2 * sizeof(image)};
    bus = pci_host_new(&machine, &host);
    assert(bus);
    dev = pci_device_new(bus, sizeof(Endpoint), &ops, 0x1234, 1, 0xff0000, 0);
    assert(pci_device_finish(dev, true));
    assert(dev && pci_register_bar(dev, 0, sizeof(image), PCI_BAR_64));
    assert(pci_register_rom(dev, image, sizeof(image)));
    assert(pci_assign_bars(bus));
    assert(load(CFG + PCI_BASE_ADDRESS_1, 4) == 1);
    assert(load(reg, 4) == host.mmio.base);
    machine_destroy(&machine);
}

int main(void) {
    const size_t page = sysconf(_SC_PAGESIZE);
    PCIHostConfig host = test_host();
    assert(!io_region_count(&machine.io) && !machine.line_count);
    assert(machine_reserve_memory(&machine, 2 * page));
    assert(machine_map_ram_range(&machine, RAM_BASE, 0, page, MEMORY_RAM));
    assert(machine_map_rom(&machine, RAM_BASE + page, page, page, NULL, 0));
    populate(&host, 5, false);
    assert(machine_validate_address_space(&machine));
    io_bus_reset(&machine.io);
    assert(resets == 5);

    test_config();
    uint32_t bar = load(CFG + PCI_BASE_ADDRESS_0, 4) & PCI_BASE_ADDRESS_MEM_MASK;
    uint32_t msix = load(CFG + PCI_BASE_ADDRESS_2, 4);
    test_bars(bar, msix);
    test_dma(page);
    test_atomic(page);
    test_intx();
    test_msi(capability(PCI_CAP_ID_MSI, 0));
    test_msix(capability(PCI_CAP_ID_MSIX, 0), msix);

    store(CFG + PCI_BASE_ADDRESS_0, 0, 4);
    io_bus_reset(&machine.io);
    assert(resets == 10 && !pins[1]);
    assert(!io_port_read(&machine.io, CF8, 4));
    assert(!pci_dma_map(first, RAM_BASE, 4, DMA_RW));
    assert(load(CFG + PCI_BASE_ADDRESS_0, 4) == (bar | BAR_FLAGS));
    uint64_t entry = msix + MSIX_TABLE + (VECTORS - 1) * PCI_MSIX_ENTRY_SIZE;
    assert(!load(bar, 8) && !load(entry, 8) && !load(msix + PBA + 8, 8));
    assert(load(entry + PCI_MSIX_ENTRY_VECTOR_CTRL, 4) == 1);
    assert(!pci_msix_enabled(first) && !pci_msi_enabled(first));
    machine_destroy(&machine);
    assert(destroyed == 5);
    test_aperture(host);
    test_rom(host);
    test_rebar(host);
    test_high_window(page);
    test_high_decode(host);
    test_high_assignment(host);
    test_lifecycle(host, page);
    return 0;
}
