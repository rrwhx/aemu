/* One 24-pin I/O APIC. Board IRQ levels are logical assertions, so an
 * active-low input is already asserted when the device reports level 1. */
#include "hw/intc/apic.h"

enum {
    IOAPIC_REG_ID = 0,
    IOAPIC_REG_VERSION = 1,
    IOAPIC_REG_ARB = 2,
    IOAPIC_REG_ROUTE = 0x10,
    REMOTE_IRR = 1 << 14,
};

bool ioapic_pin_enabled(const IOAPIC* s, unsigned pin) {
    return pin < IOAPIC_PINS && !(s->route[pin] & APIC_MASKED);
}

/* An edge is sampled on assertion. A level can also become deliverable
 * when an entry is unmasked or the previous delivery receives an EOI. */
static void service(IOAPIC* s, unsigned pin, bool rising) {
    uint64_t route = s->route[pin];
    bool level = route & APIC_LEVEL;
    if ((route & (APIC_MASKED | REMOTE_IRR)) ||
        (level ? !(s->levels & (1u << pin)) : !rising)) {
        return;
    }
    if (apic_deliver(s->lapic, route >> 56, route) && level) {
        s->route[pin] |= REMOTE_IRR;
    }
}

void ioapic_set_irq(void* opaque, int pin, int level) {
    IOAPIC* s = opaque;
    if ((unsigned)pin >= IOAPIC_PINS) {
        return;
    }
    uint32_t bit = 1u << pin;
    if (!level) {
        s->levels &= ~bit;
    } else if (!(s->levels & bit)) {
        s->levels |= bit;
        service(s, pin, true);
    }
}

void ioapic_eoi(IOAPIC* s, unsigned vector) {
    for (unsigned pin = 0; pin < IOAPIC_PINS; pin++) {
        if ((s->route[pin] & (REMOTE_IRR | 255)) == (REMOTE_IRR | vector)) {
            s->route[pin] &= ~(uint64_t)REMOTE_IRR;
            service(s, pin, false);
        }
    }
}

static uint32_t read_window(const IOAPIC* s) {
    switch (s->select) {
    case IOAPIC_REG_ID:
    case IOAPIC_REG_ARB:
        return (uint32_t)s->id << 24;
    case IOAPIC_REG_VERSION:
        return ((IOAPIC_PINS - 1) << 16) | 0x20;
    default: {
        unsigned index = s->select - IOAPIC_REG_ROUTE;
        return index / 2 < IOAPIC_PINS ? s->route[index / 2] >> (32 * (index & 1)) : 0;
    }
    }
}

static void write_window(IOAPIC* s, uint32_t value) {
    unsigned index = s->select - IOAPIC_REG_ROUTE;
    unsigned pin = index / 2;
    if (s->select == IOAPIC_REG_ID) {
        s->id = value >> 24;
    } else if (pin < IOAPIC_PINS) {
        if (index & 1) {
            s->route[pin] = (s->route[pin] & UINT32_MAX) | ((uint64_t)(value >> 24) << 56);
        } else {
            /* Only delivery status and remote IRR are read-only. */
            uint32_t low = value & 0x1afff;
            if (low & APIC_LEVEL) {
                low |= s->route[pin] & REMOTE_IRR;
            }
            s->route[pin] = (s->route[pin] & ~UINT64_C(0xffffffff)) | low;
        }
        service(s, pin, false);
    }
}

static IoResult ioapic_read(void* opaque, uint64_t offset, unsigned size, uint64_t* value) {
    const IOAPIC* s = opaque;
    *value = offset == 0 ? s->select : offset == 0x10 ? read_window(s)
                                                      : 0;
    return IO_OK;
}

static IoResult ioapic_write(void* opaque, uint64_t offset, uint64_t value, unsigned size) {
    IOAPIC* s = opaque;
    switch (offset) {
    case 0x00:
        s->select = value;
        break;
    case 0x10:
        write_window(s, value);
        break;
    case 0x40:
        ioapic_eoi(s, value & 255);
        break;
    }
    return IO_OK;
}

static void ioapic_reset(void* opaque) {
    IOAPIC* s = opaque;
    *s = (IOAPIC){.lapic = s->lapic, .id = 1};
    for (unsigned pin = 0; pin < IOAPIC_PINS; pin++) {
        s->route[pin] = APIC_MASKED;
    }
}

const DeviceClass ioapic_ops = {
    .name = "ioapic",
    .access = {.read = ioapic_read, .write = ioapic_write, .widths = IO_WIDTH_4},
    .reset = ioapic_reset,
    .checkpoint_policy = IO_CHECKPOINT_BLOCKED,
};
