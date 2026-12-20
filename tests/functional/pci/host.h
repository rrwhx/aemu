/* Single root bus with a memory window, RAM above 4 GiB and interrupt probes. */
#ifndef AEMU_TEST_PCI_HOST_H
#define AEMU_TEST_PCI_HOST_H

#include "qemu/osdep.h"
#include "hw/pci/pci.h"
#include "../device-clock.h"

#include <linux/pci_regs.h>

enum {
    ECAM = 0x10000000,
    CFG = ECAM + (1 << 15),
    CF8 = 0xcf8,
    CFC = 0xcfc,
    MMIO = 0x40000000,
    WINDOW = 0x40000000,
    FIRST_IRQ = 10,
    ENABLE = PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER,
};

#define RAM_BASE UINT64_C(0x180000000)
#define MSG_ADDR UINT64_C(0x1fee00000)

static MachineState machine;
static bool pins[4];
static unsigned messages;
static uint64_t message_address;
static uint32_t message_data;

static uint64_t load(uint64_t addr, unsigned size) {
    uint64_t value;
    assert(io_read(&machine.io, IO_MMIO, addr, size, &value) == IO_OK);
    return value;
}

static void store(uint64_t addr, uint64_t value, unsigned size) {
    assert(io_write(&machine.io, IO_MMIO, addr, value, size) == IO_OK);
}

static void intx(void* opaque, int n, int level) {
    assert(n >= FIRST_IRQ && n < FIRST_IRQ + 4);
    pins[n - FIRST_IRQ] = level;
}

static void msi(void* opaque, uint64_t address, uint32_t data) {
    assert(opaque == &machine);
    messages++;
    message_address = address;
    message_data = data;
}

static PCIHostConfig test_host(void) {
    PCIHostConfig host = {
        .ecam = ECAM,
        .mmio = {MMIO, WINDOW},
        .legacy_config = true,
        .msi = msi,
        .opaque = &machine,
    };
    for (int i = 0; i < 4; i++) {
        host.intx[i] = (IRQState){.handler = intx, .n = FIRST_IRQ + i, .target = "test"};
    }
    return host;
}

static uint64_t capability(unsigned id, unsigned type) {
    unsigned off = load(CFG + PCI_CAPABILITY_LIST, 1);
    for (unsigned i = 0; i < 48 && off; i++) {
        assert(off >= 0x40 && off <= 0xfc && !(off & 3));
        if (load(CFG + off, 1) == id && (id != PCI_CAP_ID_VNDR || load(CFG + off + 3, 1) == type)) {
            return CFG + off;
        }
        off = load(CFG + off + PCI_CAP_LIST_NEXT, 1);
    }
    assert(0 && "missing PCI capability");
    return 0;
}

static inline unsigned ext_capability(unsigned id) {
    for (unsigned off = PCI_CFG_SPACE_SIZE; off;) {
        uint32_t header = load(CFG + off, 4);
        if ((header & 0xffff) == id) {
            return CFG + off;
        }
        unsigned next = header >> 20;
        assert(!next || (!(next & 3) && next > off));
        off = next;
    }
    assert(0 && "missing PCI extended capability");
    return 0;
}

#endif
