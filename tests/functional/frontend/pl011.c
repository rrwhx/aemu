/* Check PL011 reset values, fields and register-base accesses against
 * ARM DDI 0183F Tables 3-1 and 3-12 and Arm BSA DEN0094C B.2. */
#include "hw/char/pl011.h"

#include <assert.h>

enum {
    BASE = 0x9000000,
    SIZE = 0x1000,
    DR = 0x000,
    RSR = 0x004,
    FR = 0x018,
    ILPR = 0x020,
    IBRD = 0x024,
    FBRD = 0x028,
    LCRH = 0x02c,
    CR = 0x030,
    IFLS = 0x034,
    IMSC = 0x038,
    RIS = 0x03c,
    MIS = 0x040,
    ICR = 0x044,
    DMACR = 0x048,
    TX_INT = 1u << 5,
};

static IoBus bus;
static bool intr;
static unsigned tx_count;
static uint8_t tx_last;

static void set_irq(void* opaque, int irq, int level) {
    intr = level != 0;
}

static void capture_tx(void* opaque, uint8_t byte) {
    tx_last = byte;
    tx_count++;
}

static void put(unsigned reg, uint64_t value, unsigned size) {
    assert(io_write(&bus, IO_MMIO, BASE + reg, value, size) == IO_OK);
}

static uint64_t get(unsigned reg, unsigned size) {
    uint64_t value;
    assert(io_read(&bus, IO_MMIO, BASE + reg, size, &value) == IO_OK);
    return value;
}

int main(void) {
    IRQState irq = {.handler = set_irq, .target = "test"};
    CharBackend backend = {.write_byte = capture_tx};
    IoResource resource = {.base = BASE, .size = SIZE};
    DeviceState* dev = pl011_register(&bus, IO_MMIO, resource, backend);
    assert(dev && dev->irq_out);
    *dev->irq_out = irq;
    io_bus_reset(&bus);

    /* RXE resets high, but reception also requires UARTEN. */
    assert(get(CR, 4) == 0x0300);
    assert(get(IFLS, 4) == 0x12);
    assert(dev->ops->console_rx_capacity(dev->opaque) == 0);
    put(CR, 0x0301, 4);
    assert(dev->ops->console_rx_capacity(dev->opaque) == 1);
    put(CR, 0x0101, 4);
    assert(dev->ops->console_rx_capacity(dev->opaque) == 0);

    /* Accesses must use a 4-byte-aligned register base. */
    uint64_t value;
    assert(io_write(&bus, IO_MMIO, BASE + IBRD + 1, 0xff, 1) == IO_ACCESS_ERROR);
    assert(io_read(&bus, IO_MMIO, BASE + IBRD + 1, 1, &value) == IO_ACCESS_ERROR);
    assert(io_write(&bus, IO_MMIO, BASE + IBRD + 2, 0xffff, 2) == IO_ACCESS_ERROR);

    /* Only implemented field bits are stored, and reserved bits read zero. */
    put(IBRD, 0xffffffff, 4);
    assert(get(IBRD, 4) == 0xffff);
    put(FBRD, 0xff, 4);
    assert(get(FBRD, 4) == 0x3f);
    put(ILPR, 0x1ff, 4);
    assert(get(ILPR, 4) == 0xff);
    put(LCRH, 0x1ff, 4);
    assert(get(LCRH, 4) == 0xff);
    put(CR, 0xffffffff, 4);
    assert(get(CR, 4) == 0xff87);
    put(IFLS, 0x7f, 4);
    assert(get(IFLS, 4) == 0x3f);
    put(IMSC, 0xffffffff, 4);
    assert(get(IMSC, 4) == 0x7ff);
    put(DMACR, 0xff, 4);
    assert(get(DMACR, 4) == 0x7);
    put(RSR, 0xf, 1);
    assert(get(RSR, 4) == 0);
    put(0x08, 0xffffffff, 4);
    assert(get(0x08, 4) == 0);

    /* Sub-word accesses at a register base preserve the other bits. */
    put(CR, 0x301, 4);
    put(CR, 0x2, 1);
    assert(get(CR, 4) == 0x302);
    put(IBRD, 0x1234, 2);
    assert(get(IBRD, 2) == 0x1234 && get(IBRD, 1) == 0x34);
    put(LCRH, 0x70, 1);
    assert(get(LCRH, 4) == 0x70);

    /* Early console writes still transmit with UARTEN clear. */
    io_bus_reset(&bus);
    assert(get(CR, 4) == 0x0300 && get(IFLS, 4) == 0x12);
    put(IMSC, TX_INT, 4);
    put(DR, 'A', 1);
    assert(tx_count == 1 && tx_last == 'A');
    assert(intr && (get(RIS, 4) & TX_INT));
    put(ICR, TX_INT, 2);
    assert(!intr && !(get(RIS, 4) & TX_INT));

    io_bus_destroy(&bus);
    return 0;
}
