/* Exercise the sorted single-threaded machine timer list directly. */
#include "qemu/osdep.h"
#include "hw/core/machine.h"
#include "hw/core/timer.h"

#include <assert.h>
#include <errno.h>

static void notify(void* opaque) {
    unsigned* count = opaque;
    ++*count;
}

typedef struct Probe {
    GuestTimer* timer;
    unsigned fired;
    uint64_t last_now;
    GuestTimer* rearm;
    uint64_t rearm_deadline;
    GuestTimer* remove;
    bool deinit_self;
} Probe;

static void fire(void* opaque, uint64_t now) {
    Probe* probe = opaque;
    probe->fired++;
    probe->last_now = now;
    if (probe->rearm) {
        guest_timer_mod(probe->rearm, probe->rearm_deadline);
    }
    if (probe->remove) {
        guest_timer_del(probe->remove);
    }
    if (probe->deinit_self) {
        guest_timer_deinit(probe->timer);
    }
}

typedef struct IdleProbe {
    uint64_t deadline;
} IdleProbe;

static uint64_t idle_deadline(void* opaque, uint64_t now) {
    (void)now;
    return ((IdleProbe*)opaque)->deadline;
}

static void check_capacity_and_instances(void) {
    MachineState first = {0}, second = {0};
    GuestTimer many[64] = {0};
    GuestTimer other[2] = {0};

    for (unsigned i = 0; i < ARRAY_SIZE(many); i++) {
        assert(guest_timer_init(&many[i], &first, "many", NULL, NULL));
    }
    assert(first.timer_count == ARRAY_SIZE(many));
    assert(!guest_timer_init(&many[0], &first, "duplicate", NULL, NULL));
    assert(errno == EEXIST && first.timer_count == ARRAY_SIZE(many));

    for (unsigned i = 0; i < ARRAY_SIZE(other); i++) {
        assert(guest_timer_init(&other[i], &second, "other", NULL, NULL));
    }
    Probe probe = {0};
    GuestTimer fired = {0};
    assert(guest_timer_init(&fired, &first, "fired", fire, &probe));
    unsigned notifications = 0;
    first.events.notify = notify;
    first.events.opaque = &notifications;
    guest_timer_mod(&other[0], 2);
    guest_timer_del(&other[0]);
    assert(notifications == 0);
    guest_timer_mod(&fired, 5);
    assert(guest_timer_pending(&fired) && guest_timer_expire(&fired) == 5);
    guest_timer_mod(&many[0], 10);
    guest_timer_del(&many[0]);
    assert(notifications == 1);
    guest_timer_mod(&fired, 7);
    assert(notifications == 2 && guest_timer_expire(&fired) == 7);
    guest_timer_mod(&fired, 5);
    assert(notifications == 3 && guest_timer_expire(&fired) == 5);
    machine_update_timers(&first, 4);
    assert(probe.fired == 0);
    machine_update_timers(&first, 5);
    assert(probe.fired == 1 && probe.last_now == 5 && !guest_timer_pending(&fired));
    assert(!other[0].active && !other[1].active);

    guest_timer_deinit(&fired);
    for (unsigned i = 0; i < ARRAY_SIZE(many); i++) {
        guest_timer_deinit(&many[i]);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(other); i++) {
        guest_timer_deinit(&other[i]);
    }
    assert(!first.timer_count && !first.timers && !first.timers_tail && !first.active_timers);
    assert(!second.timer_count && !second.timers && !second.timers_tail && !second.active_timers);
}

static void check_order_and_callbacks(void) {
    MachineState machine = {0};
    GuestTimer a = {0}, b = {0}, c = {0}, d = {0};
    Probe pa = {0}, pb = {0}, pc = {0}, pd = {0};

    assert(guest_timer_init(&a, &machine, "a", fire, &pa));
    assert(guest_timer_init(&b, &machine, "b", fire, &pb));
    assert(guest_timer_init(&c, &machine, "c", fire, &pc));
    assert(guest_timer_init(&d, &machine, "d", fire, &pd));
    guest_timer_mod(&a, 30);
    guest_timer_mod(&b, 10);
    guest_timer_mod(&c, 20);
    guest_timer_mod(&d, 10);
    assert(machine_timer_deadline(&machine, 0, false) == 10);
    assert(machine_timer_deadline(&machine, 0, true) == 10);

    machine_update_timers(&machine, 9);
    assert(!pb.fired && !pd.fired);
    machine_update_timers(&machine, 10);
    assert(pb.fired == 1 && pb.last_now == 10);
    assert(pd.fired == 1 && pd.last_now == 10);
    assert(machine_timer_deadline(&machine, 10, false) == 20);
    machine_update_timers(&machine, 19);
    assert(!pc.fired);
    machine_update_timers(&machine, 20);
    assert(pc.fired == 1 && pc.last_now == 20);
    assert(machine_timer_deadline(&machine, 20, false) == 30);
    machine_update_timers(&machine, 30);
    assert(pa.fired == 1 && pa.last_now == 30);
    assert(machine_timer_deadline(&machine, 30, false) == UINT64_MAX);

    guest_timer_deinit(&a);
    guest_timer_deinit(&b);
    guest_timer_deinit(&c);
    guest_timer_deinit(&d);

    /* A callback can rearm another timer, delete another timer or remove
     * itself while the queue runs. */
    GuestTimer target = {0}, rearmed = {0}, removed = {0}, self = {0};
    Probe ptarget = {.rearm = &rearmed, .rearm_deadline = 15};
    Probe prearmed = {.remove = &removed};
    Probe premoved = {0}, pself = {.deinit_self = true};
    pself.timer = &self;
    assert(guest_timer_init(&target, &machine, "target", fire, &ptarget));
    assert(guest_timer_init(&rearmed, &machine, "rearmed", fire, &prearmed));
    assert(guest_timer_init(&removed, &machine, "removed", fire, &premoved));
    assert(guest_timer_init(&self, &machine, "self", fire, &pself));
    guest_timer_mod(&target, 10);
    guest_timer_mod(&rearmed, 12);
    guest_timer_mod(&removed, 20);
    guest_timer_mod(&self, 10);
    machine_update_timers(&machine, 10);
    assert(ptarget.fired == 1 && pself.fired == 1);
    assert(!self.machine && machine.timer_count == 3);
    assert(machine_timer_deadline(&machine, 10, false) == 15);
    machine_update_timers(&machine, 14);
    assert(prearmed.fired == 0);
    machine_update_timers(&machine, 15);
    assert(prearmed.fired == 1 && !removed.active);
    machine_update_timers(&machine, 20);
    assert(premoved.fired == 0);
    guest_timer_deinit(&target);
    guest_timer_deinit(&rearmed);
    guest_timer_deinit(&removed);
    assert(!machine.timer_count && !machine.timers && !machine.timers_tail);
}

static void check_idle_deadline(void) {
    MachineState machine = {0};
    GuestTimer active = {0}, masked = {0};
    IdleProbe first_idle = {100}, second_idle = {40};
    assert(guest_timer_init(&active, &machine, "active", NULL, NULL));
    assert(guest_timer_init(&masked, &machine, "masked", NULL, NULL));
    active.idle_deadline = idle_deadline;
    active.opaque = &first_idle;
    masked.idle_deadline = idle_deadline;
    masked.opaque = &second_idle;
    guest_timer_mod(&active, 30);
    assert(machine_timer_deadline(&machine, 0, false) == 30);
    assert(machine_timer_deadline(&machine, 0, true) == 40);
    second_idle.deadline = UINT64_MAX;
    assert(machine_timer_deadline(&machine, 0, true) == 100);
    guest_timer_del(&active);
    guest_timer_deinit(&active);
    guest_timer_deinit(&masked);
}

int main(void) {
    check_capacity_and_instances();
    check_order_and_callbacks();
    check_idle_deadline();
    return 0;
}
