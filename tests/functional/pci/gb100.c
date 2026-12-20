/* Native GB100 protocol tests with synthetic DMA buffers. No CUDA tools
 * or GPU firmware needed. Exercise the guest-visible interfaces only. */
#include "qemu/osdep.h"
#include "host.h"
#include "hw/accel/accelerator.h"
#include "qemu/bswap.h"
#include "../b200/samples.h"

int qemu_loglevel;
FILE* logfile;

enum {
    PAGE = 4096,
    PAGES = 256,
    BOOT = 1,
    WPR = 2,
    RADIX = 3,
    REGIONS = 7,
    ARGS = 8,
    PAGES_TABLE = 9,
    CMD = 10,
    STAT = 74,
    EMEMC = 0x8f2ac0,
    EMEMD = 0x8f2ac4,
    HEAD = 0x8f2c00,
    TAIL = 0x8f2c04,
    REPLY = 0x8f2c80,
    END = 0x8f2c84,
};
static uint8_t* ram;
static uint64_t regs, inst;
static unsigned seq, put, received;

static uint64_t pa(unsigned page) {
    assert(page < PAGES);
    return RAM_BASE + page * PAGE;
}

static uint8_t* buf(unsigned page) {
    return ram + (pa(page) - RAM_BASE);
}

/* All protocol checks use the same private PCI host and guest DMA buffers. */
#include "gb100/gsp.c.inc"
#include "gb100/bar.c.inc"
#include "gb100/copy.c.inc"
#include "gb100/channel.c.inc"
#include "gb100/compute.c.inc"

static void test_ptimer(void) {
    uint64_t raw = load(regs + 0x118f54, 4);
    assert(load(regs + 0x9400, 4) == raw);
    store(regs + 0x118df8, 0xe0000003, 4);
    store(regs + 0x118df4, 0x101e, 4);
    assert(load(regs + 0x118df8, 4) == 3 && load(regs + 0x118df4, 4) == 0x1000);
    assert(load(regs + 0x9400, 4) == raw && !load(regs + 0x9410, 4));
    store(regs + 0x118df4, 0x101f, 4);
    assert(load(regs + 0x9400, 4) == raw + 0x1000 && load(regs + 0x9410, 4) == 3);
    assert(load(regs + 0x810080, 4) == raw + 0x1000 && load(regs + 0x810084, 4) == 3);
    assert(load(regs + 0x118f54, 4) == raw && !load(regs + 0x118f58, 4));
}

static void test_interrupts(void) {
    uint64_t flags = capability(PCI_CAP_ID_MSIX, 0) + PCI_MSIX_FLAGS;
    uint64_t table = regs + 0x3f00000, pba = regs + 0x3f01000;
    unsigned sent = messages;
    store(flags, PCI_MSIX_FLAGS_ENABLE, 2);
    for (unsigned i = 0; i < 2; i++) {
        store(table + i * 16, MSG_ADDR, 8);
        store(table + i * 16 + 8, 100 + i, 4);
    }
    store(table + 12, 0, 4);
    store(regs + 0xb81200, 4, 4);
    store(regs + 0xb81208, 1, 4);
    store(regs + 0xb81608, 3, 4);
    store(regs + 0xb81640, 2, 4);
    assert(messages == sent + 1 && message_data == 100);
    store(regs + 0xb81640, 64, 4);
    assert(load(pba, 8) == 2 && messages == sent + 1);
    store(table + 28, 0, 4);
    assert(messages == sent + 2 && message_data == 101 && !load(pba, 8));
    store(regs + 0xb81008, 1, 4);
    store(regs + 0xb81640, 64, 4);
    assert(messages == sent + 3 && message_data == 101);
    store(regs + 0xb81008, 1, 4);
    /* CE0 shares GR's subtree, but has its own programmed message. */
    store(table + 48, MSG_ADDR, 8);
    store(table + 56, 103, 4);
    store(table + 60, 0, 4);
    store(regs + 0xb81200, 16, 4);
    store(regs + 0xb81640, 4, 4);
    assert(messages == sent + 4 && message_data == 103);
    store(regs + 0xb81000, 20, 4);
    store(flags, 0, 2);
}

int main(void) {
    PCIHostConfig host = test_host();
    machine.clock.frequency = 1000000;
    assert(machine_map_ram(&machine, RAM_BASE, PAGES * PAGE));
    ram = machine_ram_ptr(&machine, RAM_BASE, PAGES * PAGE);
    host.high_mmio = pci_high_mmio_window(&machine, 40, 257ULL << 30);
    host.prefer_low = true;
    PCIBus* bus = pci_host_new(&machine, &host);
    assert(ram && bus && gb100_pci_attach(bus, (AccelConfig){.vram_size = 256ULL << 30}));
    assert(pci_assign_bars(bus));
    io_bus_reset(&machine.io);
    assert(load(CFG, 4) == 0x290110de);
    const unsigned rebar = ext_capability(PCI_EXT_CAP_ID_REBAR);
    assert(load(rebar, 2) == PCI_EXT_CAP_ID_REBAR);
    assert(load(rebar + PCI_REBAR_CAP, 4) == 0x7ff000);
    assert(load(rebar + PCI_REBAR_CTRL, 4) == 0x821);
    regs = load(CFG + PCI_BASE_ADDRESS_0, 4);
    inst = load(CFG + PCI_BASE_ADDRESS_3, 4) & ~15u;
    store(CFG + PCI_COMMAND, ENABLE, 2);
    assert(load(regs, 4) == 0x1a0000a1);
    assert(load(regs + 0x200bc, 4) == 0xff);
    /* PRAMIN offsets must not truncate to 32 bits or alias lower VRAM. */
    store(regs + 0x10fd40, 0x3fffff, 4);
    store(regs + 0x70fffc, 0x89abcdef, 4);
    store(regs + 0x10fd40, 0xffff, 4);
    assert(!load(regs + 0x70fffc, 4));
    store(regs + 0x10fd40, 0x3fffff, 4);
    assert(load(regs + 0x70fffc, 4) == 0x89abcdef);
    store(regs + 0x10fd40, 0, 4);
    uint32_t arg = 0x20;
    assert(!fsp(0x16, &arg, 1));
    assert(fsp(0xff, &arg, 1) == 0xa0);
    store(regs + 0xb81210, 2, 4);
    store(regs + 0xb81640, 129, 4);
    assert(load(regs + 0xb81600, 4) == 4 && !(load(CFG + PCI_STATUS, 2) & PCI_STATUS_INTERRUPT));
    store(regs + 0xb81608, 4, 4);
    assert(load(CFG + PCI_STATUS, 2) & PCI_STATUS_INTERRUPT);
    store(regs + 0xb81010, 2, 4);
    assert(!(load(CFG + PCI_STATUS, 2) & PCI_STATUS_INTERRUPT));
    test_interrupts();
    bootstrap();
    test_ring();
    test_atomic_caps();
    test_mapping();
    test_bar1_resize(host.high_mmio);
    test_copy_engine();
    test_compute();
    test_ptimer();
    uint64_t cap = capability(PCI_CAP_ID_EXP, 0);
    store(cap + PCI_EXP_DEVCTL, PCI_EXP_DEVCTL_BCR_FLR, 2);
    assert(!load(cap + PCI_EXP_DEVCTL2, 2));
    store(CFG + PCI_BASE_ADDRESS_0, regs, 4);
    store(CFG + PCI_COMMAND, ENABLE, 2);
    assert(load(regs + 0x111388, 4) == 0x10);
    assert(!load(regs + 0x10fd40, 4));
    store(regs + 0x10fd40, 0x3fffff, 4);
    assert(!load(regs + 0x70fffc, 4));
    assert(!load(regs + 0x118df4, 4) && !load(regs + 0x9410, 4));
    test_msgq_v2(true);
    test_msgq_v2(false);
    machine_destroy(&machine);
    return 0;
}
