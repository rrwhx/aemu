/* GICv2 wired levels, checkpoint restore and GICv2m message interrupts. */
#include "hw/intc/arm-gicv2.h"

#include <assert.h>
#include <stdio.h>

enum {
    DIST = 0x8000000,
    CPU = 0x8010000,
    FRAME = 0x8020000,
    SETSPI = FRAME + 0x40,
    PMR = CPU + 4,
    IAR = CPU + 0xc,
    EOI = CPU + 0x10,
    HPPIR = CPU + 0x18,
    ENABLE = DIST + 0x100,
    DISABLE = DIST + 0x180,
    PENDING = DIST + 0x200,
    CLEAR = DIST + 0x280,
    PRIORITY = DIST + 0x400,
};

static IoBus bus;
static bool intr;

static void set_irq(void* opaque, int irq, int level) {
    intr = level;
}

static void write32(unsigned address, uint32_t value) {
    assert(io_write(&bus, IO_MMIO, address, value, 4) == IO_OK);
}

static uint32_t read32(unsigned address) {
    uint64_t value;
    assert(io_read(&bus, IO_MMIO, address, 4, &value) == IO_OK);
    return value;
}

static GICv2State* init(bool with_pci) {
    IoResource dist = {.base = DIST, .size = 0x1000};
    IoResource cpu = {.base = CPU, .size = 0x1000};
    IoResource frame = {.base = FRAME, .size = 0x1000};
    IRQState output = {.handler = set_irq, .target = "cpu"};
    GICv2State* s = gicv2_init(&bus, dist, cpu, output, with_pci ? &frame : NULL);
    assert(s);
    io_bus_reset(&bus);
    assert(!intr && read32(DIST + 4) == (with_pci ? 3 : 1));
    assert(io_can_write(&bus, IO_MMIO, SETSPI, 64, 4) == with_pci);
    assert(io_can_write(&bus, IO_MMIO, PRIORITY + 127, 7, 1) == with_pci);
    write32(DIST, 1);
    write32(CPU, 1);
    write32(PMR, 0xff);
    return s;
}

static void test_levels(GICv2State* s) {
    IRQState level = gicv2_spi(s, 37);
    write32(ENABLE + 4, 1u << 5);
    qemu_irq_raise(&level);
    assert(intr && read32(IAR) == 37);
    assert(!intr && read32(IAR) == 1023);
    write32(EOI, 38);
    assert(!intr);
    write32(EOI, 37);
    assert(intr && read32(IAR) == 37);
    qemu_irq_lower(&level);
    write32(EOI, 37);
    assert(!intr);
}

static void test_spi_pending(GICv2State* s) {
    /* Software set and clear pending bits for wired SPI bank 1. */
    write32(ENABLE + 4, 1u << 5);
    write32(PENDING + 4, 1u << 5);
    assert(intr && read32(PENDING + 4) == (1u << 5));
    assert(read32(IAR) == 37 && !intr && read32(PENDING + 4) == 0);
    write32(EOI, 37);
    assert(!intr);
    write32(PENDING + 4, 1u << 5);
    assert(intr && read32(PENDING + 4) == (1u << 5));
    write32(CLEAR + 4, 1u << 5);
    assert(!intr && read32(PENDING + 4) == 0);
    write32(DISABLE + 4, 1u << 5);
}

static void test_ppi_checkpoint(GICv2State* s) {
    IRQState ppi = gicv2_ppi(s, 23);
    IRQState other = gicv2_ppi(s, 24);
    DeviceState* dev = &bus.devices[0];
    uint8_t image[256];
    FILE* stream = fmemopen(image, sizeof(image), "w+b");
    assert(stream && bus.device_count == 1 && dev->opaque == s);

    write32(ENABLE, 1u << 23);
    qemu_irq_raise(&ppi);
    assert(intr && read32(HPPIR) == 23);
    assert(dev->ops->checkpoint(s, stream, true) == 0);

    /* Both levels must be restored without a timer driving either line. */
    qemu_irq_lower(&ppi);
    qemu_irq_raise(&other);
    assert(!intr);
    rewind(stream);
    assert(dev->ops->checkpoint(s, stream, false) == 0);
    fclose(stream);
    io_bus_post_load(&bus);
    assert(read32(PENDING) == (1u << 23));
    assert(intr && read32(IAR) == 23);
    write32(EOI, 23);
    assert(intr && read32(HPPIR) == 23);
    qemu_irq_lower(&ppi);
    assert(!intr);

    /* Software-pending SPI state also survives a checkpoint. */
    uint8_t spi_image[256];
    FILE* spi_stream = fmemopen(spi_image, sizeof(spi_image), "w+b");
    assert(spi_stream);
    write32(PENDING + 4, 1u << 5);
    assert(read32(PENDING + 4) == (1u << 5));
    assert(dev->ops->checkpoint(s, spi_stream, true) == 0);
    write32(CLEAR + 4, 1u << 5);
    assert(!read32(PENDING + 4));
    rewind(spi_stream);
    assert(dev->ops->checkpoint(s, spi_stream, false) == 0);
    fclose(spi_stream);
    io_bus_post_load(&bus);
    assert(read32(PENDING + 4) == (1u << 5));
    write32(CLEAR + 4, 1u << 5);
    assert(!read32(PENDING + 4));
}

static void test_messages(GICv2State* s) {
    assert(read32(FRAME + 8) == (64u << 16 | 64));
    assert(read32(DIST + 0xc10) == 0xaaaaaaaa);
    gicv2m_msi(s, SETSPI + 4, 66);
    gicv2m_msi(s, SETSPI, 63);
    gicv2m_msi(s, SETSPI, 128);
    assert(!read32(PENDING + 4) && !read32(PENDING + 8));
    write32(SETSPI, 64);
    assert(!intr && read32(PENDING + 8) == 1);
    write32(ENABLE + 8, 1);
    assert(intr && read32(IAR) == 64 && !read32(PENDING + 8));
    gicv2m_msi(s, SETSPI, 64);
    assert(!intr && read32(PENDING + 8) == 1);
    write32(EOI, 64);
    assert(intr && read32(IAR) == 64);
    write32(EOI, 64);
    assert(!intr);

    write32(ENABLE + 12, 1u << 31);
    assert(io_write(&bus, IO_MMIO, PRIORITY + 127, 0x80, 1) == IO_OK);
    assert(io_write(&bus, IO_MMIO, SETSPI, 127, 2) == IO_OK);
    write32(PMR, 0x80);
    assert(!intr && read32(PENDING + 12) == 1u << 31);
    write32(PMR, 0x81);
    assert(intr && read32(HPPIR) == 127);
    write32(DISABLE + 12, 1u << 31);
    assert(!intr);
    write32(CLEAR + 12, 1u << 31);
    write32(ENABLE + 12, 1u << 31);
    assert(!intr);

    /* Changing priority can switch the selected IRQ on an asserted line. */
    gicv2m_msi(s, SETSPI, 64);
    gicv2m_msi(s, SETSPI, 127);
    assert(intr && read32(HPPIR) == 64);
    write32(PRIORITY + 64, 0x80);
    assert(read32(HPPIR) == 64);
    write32(PRIORITY + 124, 0x10000000);
    assert(read32(HPPIR) == 127 && read32(IAR) == 127);
    write32(EOI, 127);
    assert(intr && read32(IAR) == 64);
    write32(EOI, 64);
    assert(!intr);
}

int main(void) {
    GICv2State* s = init(false);
    test_levels(s);
    test_spi_pending(s);
    test_ppi_checkpoint(s);
    io_bus_destroy(&bus);

    s = init(true);
    test_levels(s);
    test_messages(s);
    gicv2m_msi(s, SETSPI, 64);
    assert(intr);
    io_bus_reset(&bus);
    assert(!intr && !read32(PENDING + 8));
    assert(read32(DIST + 4) == 3 && !read32(ENABLE + 8));
    io_bus_destroy(&bus);
    return 0;
}
