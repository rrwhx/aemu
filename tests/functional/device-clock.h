#ifndef AEMU_TEST_DEVICE_CLOCK_H
#define AEMU_TEST_DEVICE_CLOCK_H

#include "hw/core/machine.h"

/* Host-side tests advance the virtual clock explicitly. */
static uint64_t now;

uint64_t machine_clock_read(const MachineState* machine) {
    return now;
}

uint64_t machine_clock_ns(const MachineState* machine) {
    return guest_ns_from_ticks(now, machine->clock.frequency);
}

#endif
