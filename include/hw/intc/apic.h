#ifndef AEMU_HW_APIC_H
#define AEMU_HW_APIC_H

#include "hw/core/machine.h"
#include "hw/core/timer.h"
#include "hw/intc/i8259.h"

#define LAPIC_BASE UINT64_C(0xfee00000)
#define IOAPIC_BASE UINT64_C(0xfec00000)

enum {
    APIC_MSR_ENABLE = 1 << 11,
    APIC_MSR_BSP = 1 << 8,
    APIC_LOGICAL = 1 << 11,
    APIC_LEVEL = 1 << 15,
    APIC_MASKED = 1 << 16,
    IOAPIC_PINS = 24,
};

typedef struct LocalAPIC LocalAPIC;

typedef struct IOAPIC {
    LocalAPIC* lapic;
    uint64_t route[IOAPIC_PINS];
    uint32_t levels;
    uint8_t select, id;
} IOAPIC;

struct LocalAPIC {
    MachineState* machine;
    I8259State* pic;
    IOAPIC* ioapic;
    IRQState output;
    bool enabled, pic_level;
    uint8_t id, tpr;
    uint32_t ldr, dfr, svr, esr, icr[2], lvt[6];
    uint32_t isr[8], tmr[8], irr[8];
    uint32_t divisor, initial;
    uint64_t initial_count_load_time;
    uint64_t expires;
    GuestTimer timer;
};

bool apic_init(LocalAPIC* s, MachineState* machine, IRQState output,
               I8259State* pic, IOAPIC* ioapic);
void apic_set_enabled(LocalAPIC* s, bool enabled);
void apic_set_tpr(LocalAPIC* s, uint8_t priority);
void apic_set_pic(void* opaque, int irq, int level);
int apic_acknowledge(void* opaque);
bool apic_deliver(LocalAPIC* s, unsigned dest, uint32_t message);
void apic_msi(void* opaque, uint64_t address, uint32_t data);

extern const DeviceClass ioapic_ops;
bool ioapic_pin_enabled(const IOAPIC* s, unsigned pin);
void ioapic_set_irq(void* opaque, int pin, int level);
void ioapic_eoi(IOAPIC* s, unsigned vector);

#endif
