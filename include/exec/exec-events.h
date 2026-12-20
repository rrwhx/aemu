#ifndef AEMU_EXEC_EVENTS_H
#define AEMU_EXEC_EVENTS_H

#include <stdbool.h>
#include <stdint.h>

struct CPUState;

bool interp_uses_icount(const struct CPUState* cpu);
uint64_t interp_clock_read(const struct CPUState* cpu);
bool interp_cpu_can_wake(struct CPUState* cpu);
bool interp_cpu_deliver_irq(struct CPUState* cpu);

/* Recompute host poll deadlines on attach, reset and restore. */
void interp_reset_events(struct CPUState* cpu);
/* Re-evaluate and rearm the attached CPU's architectural timer. */
void interp_cpu_timer_rearm(struct CPUState* cpu);
/* A target register write changed the CPU timer state. */
void interp_timer_changed(struct CPUState* cpu);

#define DEVICE_POLL_INSTRUCTIONS UINT64_C(10000)
#define CONSOLE_POLL_INSTRUCTIONS UINT64_C(10000)
#define TIMER_POLL_INSTRUCTIONS UINT64_C(256)

static inline uint64_t exec_icount_after(uint64_t icount, uint64_t delta) {
    return delta <= UINT64_MAX - icount ? icount + delta : UINT64_MAX;
}

#endif
