/* Program the PCH and EIOINTC the same way as a single-core LoongArch guest. */
#include "hw/intc/loongarch-pch.h"

#include <assert.h>

enum {
    MASK = LA_PIC_BASE + 0x20,
    HTMSI_EN = LA_PIC_BASE + 0x40,
    EDGE = LA_PIC_BASE + 0x60,
    CLEAR = LA_PIC_BASE + 0x80,
    VECTOR = LA_PIC_BASE + 0x200,
    REQUEST = LA_PIC_BASE + 0x380,
    MISC = 0x420,
    IPMAP = 0x14c0,
    ENABLE = 0x1600,
    COREISR = 0x1800,
    COREMAP = 0x1c00,
};

static MachineState machine;
static LoongArchPCH* pch;
static unsigned pins;

static void set_pin(void* opaque, int irq, int level) {
    unsigned mask = 1u << (irq - LA_HWI0);
    pins = level ? pins | mask : pins & ~mask;
}

static uint64_t load(unsigned addr, unsigned size) {
    uint64_t value;
    assert(io_read(&machine.io, IO_MMIO, addr, size, &value) == IO_OK);
    return value;
}

static void store(unsigned addr, unsigned size, uint64_t value) {
    assert(io_write(&machine.io, IO_MMIO, addr, value, size) == IO_OK);
}

static void test_pic(void) {
    IRQState a = loongarch_pch_input(pch, 17);
    IRQState b = loongarch_pch_input(pch, 38);
    uint64_t intx = UINT64_C(1) << 17, edge = UINT64_C(1) << 38;

    assert(load(MASK, 8) == UINT64_MAX);
    assert((load(LA_PIC_BASE + 4, 4) >> 16) == LA_PIC_LINES - 1);
    store(HTMSI_EN, 8, edge | intx);
    store(VECTOR + 17, 1, 3);
    store(VECTOR + 38, 1, 4);
    store(EDGE + 4, 4, edge >> 32);
    loongarch_pch_iocsr_write(pch, IPMAP, 1, 1);
    loongarch_pch_iocsr_write(pch, COREMAP, UINT64_C(0x0101010101010101), 8);
    loongarch_pch_iocsr_write(pch, ENABLE, 0x18, 4);

    /* Level interrupts pend on unmask. Acknowledging one vector must not
     * lower a shared CPU input while the other vector is still pending. */
    qemu_irq_raise(&a);
    assert(!pins && load(REQUEST, 8) == intx);
    store(MASK, 8, ~(intx | edge));
    assert(pins == 1);
    qemu_irq_raise(&b);
    qemu_irq_lower(&b);
    assert(load(REQUEST, 8) == (intx | edge));
    assert(loongarch_pch_iocsr_read(pch, COREISR, 8) == 0x18);
    loongarch_pch_iocsr_write(pch, COREISR, 8, 8);
    assert(pins == 1);
    store(CLEAR + 4, 4, edge >> 32);
    assert(!pins && load(REQUEST, 8) == intx);
    store(MASK, 8, ~edge);
    store(MASK, 8, ~(intx | edge));
    assert(pins == 1);
    qemu_irq_lower(&a);
    assert(!pins);
}

static void test_msi(void) {
    /* Vector 255 at the end of both the route table and the ISR. */
    const uint64_t high = UINT64_C(1) << 63;
    loongarch_pch_iocsr_write(pch, IPMAP + 7, 8, 1);
    loongarch_pch_iocsr_write(pch, COREMAP + 255, 1, 1);
    loongarch_pch_msi(pch, LA_MSI_BASE, 255);
    assert(!pins && !loongarch_pch_iocsr_read(pch, COREISR + 24, 8));
    store(LA_EIO_BASE + ENABLE - 0x1400 + 24, 8, high);
    assert(pins == 8 && loongarch_pch_iocsr_read(pch, COREISR + 24, 8) == high);
    loongarch_pch_iocsr_write(pch, IPMAP + 7, 2, 1);
    assert(pins == 2);
    store(LA_EIO_BASE + COREISR - 0x1400 + 28, 4, high >> 32);
    assert(!pins);

    loongarch_pch_msi(pch, LA_MSI_BASE, 256);
    loongarch_pch_msi(pch, LA_MSI_BASE, 3);
    loongarch_pch_msi(pch, LA_MSI_BASE + 4, 255);
    assert(!pins);
    store(LA_MSI_BASE, 4, 255);
    assert(pins == 2);
    loongarch_pch_iocsr_write(pch, MISC, 0, 8);
    assert(!pins);
    loongarch_pch_iocsr_write(pch, MISC, UINT64_C(1) << 48, 8);
    assert(pins == 2);
    io_bus_reset(&machine.io);
    assert(!pins && !loongarch_pch_iocsr_read(pch, ENABLE + 24, 8));
}

int main(void) {
    IRQState cpu = {.handler = set_pin, .target = "cpu"};
    pch = loongarch_pch_init(&machine, cpu);
    assert(pch);
    io_bus_reset(&machine.io);
    test_pic();
    test_msi();
    machine_destroy(&machine);
    return 0;
}
