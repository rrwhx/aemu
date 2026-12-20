/* Exercise both domains using CPU-side MMIO and a recording IMSIC sink. */
#include "hw/intc/riscv-aplic.h"

#include <assert.h>
#include <errno.h>

enum {
    M = 0x0c000000,
    S = 0x0d000000,
    IMSIC_M = 0x24000000,
    IMSIC_S = 0x28000000,
    IE = 0x100,
    DELEGATE = 0x400,
    DETACHED = 1,
    RISE = 4,
    FALL = 5,
    HIGH = 6,
    LOW = 7,
    MMSI = 0x1bc0,
    SMSI = 0x1bc8,
    SETIP = 0x1c00,
    SETIPNUM = 0x1cdc,
    IN_CLRIP = 0x1d00,
    CLRIPNUM = 0x1ddc,
    SETIE = 0x1e00,
    SETIENUM = 0x1edc,
    CLRIE = 0x1f00,
    CLRIENUM = 0x1fdc,
    SETIPNUM_LE = 0x2000,
    SETIPNUM_BE = 0x2004,
    GENMSI = 0x3000,
    TARGET = 0x3000,
};

static MachineState machine;
static IRQState input;
static unsigned sent;
static uint64_t last_addr;
static uint32_t last_data;

static void receive(void* opaque, uint64_t addr, uint32_t data) {
    assert(opaque == &machine);
    last_addr = addr;
    last_data = data;
    sent++;
}

static uint32_t read32(unsigned addr) {
    uint64_t value;
    assert(io_read(&machine.io, IO_MMIO, addr, 4, &value) == IO_OK);
    return value;
}

static void write32(unsigned addr, uint32_t value) {
    assert(io_write(&machine.io, IO_MMIO, addr, value, 4) == IO_OK);
}

static void wire(unsigned irq, bool level) {
    input.n = irq;
    qemu_set_irq(&input, level);
}

static void check_level(void) {
    /* Linux programs the type before unmasking. Assert before configuring
     * the level source, as a UART can do while the kernel is booting. */
    sent = 0;
    wire(1, true);
    write32(S + 4, HIGH);
    write32(S + TARGET + 4, 13);
    write32(S + SETIENUM, 1);
    assert(read32(S + SETIP) == 2 && read32(S + IN_CLRIP) == 2 && !sent);
    write32(S, IE);
    assert(sent == 1 && last_addr == IMSIC_S && last_data == 13);
    assert(!read32(S + SETIP) && read32(S + IN_CLRIP) == 2);
    wire(1, true);
    assert(sent == 1);
    write32(S + SETIPNUM_LE, 1);
    assert(sent == 2);
    wire(1, false);
    write32(S + SETIPNUM_LE, 1);
    assert(sent == 2 && !read32(S + IN_CLRIP));

    write32(S + CLRIENUM, 1);
    wire(1, true);
    assert(read32(S + SETIP) == 2);
    write32(S + CLRIPNUM, 1);
    assert(!read32(S + SETIP) && read32(S + IN_CLRIP) == 2);
    write32(S + SETIP, 2);
    assert(read32(S + SETIP) == 2);
    wire(1, false);
    assert(!read32(S + SETIP));
    write32(S + 4, LOW);
    assert(read32(S + SETIP) == 2 && read32(S + IN_CLRIP) == 2);
    write32(S + SETIE, 2);
    assert(sent == 3);
    wire(1, true);
    write32(S + SETIP, 2);
    assert(sent == 3);
    wire(1, false);
    assert(sent == 4);
}

static void check_edges(void) {
    io_bus_reset(&machine.io);
    sent = 0;
    write32(S + 4 * 31, RISE);
    write32(S + TARGET + 4 * 31, 0xffffffff);
    assert(read32(S + TARGET + 4 * 31) == 255);
    write32(S, IE);
    wire(31, true);
    wire(31, false);
    assert(read32(S + SETIP) == 0x80000000 && !read32(S + IN_CLRIP));
    write32(S + SETIE, UINT32_MAX);
    assert(read32(S + SETIE) == 0x80000000 && !read32(S + CLRIE));
    assert(sent == 1 && last_addr == IMSIC_S && last_data == 255);
    wire(31, true);
    wire(31, true);
    assert(sent == 2);
    write32(S + 4 * 31, FALL);
    wire(31, false);
    assert(sent == 3 && read32(S + IN_CLRIP) == 0x80000000);

    write32(S + 4 * 31, DETACHED);
    wire(31, true);
    wire(31, false);
    assert(sent == 3 && !read32(S + IN_CLRIP));
    write32(S + SETIPNUM_BE, 0x1f000000);
    assert(sent == 4);
    write32(S + SETIPNUM, 0);
    write32(S + SETIPNUM, 32);
    write32(S + SETIPNUM, UINT32_MAX);
    assert(sent == 4);
}

static void check_delegation(void) {
    io_bus_reset(&machine.io);
    sent = 0;
    assert(read32(M + 4) == DELEGATE);
    write32(S + 4, DETACHED);
    write32(S + TARGET + 4, 8);
    write32(S + SETIENUM, 1);
    write32(S + SETIPNUM, 1);
    assert(read32(S + SETIP) == 2);
    write32(M + 4, RISE);
    write32(S + 4, HIGH);
    write32(S + SETIE, UINT32_MAX);
    write32(S + SETIP, UINT32_MAX);
    write32(S + TARGET + 4, 7);
    write32(S, IE);
    assert(!sent && !read32(S + 4) && !read32(S + SETIE) && !read32(S + SETIP));
    assert(!read32(S + TARGET + 4));
    write32(M + TARGET + 4, 9);
    write32(M + SETIE, UINT32_MAX);
    write32(M, IE);
    wire(1, true);
    assert(sent == 1 && last_addr == IMSIC_M && last_data == 9);
    write32(M + 4, DELEGATE);
    assert(!read32(M + SETIE) && !read32(M + TARGET + 4) && !read32(S + 4));
    write32(S + 4, HIGH);
    assert(read32(S + SETIP) == 2);
    write32(S + 4, DELEGATE);
    assert(!read32(S + 4) && !read32(S + SETIP));
}

static void check_msi_pages(void) {
    io_bus_reset(&machine.io);
    sent = 0;
    assert(read32(M + MMSI) == IMSIC_M >> 12 && read32(M + SMSI) == IMSIC_S >> 12);
    write32(S + SMSI, 0x1234);
    assert(!read32(S + SMSI) && read32(M + SMSI) == IMSIC_S >> 12);
    write32(M + SMSI, 0x12345678);
    write32(M + SMSI + 4, 123);
    write32(M + MMSI + 4, 0x80000000);
    write32(M + SMSI, 1);
    write32(M + SMSI + 4, 0);
    write32(M + MMSI, 0);
    write32(M + MMSI + 4, 0);
    assert(read32(M + MMSI + 4) == 0x80000000);
    write32(S + GENMSI, 42);
    assert(sent == 1 && last_data == 42 && last_addr == UINT64_C(0x7b12345678000));
    assert(read32(S + GENMSI) == 42);
    write32(M + GENMSI, 255);
    assert(sent == 2 && last_addr == IMSIC_M && last_data == 255);
    io_bus_reset(&machine.io);
    assert(!read32(M + MMSI + 4) && !read32(S + GENMSI));
    assert(read32(M + SMSI) == IMSIC_S >> 12);
}

int main(void) {
    IoResource m = {M, RISCV_APLIC_SIZE}, s = {S, RISCV_APLIC_SIZE};
    IoResource im = {IMSIC_M, 4096}, is = {IMSIC_S, 4096};

    assert(!riscv_aplic_init(&machine, m, m, im, is, receive, &machine, &input));
    assert(errno == EEXIST && !machine.io.device_count && !io_region_count(&machine.io));
    assert(riscv_aplic_init(&machine, m, s, im, is, receive, &machine, &input));
    io_bus_reset(&machine.io);
    assert(read32(M) == 0x80000004 && read32(S) == 0x80000004);
    assert(!io_can_read(&machine.io, IO_MMIO, M, 1));
    assert(!io_can_write(&machine.io, IO_MMIO, S + 1, 1, 4));
    check_level();
    check_edges();
    check_delegation();
    check_msi_pages();
    io_bus_destroy(&machine.io);
    return 0;
}
