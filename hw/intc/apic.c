/* Single-processor xAPIC. Fixed delivery, including MSI and the local
 * timer, shares one priority arbiter with the I/O APIC. */
#include "hw/intc/apic.h"
#include "exec/exec-events.h"

#include <assert.h>

enum {
    ID = 0x020,
    VERSION = 0x030,
    TPR = 0x080,
    PPR = 0x0a0,
    EOI = 0x0b0,
    LDR = 0x0d0,
    DFR = 0x0e0,
    SVR = 0x0f0,
    ISR = 0x100,
    TMR = 0x180,
    IRR = 0x200,
    ESR = 0x280,
    ICR_LO = 0x300,
    ICR_HI = 0x310,
    LVT_TIMER = 0x320,
    LVT_LINT0 = 0x350,
    LVT_ERROR = 0x370,
    TIMER_INIT = 0x380,
    TIMER_CURRENT = 0x390,
    TIMER_DIVIDE = 0x3e0,
    SVR_ENABLE = 1 << 8,
    LVT_PERIODIC = 1 << 17,
    LVT_DELIVERY = 7 << 8,
    LVT_EXTINT = 7 << 8,
};

static int highest(const uint32_t* bits) {
    for (int i = 7; i >= 0; --i) {
        if (bits[i]) {
            return i * 32 + 31 - __builtin_clz(bits[i]);
        }
    }
    return -1;
}

static unsigned processor_priority(const LocalAPIC* s) {
    int isr = highest(s->isr);
    return isr > s->tpr && (isr >> 4) > (s->tpr >> 4) ? isr & 0xf0 : s->tpr;
}

static bool active(const LocalAPIC* s) {
    return s->enabled && (s->svr & SVR_ENABLE);
}

static int pending(const LocalAPIC* s) {
    if (active(s)) {
        int vector = highest(s->irr);
        if (vector >= 16 && (unsigned)(vector >> 4) > (processor_priority(s) >> 4)) {
            return vector;
        }
    }
    return -1;
}

static bool legacy_pending(const LocalAPIC* s) {
    uint32_t lint = s->lvt[(LVT_LINT0 - LVT_TIMER) / 16];
    return s->pic_level && (!active(s) || (lint & (LVT_DELIVERY | APIC_MASKED)) == LVT_EXTINT);
}

static void update_irq(LocalAPIC* s) {
    qemu_set_irq(&s->output, legacy_pending(s) || pending(s) >= 0);
}

static void timer_rearm(LocalAPIC* s, uint64_t now);

void apic_set_enabled(LocalAPIC* s, bool enabled) {
    s->enabled = enabled;
    update_irq(s);
    if (s->timer.machine) {
        timer_rearm(s, machine_clock_read(s->machine));
    }
}

void apic_set_tpr(LocalAPIC* s, uint8_t priority) {
    s->tpr = priority;
    update_irq(s);
}

static bool raise_vector(LocalAPIC* s, unsigned vector, bool level) {
    if (!active(s)) {
        return false;
    }
    if (vector < 16) {
        s->esr |= 1 << 6; /* Received illegal vector. */
        return false;
    }
    unsigned index = vector >> 5;
    uint32_t bit = 1u << (vector & 31);
    s->irr[index] |= bit;
    if (level) {
        s->tmr[index] |= bit;
    } else {
        s->tmr[index] &= ~bit;
    }
    update_irq(s);
    return true;
}

void apic_set_pic(void* opaque, int irq, int level) {
    LocalAPIC* s = opaque;
    uint32_t lint = s->lvt[(LVT_LINT0 - LVT_TIMER) / 16];
    if (level && !s->pic_level && !(lint & (LVT_DELIVERY | APIC_MASKED))) {
        raise_vector(s, lint & 255, lint & APIC_LEVEL);
    }
    s->pic_level = level;
    update_irq(s);
}

int apic_acknowledge(void* opaque) {
    LocalAPIC* s = opaque;
    if (legacy_pending(s)) {
        return i8259_acknowledge(s->pic);
    }
    int vector = pending(s);
    if (vector >= 0) {
        uint32_t bit = 1u << (vector & 31);
        s->irr[vector >> 5] &= ~bit;
        s->isr[vector >> 5] |= bit;
        update_irq(s);
    }
    return vector;
}

static void end_of_interrupt(LocalAPIC* s) {
    int vector = highest(s->isr);
    if (vector >= 0) {
        uint32_t bit = 1u << (vector & 31);
        s->isr[vector >> 5] &= ~bit;
        if (s->tmr[vector >> 5] & bit) {
            ioapic_eoi(s->ioapic, vector);
        }
        update_irq(s);
    }
}

static bool matches(const LocalAPIC* s, unsigned dest, bool logical) {
    unsigned ldr = s->ldr >> 24;
    if (dest == 255) {
        return true;
    }
    if (!logical) {
        return dest == s->id;
    }
    if (s->dfr >> 28 == 0xf) {
        return dest & ldr;
    }
    return !((dest ^ ldr) & 0xf0) && (dest & ldr & 0xf);
}

bool apic_deliver(LocalAPIC* s, unsigned dest, uint32_t message) {
    unsigned mode = (message >> 8) & 7;
    if (mode > 1 || !matches(s, dest, message & APIC_LOGICAL)) {
        return false;
    }
    /* Lowest-priority delivery has just one eligible processor. */
    return raise_vector(s, message & 255, message & APIC_LEVEL);
}

void apic_msi(void* opaque, uint64_t address, uint32_t data) {
    if ((address >> 20) != (LAPIC_BASE >> 20)) {
        return;
    }
    uint32_t message = (data & (APIC_LEVEL | LVT_DELIVERY | 255)) |
                       (address & 4 ? APIC_LOGICAL : 0);
    apic_deliver(opaque, (address >> 12) & 255, message);
}

static void send_ipi(LocalAPIC* s, uint32_t value) {
    unsigned shorthand = (value >> 18) & 3;
    s->icr[0] = value & 0xccfff;
    switch (shorthand) {
    case 0:
        apic_deliver(s, s->icr[1] >> 24, value);
        break;
    case 1:
    case 2: /* Self, or all including self. */
        apic_deliver(s, s->id, value & ~APIC_LOGICAL);
        break;
    case 3: /* All excluding self. */
        break;
    }
}

/* The APIC bus clock is the machine clock. TDCR uses bits 3, 1 and 0. */
static unsigned timer_shift(const LocalAPIC* s) {
    unsigned code = (s->divisor & 3) | ((s->divisor >> 1) & 4);
    return (code + 1) & 7;
}

/* QEMU's xAPIC count and initial_count+1 period semantics. */
static uint32_t timer_count(const LocalAPIC* s, uint64_t now) {
    uint64_t elapsed = now > s->initial_count_load_time ? now - s->initial_count_load_time : 0;
    uint64_t d = elapsed >> timer_shift(s);
    if (s->lvt[0] & LVT_PERIODIC) {
        if (!s->initial) {
            return 0;
        }
        return (uint32_t)(s->initial - d % ((uint64_t)s->initial + 1));
    }
    return d >= s->initial ? 0 : (uint32_t)(s->initial - d);
}

static void timer_rearm(LocalAPIC* s, uint64_t now) {
    uint64_t deadline = UINT64_MAX;
    if (active(s) && !(s->lvt[0] & APIC_MASKED)) {
        uint64_t elapsed = now > s->initial_count_load_time ? now - s->initial_count_load_time : 0;
        unsigned shift = timer_shift(s);
        uint64_t d = elapsed >> shift;
        if (s->lvt[0] & LVT_PERIODIC) {
            if (s->initial) {
                uint64_t period = (uint64_t)s->initial + 1;
                uint64_t periods = d / period;
                if (periods < UINT64_MAX / period) {
                    uint64_t ticks = (periods + 1) * period;
                    if (ticks <= UINT64_MAX >> shift) {
                        deadline = exec_icount_after(s->initial_count_load_time,
                                                     ticks << shift);
                    }
                }
            }
        } else if (d < s->initial) {
            uint64_t ticks = (uint64_t)s->initial + 1;
            if (ticks <= UINT64_MAX >> shift) {
                deadline = exec_icount_after(s->initial_count_load_time, ticks << shift);
            }
        }
    }
    s->expires = deadline;
    guest_timer_mod(&s->timer, deadline);
}

static void timer_fire(void* opaque, uint64_t now) {
    LocalAPIC* s = opaque;
    uint32_t lvt = s->lvt[0];
    if (!(lvt & APIC_MASKED)) {
        raise_vector(s, lvt & 255, false);
    }
    timer_rearm(s, now);
}

static IoResult apic_read(void* opaque, uint64_t offset, unsigned size, uint64_t* value) {
    LocalAPIC* s = opaque;
    *value = 0;
    if (!s->enabled || (offset & 15)) {
        return IO_OK;
    }
    switch (offset) {
    case ID:
        *value = (uint32_t)s->id << 24;
        break;
    case VERSION:
        *value = (5 << 16) | 0x14;
        break;
    case TPR:
        *value = s->tpr;
        break;
    case PPR:
        *value = processor_priority(s);
        break;
    case LDR:
        *value = s->ldr;
        break;
    case DFR:
        *value = s->dfr;
        break;
    case SVR:
        *value = s->svr;
        break;
    case ISR ... TMR - 1:
        *value = s->isr[(offset - ISR) / 16];
        break;
    case TMR ... IRR - 1:
        *value = s->tmr[(offset - TMR) / 16];
        break;
    case IRR ... ESR - 1:
        *value = s->irr[(offset - IRR) / 16];
        break;
    case ESR:
        *value = s->esr;
        break;
    case ICR_LO:
    case ICR_HI:
        *value = s->icr[offset == ICR_HI];
        break;
    case LVT_TIMER ... LVT_ERROR:
        *value = s->lvt[(offset - LVT_TIMER) / 16];
        break;
    case TIMER_INIT:
        *value = s->initial;
        break;
    case TIMER_CURRENT:
        *value = timer_count(s, machine_clock_read(s->machine));
        break;
    case TIMER_DIVIDE:
        *value = s->divisor;
        break;
    }
    return IO_OK;
}

static IoResult apic_write(void* opaque, uint64_t offset, uint64_t value, unsigned size) {
    LocalAPIC* s = opaque;
    if (!s->enabled || (offset & 15)) {
        return IO_OK;
    }
    switch (offset) {
    case ID:
        s->id = value >> 24;
        break;
    case TPR:
        apic_set_tpr(s, value);
        break;
    case EOI:
        end_of_interrupt(s);
        break;
    case LDR:
        s->ldr = value & 0xff000000;
        break;
    case DFR:
        s->dfr = value | 0x0fffffff;
        break;
    case SVR:
        s->svr = value & 0x3ff;
        if (!active(s)) {
            for (unsigned i = 0; i < 6; i++) {
                s->lvt[i] |= APIC_MASKED;
            }
        }
        update_irq(s);
        timer_rearm(s, machine_clock_read(s->machine));
        break;
    case ESR:
        s->esr = 0;
        break;
    case ICR_LO:
        send_ipi(s, value);
        break;
    case ICR_HI:
        s->icr[1] = value & 0xff000000;
        break;
    case LVT_TIMER ... LVT_ERROR: {
        unsigned index = (offset - LVT_TIMER) / 16;
        s->lvt[index] = value | (active(s) ? 0 : APIC_MASKED);
        update_irq(s);
        if (index == 0) {
            timer_rearm(s, machine_clock_read(s->machine));
        }
        break;
    }
    case TIMER_INIT: {
        uint64_t now = machine_clock_read(s->machine);
        s->initial = value;
        s->initial_count_load_time = now;
        timer_rearm(s, now);
        break;
    }
    case TIMER_DIVIDE:
        /* Like QEMU, TDCR only changes the shift for later reads and
         * rearming; an already programmed deadline is unchanged. */
        s->divisor = value & 11;
        break;
    }
    return IO_OK;
}

static void apic_reset(void* opaque) {
    LocalAPIC* s = opaque;
    guest_timer_del(&s->timer);
    GuestTimer timer = s->timer;
    *s = (LocalAPIC){
        .machine = s->machine,
        .pic = s->pic,
        .ioapic = s->ioapic,
        .output = s->output,
        .enabled = true,
        .dfr = UINT32_MAX,
        .svr = 255,
        .expires = UINT64_MAX,
        .timer = timer,
    };
    for (unsigned i = 0; i < 6; i++) {
        s->lvt[i] = APIC_MASKED;
    }
    qemu_irq_lower(&s->output);
}

bool apic_init(LocalAPIC* s, MachineState* machine, IRQState output,
               I8259State* pic, IOAPIC* ioapic) {
    static const DeviceClass ops = {
        .name = "lapic",
        .access = {.read = apic_read, .write = apic_write, .widths = IO_WIDTH_4},
        .reset = apic_reset,
        .checkpoint_policy = IO_CHECKPOINT_BLOCKED,
    };
    const DeviceRegistration devices[] = {
        {IO_MMIO, {.base = LAPIC_BASE, .size = 4096}, s, &ops},
        {IO_MMIO, {.base = IOAPIC_BASE, .size = 4096}, ioapic, &ioapic_ops},
    };

    s->machine = machine;
    s->output = output;
    s->pic = pic;
    s->ioapic = ioapic;
    ioapic->lapic = s;
    if (!io_register_devices(&machine->io, devices, 2)) {
        return false;
    }
    assert(guest_timer_init(&s->timer, machine, "lapic", timer_fire, s));
    return true;
}
