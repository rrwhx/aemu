/* Device lifetimes are independent of the bus used for guest transactions. */
#include "qemu/osdep.h"
#include "hw/core/device-timer.h"
#include "hw/core/ioport.h"
#include "hw/core/irq.h"
#include <assert.h>

void device_realize(DeviceState* dev, const DeviceClass* ops, void* opaque,
                    MachineState* machine, DeviceState* parent) {
    assert(!dev->realized && (!parent || parent->realized));
    dev->machine = machine;
    dev->opaque = opaque;
    dev->ops = ops;
    dev->parent = parent;
    if (parent) {
        dev->prev = parent->last_child;
        if (dev->prev) {
            dev->prev->next = dev;
        } else {
            parent->first_child = dev;
        }
        parent->last_child = dev;
    }
    dev->realized = true;
}

void device_bind_timer(DeviceState* dev, DeviceTimer* timer) {
    assert(timer->guest.machine == dev->machine);
    timer->next = dev->timers;
    dev->timers = timer;
}

static void detach_timers(DeviceState* dev) {
    while (dev->timers) {
        DeviceTimer* timer = dev->timers;
        dev->timers = timer->next;
        device_timer_deinit(timer);
    }
}

void device_unrealize(DeviceState* dev) {
    while (dev->last_child) {
        device_unrealize(dev->last_child);
    }
    work_cancel(&dev->work);
    detach_timers(dev);
    if (dev->parent) {
        if (dev->prev) {
            dev->prev->next = dev->next;
        } else {
            dev->parent->first_child = dev->next;
        }
        if (dev->next) {
            dev->next->prev = dev->prev;
        } else {
            dev->parent->last_child = dev->prev;
        }
    }
    dev->realized = false;
    /* The finalizer can free the containing object. */
    if (dev->ops->fini) {
        dev->ops->fini(dev->opaque);
    }
}

void device_reset_phase(DeviceState* dev, DeviceResetPhase phase) {
    if (phase != RESET_EXIT) {
        for (DeviceState* c = dev->last_child; c; c = c->prev) {
            device_reset_phase(c, phase);
        }
    }
    switch (phase) {
    case RESET_ENTER:
        work_cancel(&dev->work);
        work_pause(&dev->work, false);
        dev->suspended = false;
        for (DeviceTimer* t = dev->timers; t; t = t->next) {
            device_timer_cancel(t);
            t->paused = false;
        }
        if (dev->irq_out) {
            qemu_irq_lower(dev->irq_out);
        }
        if (dev->ops->reset_enter) {
            dev->ops->reset_enter(dev->opaque);
        }
        break;
    case RESET_HOLD:
        if (dev->ops->reset) {
            dev->ops->reset(dev->opaque);
        }
        break;
    case RESET_EXIT:
        if (dev->ops->reset_exit) {
            dev->ops->reset_exit(dev->opaque);
        }
        for (DeviceState* c = dev->first_child; c; c = c->next) {
            device_reset_phase(c, phase);
        }
        break;
    }
}

void io_bus_reset(IoBus* bus) {
    /* Quiesce every producer before clearing any controller. Rebuild
     * outputs only after all devices have established their reset state. */
    for (DeviceResetPhase phase = RESET_ENTER; phase <= RESET_EXIT; phase++) {
        for (unsigned i = 0; i < bus->device_count; i++) {
            unsigned index = phase == RESET_EXIT ? i : bus->device_count - i - 1;
            device_reset_phase(&bus->devices[index], phase);
        }
    }
}

static void device_post_load(DeviceState* dev) {
    if (dev->ops->post_load) {
        dev->ops->post_load(dev->opaque);
    }
    for (DeviceState* c = dev->first_child; c; c = c->next) {
        device_post_load(c);
    }
}

void io_bus_post_load(IoBus* bus) {
    for (unsigned i = 0; i < bus->device_count; i++) {
        device_post_load(&bus->devices[i]);
    }
}
