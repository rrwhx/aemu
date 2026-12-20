#include "qemu/osdep.h"
#include "hw/core/machine.h"
#include "hw/core/timer.h"

#include <assert.h>
#include <errno.h>
#include <sys/mman.h>

MachineMark machine_mark(const MachineState* machine) {
    return (MachineMark){io_bus_mark(&machine->io), machine->line_count,
                         machine->timer_count};
}

void machine_rollback(MachineState* machine, MachineMark mark) {
    int error = errno;
    io_bus_rollback(&machine->io, mark.io);
    machine->line_count = mark.lines;
    while (machine->timer_count > mark.timers) {
        guest_timer_deinit(machine->timers_tail);
    }
    errno = error;
}

void machine_attach_cpu(MachineState* machine, CPUState* cpu, void (*destroy)(CPUState*)) {
    assert(!machine->cpu && cpu && destroy);
    machine->cpu = cpu;
    machine->cpu_destroy = destroy;
}

void machine_release_cpu(MachineState* machine) {
    if (!machine->cpu) {
        return;
    }
    for (GuestTimer* timer = machine->timers; timer;) {
        GuestTimer* next = timer->next;
        if (timer->owner == machine->cpu) {
            guest_timer_deinit(timer);
        }
        timer = next;
    }
    machine->cpu_destroy(machine->cpu);
    machine->cpu = NULL;
    machine->cpu_destroy = NULL;
}

static void drive_line(void* opaque, int n, int level) {
    IRQLine* line = opaque;
    bool high = level != 0;
    if (high && !line->level) {
        line->assertions++;
    }
    line->level = high;
    qemu_set_irq(&line->sink, level);
}

IRQState machine_connect_irq(MachineState* machine, const char* source, IRQState sink) {
    assert(source && sink.handler && sink.target);
    assert(machine->line_count < sizeof(machine->lines) / sizeof(machine->lines[0]));
    IRQLine* line = &machine->lines[machine->line_count++];
    *line = (IRQLine){.source = source, .sink = sink};
    return (IRQState){.handler = drive_line, .opaque = line, .n = sink.n, .target = sink.target};
}

void machine_connect_device_irq(MachineState* machine, DeviceState* device, IRQState sink) {
    assert(device->primary && device->irq_out && !device->irq_out->handler);
    sink.n = device->primary->irq;
    *device->irq_out = machine_connect_irq(machine, io_device_name(device), sink);
}

/* All deadlines are sampled before a work callback can schedule more I/O. */
void machine_run_events(MachineState* machine, uint64_t now) {
    machine_update_timers(machine, now);
    event_loop_dispatch(&machine->events);
}

bool machine_destroy(MachineState* machine) {
    /* Board and device storage embeds some timers. Detach every registration
     * while all owners are still alive. */
    while (machine->timers) {
        guest_timer_deinit(machine->timers);
    }
    io_bus_destroy(&machine->io);
    if (machine->board_destroy) {
        machine->board_destroy(machine->board);
    }
    machine_release_cpu(machine);
    if (machine->address_space.size) {
        munmap(machine->address_space.backing, machine->address_space.size);
    }
    bool ok = !machine->disk_write_failed;
    *machine = (MachineState){0};
    return ok;
}
