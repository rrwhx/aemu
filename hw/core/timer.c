/* Single-threaded machine timer queue. */
#include "qemu/osdep.h"
#include "hw/core/timer.h"
#include "hw/core/machine.h"

#include <errno.h>

static uint64_t earliest_expire(const MachineState* machine) {
    return machine->active_timers ? machine->active_timers->expire : UINT64_MAX;
}

static void active_remove(MachineState* machine, GuestTimer* timer) {
    if (!timer->active) {
        return;
    }
    if (timer->active_prev) {
        timer->active_prev->active_next = timer->active_next;
    } else {
        machine->active_timers = timer->active_next;
    }
    if (timer->active_next) {
        timer->active_next->active_prev = timer->active_prev;
    }
    timer->active_prev = NULL;
    timer->active_next = NULL;
    timer->active = false;
}

/* Equal deadlines retain arm order. */
static void active_insert(MachineState* machine, GuestTimer* timer) {
    GuestTimer* prev = NULL;
    GuestTimer* cur = machine->active_timers;
    while (cur && cur->expire <= timer->expire) {
        prev = cur;
        cur = cur->active_next;
    }
    timer->active_prev = prev;
    timer->active_next = cur;
    if (prev) {
        prev->active_next = timer;
    } else {
        machine->active_timers = timer;
    }
    if (cur) {
        cur->active_prev = timer;
    }
    timer->active = true;
}

static void notify_deadline_changed(MachineState* machine, uint64_t previous) {
    if (earliest_expire(machine) != previous) {
        event_loop_notify(&machine->events);
    }
}

bool guest_timer_init(GuestTimer* timer, MachineState* machine, const char* name,
                      GuestTimerCallback* callback, void* opaque) {
    for (const GuestTimer* cur = machine->timers; cur; cur = cur->next) {
        if (cur == timer) {
            errno = EEXIST;
            return false;
        }
    }
    *timer = (GuestTimer){
        .machine = machine,
        .name = name,
        .callback = callback,
        .opaque = opaque,
        .expire = UINT64_MAX,
    };
    timer->prev = machine->timers_tail;
    if (timer->prev) {
        timer->prev->next = timer;
    } else {
        machine->timers = timer;
    }
    machine->timers_tail = timer;
    machine->timer_count++;
    return true;
}

void guest_timer_deinit(GuestTimer* timer) {
    if (!timer || !timer->machine) {
        return;
    }
    MachineState* machine = timer->machine;
    uint64_t previous = earliest_expire(machine);
    active_remove(machine, timer);
    if (timer->prev) {
        timer->prev->next = timer->next;
    } else {
        machine->timers = timer->next;
    }
    if (timer->next) {
        timer->next->prev = timer->prev;
    } else {
        machine->timers_tail = timer->prev;
    }
    machine->timer_count--;
    *timer = (GuestTimer){.expire = UINT64_MAX};
    notify_deadline_changed(machine, previous);
}

void guest_timer_del(GuestTimer* timer) {
    if (!timer || !timer->machine || !timer->active) {
        return;
    }
    MachineState* machine = timer->machine;
    uint64_t previous = earliest_expire(machine);
    active_remove(machine, timer);
    timer->expire = UINT64_MAX;
    notify_deadline_changed(machine, previous);
}

void guest_timer_mod(GuestTimer* timer, uint64_t deadline) {
    if (!timer || !timer->machine) {
        return;
    }
    if (deadline == UINT64_MAX) {
        guest_timer_del(timer);
        return;
    }
    MachineState* machine = timer->machine;
    uint64_t previous = earliest_expire(machine);
    active_remove(machine, timer);
    timer->expire = deadline;
    active_insert(machine, timer);
    notify_deadline_changed(machine, previous);
}

bool guest_timer_pending(const GuestTimer* timer) {
    return timer && timer->machine && timer->active;
}

uint64_t guest_timer_expire(const GuestTimer* timer) {
    return guest_timer_pending(timer) ? timer->expire : UINT64_MAX;
}

void machine_update_timers(MachineState* machine, uint64_t now) {
    while (machine->active_timers && machine->active_timers->expire <= now) {
        GuestTimer* timer = machine->active_timers;
        active_remove(machine, timer);
        /* QEMU clears the expiry before calling the callback so it may
         * rearm or delete itself without touching the active list. */
        timer->expire = UINT64_MAX;
        GuestTimerCallback* callback = timer->callback;
        void* opaque = timer->opaque;
        if (callback) {
            callback(opaque, now);
        }
    }
}

uint64_t machine_timer_deadline(const MachineState* machine, uint64_t now, bool idle) {
    if (!idle) {
        return earliest_expire(machine);
    }
    uint64_t next = UINT64_MAX;
    for (const GuestTimer* timer = machine->timers; timer; timer = timer->next) {
        uint64_t deadline;
        if (timer->idle_deadline) {
            deadline = timer->idle_deadline(timer->opaque, now);
        } else {
            deadline = timer->active ? timer->expire : UINT64_MAX;
        }
        if (deadline < next) {
            next = deadline;
        }
    }
    return next;
}
