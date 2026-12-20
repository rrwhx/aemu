/* Exercise the xAPIC and I/O APIC paths independently of guest IRQ setup. */
#include "hw/intc/apic.h"

#include <assert.h>

static MachineState machine;
static LocalAPIC lapic;
static bool intr;
static uint64_t ticks;

uint64_t machine_clock_read(const MachineState* s) {
    return ticks;
}

static void set_intr(void* opaque, int irq, int level) {
    intr = level;
}

static void store(uint64_t addr, uint32_t value) {
    assert(io_write(&machine.io, IO_MMIO, addr, value, 4) == IO_OK);
}

static uint32_t load(uint64_t addr) {
    uint64_t value;
    assert(io_read(&machine.io, IO_MMIO, addr, 4, &value) == IO_OK);
    return value;
}

static void eoi(void) {
    store(LAPIC_BASE + 0xb0, 0);
}

static void route(unsigned pin, uint32_t entry) {
    store(IOAPIC_BASE, 0x10 + 2 * pin);
    store(IOAPIC_BASE + 0x10, entry);
}

static void test_intx(IOAPIC* io) {
    /* A level asserted while masked must fire on unmask. EOI while the
     * source remains asserted raises a new request. */
    route(17, APIC_MASKED | APIC_LEVEL | 0x60);
    ioapic_set_irq(io, 17, 1);
    assert(!intr);
    route(17, APIC_LEVEL | 0x60);
    assert(intr && apic_acknowledge(&lapic) == 0x60);
    assert(!intr && (load(IOAPIC_BASE + 0x10) & (1 << 14)));
    eoi();
    assert(intr && apic_acknowledge(&lapic) == 0x60);
    ioapic_set_irq(io, 17, 0);
    eoi();
    assert(!intr && !(load(IOAPIC_BASE + 0x10) & (1 << 14)));

    /* Edges are lost when masked and don't repeat on EOI. */
    route(2, APIC_MASKED | 0x30);
    ioapic_set_irq(io, 2, 1);
    route(2, 0x30);
    assert(!intr);
    ioapic_set_irq(io, 2, 0);
    ioapic_set_irq(io, 2, 1);
    assert(intr && apic_acknowledge(&lapic) == 0x30);
    eoi();
    assert(!intr);
    ioapic_set_irq(io, 2, 0);
}

static void test_messages(void) {
    store(LAPIC_BASE + 0x80, 0x73); /* Block priorities 0 through 7. */
    apic_msi(&lapic, LAPIC_BASE, 0x7f);
    apic_msi(&lapic, LAPIC_BASE + 4096, 0xf0); /* Other physical ID. */
    assert(!intr && load(LAPIC_BASE + 0x230) == 0x80000000);
    store(LAPIC_BASE + 0xd0, 1 << 24);
    apic_msi(&lapic, LAPIC_BASE + 0x1004, 0x181); /* Logical, lowest priority. */
    assert(intr && apic_acknowledge(&lapic) == 0x81);
    assert(!intr && load(LAPIC_BASE + 0xa0) == 0x80);
    store(LAPIC_BASE + 0x80, 0);
    assert(!intr);
    store(LAPIC_BASE + 0x300, (1 << 18) | 0x90); /* Self IPI. */
    assert(intr && apic_acknowledge(&lapic) == 0x90);
    eoi();
    assert(!intr);
    eoi();
    assert(intr && apic_acknowledge(&lapic) == 0x7f);
    eoi();
    assert(!intr);
}

static void test_timer(void) {
    ticks = 0;
    store(LAPIC_BASE + 0x320, 0x50);
    store(LAPIC_BASE + 0x380, 10); /* Reset divides the bus clock by 2. */
    /* QEMU expires after (initial_count + 1) divided ticks. */
    assert(machine_timer_deadline(&machine, 0, true) == 22);
    ticks = 4;
    assert(load(LAPIC_BASE + 0x390) == 8);
    store(LAPIC_BASE + 0x3e0, 11); /* Divide by 1 from here on; no rearm. */
    assert(machine_timer_deadline(&machine, 4, true) == 22);
    assert(load(LAPIC_BASE + 0x390) == 6);
    machine_update_timers(&machine, 21);
    assert(!intr);
    machine_update_timers(&machine, 22);
    assert(intr && apic_acknowledge(&lapic) == 0x50);
    eoi();
    assert(machine_timer_deadline(&machine, 22, true) == UINT64_MAX);

    ticks = 12;
    store(LAPIC_BASE + 0x320, (1 << 17) | 0x50);
    store(LAPIC_BASE + 0x380, 10);
    assert(machine_timer_deadline(&machine, 12, true) == 23);
    ticks = 13;
    assert(load(LAPIC_BASE + 0x390) == 9);
    machine_update_timers(&machine, 40);
    assert(intr && apic_acknowledge(&lapic) == 0x50);
    eoi();
    assert(machine_timer_deadline(&machine, 40, true) == 45);
    ticks = 40;
    store(LAPIC_BASE + 0x380, 0);
    assert(machine_timer_deadline(&machine, 40, true) == UINT64_MAX);
}

int main(void) {
    I8259State pic = {0};
    IOAPIC io = {0};
    IRQState out = {.handler = set_intr, .target = "cpu"};
    assert(apic_init(&lapic, &machine, out, &pic, &io));
    io_bus_reset(&machine.io);
    store(LAPIC_BASE + 0xf0, 0x1ff);
    test_intx(&io);
    test_messages();
    test_timer();
    io_bus_reset(&machine.io);
    assert(!intr && !ioapic_pin_enabled(&io, 17));
    machine_destroy(&machine);
    return 0;
}
