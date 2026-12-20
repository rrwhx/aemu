/* Exercise resource ownership without a guest kernel or a specific board. */
#include "qemu/osdep.h"
#include "hw/accel/accelerator.h"
#include "hw/core/platform.h"

static unsigned destroyed, order[16], count, calls;
static MachineState machine;

uint64_t machine_clock_read(const MachineState* m) {
    return 0;
}

static void ignore_irq(void* opaque, int irq, int level) {
}

static void idle_update(void* opaque, uint64_t now) {
}

static uint64_t idle_deadline(void* opaque, uint64_t now) {
    return UINT64_MAX;
}

static void release_accel(AccelDevice* dev) {
    destroyed++;
}

static void check_rollback(void) {
    static const AccelOps ops = {.size = sizeof(AccelDevice), .destroy = release_accel};
    IRQState irq = {.handler = ignore_irq, .target = "test"};
    IoResource region = {.base = 0x400000, .size = PLATFORM_MMIO_SIZE, .irq = 3};
    MachineMark empty = machine_mark(&machine);
    enum { IDLE_TIMERS = 64 }; /* More than the old fixed 48-entry bound. */
    GuestTimer idle[IDLE_TIMERS] = {0};
    for (unsigned i = 0; i < ARRAY_SIZE(idle); i++) {
        assert(guest_timer_init(&idle[i], &machine, "idle", NULL, NULL));
        idle[i].idle_deadline = idle_deadline;
    }
    assert(machine.timer_count == IDLE_TIMERS);
    MachineMark before_attach = machine_mark(&machine);
    assert(accel_mmio_attach(&machine, region, irq, DEVICE_ETHOS_U65, &ops));
    assert(machine.timer_count == IDLE_TIMERS + 1 && machine.line_count == 1 &&
           machine.io.device_count == 1 && io_has_resource(&machine.io, IO_MMIO, region));
    machine_rollback(&machine, before_attach);
    assert(destroyed == 1 && machine.timer_count == IDLE_TIMERS && !machine.line_count &&
           !machine.io.device_count && !io_region_count(&machine.io));
    machine_rollback(&machine, empty);
    assert(!machine.timer_count && !machine.timers && !machine.timers_tail &&
           !machine.active_timers && !machine.line_count && !machine.io.device_count);
    assert(accel_mmio_attach(&machine, region, irq, DEVICE_ETHOS_U65, &ops));
    assert(machine.timer_count == 1 && machine.line_count == 1 && machine.io.device_count == 1);
    machine_rollback(&machine, empty);
    assert(!machine.timer_count && !machine.line_count && !machine.io.device_count && destroyed == 2);
}

static void free_endpoint(PCIDevice* dev) {
    destroyed++;
}

static uint32_t no_work(void* opaque) {
    calls++;
    return 0;
}

static void check_pci_rollback(void) {
    MachineMark mark = machine_mark(&machine);
    PCIHostConfig host = {.ecam = 0x100000, .mmio = {0x10000000, 0x10000000}};
    for (unsigned i = 0; i < ARRAY_SIZE(host.intx); i++) {
        host.intx[i] = (IRQState){.handler = ignore_irq, .target = "intx", .n = i};
    }
    PCIBus* bus = pci_host_new(&machine, &host);
    assert(bus);
    static const PCIDeviceOps ops = {.name = "probe", .destroy = free_endpoint};
    DeviceTimer timer;
    for (unsigned i = 0; i < 2; i++) {
        PCIDevice* dev = pci_device_new(bus, sizeof(*dev), &ops, 1, 2, 0xff0000, 0);
        assert(dev && dev->devfn == 8);
        assert(pci_timer_init(dev, &timer, no_work, NULL, false));
        assert(pci_device_finish(dev, i != 0) == (i != 0));
        assert(machine.timer_count == i);
    }
    assert(destroyed == 3);
    device_timer_schedule(&timer, 1);
    machine_update_timers(&machine, 1);
    assert(!calls && machine.events.head && device_timer_pending(&timer));
    device_timer_kick(&timer);
    assert(!guest_timer_pending(&timer.guest));
    device_timer_set_paused(&timer, true);
    assert(!machine.events.head && !device_timer_pending(&timer) && timer.remaining == 1);
    device_timer_set_paused(&timer, false);
    machine_update_timers(&machine, 1);
    event_loop_dispatch(&machine.events);
    assert(!device_timer_pending(&timer));
    assert(calls == 1 && !machine.events.head);
    device_timer_schedule(&timer, 1);
    machine_update_timers(&machine, 1);
    assert(machine.events.head);
    machine_rollback(&machine, mark);
    assert(!machine.events.head && !machine.timer_count && !machine.line_count && destroyed == 4);
}

/* Removing a device drops only its timers and keeps unrelated entries in order. */
static void check_timer_detach(void) {
    MachineMark mark = machine_mark(&machine);
    static const DeviceClass ops = {.checkpoint_policy = IO_CHECKPOINT_STATELESS};
    DeviceState dev = {0};
    DeviceTimer first, second;
    GuestTimer board_timer = {0};
    unsigned board = 0;
    device_realize(&dev, &ops, NULL, &machine, NULL);
    assert(device_timer_init(&machine, &first, "first", no_work, NULL, false));
    device_bind_timer(&dev, &first);
    assert(guest_timer_init(&board_timer, &machine, "board", idle_update, &board));
    board_timer.idle_deadline = idle_deadline;
    assert(device_timer_init(&machine, &second, "second", no_work, NULL, false));
    device_bind_timer(&dev, &second);
    assert(machine.timer_count == 3);
    device_unrealize(&dev);
    assert(machine.timer_count == 1 && machine.timers == &board_timer &&
           board_timer.opaque == &board);
    assert(!first.guest.machine && !second.guest.machine);
    machine_rollback(&machine, mark);
    assert(!machine.timer_count && !board_timer.machine);
}

static void enter(void* opaque) {
    order[count++] = 10 + *(unsigned*)opaque;
}

static void hold(void* opaque) {
    order[count++] = 20 + *(unsigned*)opaque;
}

static void leave(void* opaque) {
    order[count++] = 30 + *(unsigned*)opaque;
}

static void release(void* opaque) {
    order[count++] = 40 + *(unsigned*)opaque;
}

static void again(void* opaque) {
    DeviceState* dev = opaque;
    order[count++] = *(unsigned*)dev->opaque;
    work_schedule(&dev->work);
    work_schedule(&dev->work);
}

static void check_phases(void) {
    static const DeviceClass ops = {
        .reset_enter = enter,
        .reset = hold,
        .reset_exit = leave,
        .fini = release,
        .access.widths = IO_WIDTH_4,
        .checkpoint_policy = IO_CHECKPOINT_STATELESS,
    };
    unsigned id[] = {1, 2, 3};
    DeviceState* parent = io_register_device(&machine.io, IO_MMIO, (IoResource){0, 4}, id, &ops);
    DeviceState* peer = io_register_device(&machine.io, IO_MMIO, (IoResource){4, 4}, id + 2, &ops);
    DeviceState child = {0};
    assert(parent && peer);
    device_realize(&child, &ops, id + 1, &machine, parent);
    work_init(&child.work, &machine.events, again, &child);
    work_init(&peer->work, &machine.events, again, peer);
    work_schedule(&child.work);
    work_schedule(&peer->work);
    event_loop_dispatch(&machine.events);
    assert(count == 2 && order[0] == 2 && order[1] == 3);
    work_pause(&child.work, true);
    event_loop_dispatch(&machine.events);
    assert(count == 3 && order[2] == 3);
    work_pause(&child.work, false);
    count = 0;
    io_bus_reset(&machine.io);
    event_loop_dispatch(&machine.events);
    assert(!machine.events.head && !machine.events.tail);
    work_schedule(&child.work);
    io_bus_destroy(&machine.io);
    assert(!machine.events.head && !machine.events.tail);
    const unsigned expected[] = {13, 12, 11, 23, 22, 21, 31, 32, 33, 43, 42, 41};
    assert(count == ARRAY_SIZE(expected) && !memcmp(order, expected, sizeof(expected)));
}

int main(void) {
    check_rollback();
    check_pci_rollback();
    check_timer_detach();
    check_phases();
    assert(machine_destroy(&machine));
    return 0;
}
