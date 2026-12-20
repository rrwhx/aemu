#ifndef AEMU_HW_I8254_H
#define AEMU_HW_I8254_H

#include "hw/core/irq.h"
#include "hw/core/machine.h"
#include "hw/core/timer.h"

enum { I8254_HZ = 1193182 };

typedef struct {
    uint32_t reload;
    uint64_t start;
    uint16_t latch, write_latch;
    uint8_t access, mode;
    bool high_read, high_write, latched;
} I8254Channel;

typedef struct I8254State {
    MachineState* machine;
    I8254Channel channels[3];
    uint64_t expires;
    unsigned ticks_per_cycle;
    IRQState output;
    bool irq_level;
    bool (*can_wake)(void* opaque);
    void* wake_opaque;
    GuestTimer guest_timer;
} I8254State;

extern const DeviceClass i8254_io_ops;
void i8254_init(I8254State* pit, MachineState* machine, unsigned ticks_per_cycle,
                IRQState output, bool (*can_wake)(void*), void* wake_opaque);
uint64_t i8254_ticks(const I8254State* pit);
bool i8254_output(const I8254State* pit, unsigned channel, uint64_t now);
void i8254_trigger(I8254State* pit, unsigned channel);

#endif
