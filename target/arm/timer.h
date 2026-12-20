#ifndef AEMU_ARM_TIMER_H
#define AEMU_ARM_TIMER_H

#include "cpu.h"
#include "hw/core/clock.h"
#include "hw/core/irq.h"

enum {
    ARM_TIMER_ENABLE = 1 << 0,
    ARM_TIMER_IMASK = 1 << 1,
    ARM_TIMER_ISTATUS = 1 << 2,
};

/* The architected timer owns the counter comparison and status. Its IRQ
 * output can be routed independently of CPU register accesses. */
static inline GuestTimerSample arm_timer_sample(const CPUArchState* cpu, unsigned timer, uint64_t now) {
    return guest_timer_sample(now, cpu->cval[timer], cpu->ctl[timer] & ARM_TIMER_ENABLE);
}

static inline GuestTimerSample arm_timer_output(const CPUArchState* cpu, unsigned timer, uint64_t now) {
    if (cpu->ctl[timer] & ARM_TIMER_IMASK) {
        return (GuestTimerSample){.delay = UINT64_MAX};
    }
    return arm_timer_sample(cpu, timer, now);
}

#ifndef CONFIG_USER_ONLY
void aarch64_connect_timers(struct CPUState* cpu, IRQState physical, IRQState virtual);
#endif

#endif
