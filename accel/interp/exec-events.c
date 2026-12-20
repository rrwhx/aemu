#include "qemu/osdep.h"
#include "qemu/emu-utils.h"
#include "exec-loop.h"
#include "exec/interp-runtime.h"
#include "hw/core/machine.h"
#include "exec/target.h"
#include "linux-user/interp.h"
#include "hw/core/clock.h"
#if !defined(CONFIG_USER_ONLY) && !defined(CONFIG_DIFF)
#include "hw/char/console.h"
#endif

#ifdef CONFIG_USER_ONLY
void interp_cpu_timer_rearm(CPUState* cpu) {
}

void interp_timer_changed(CPUState* cpu) {
}
#endif

bool interp_uses_icount(const CPUState* cpu) {
    const MachineState* machine = interp_cpu_machine(cpu);
#ifdef CONFIG_USER_ONLY
    if (!machine) {
        return cpu->runtime.user.icount.enabled;
    }
#endif
    return machine_uses_icount(machine);
}

#ifdef CONFIG_USER_ONLY
uint64_t linux_user_clock_ns(const CPUState* cpu) {
    return interp_uses_icount(cpu) ? guest_icount_ns(cpu->runtime.icount, cpu->runtime.user.icount.shift,
                                                     cpu->runtime.user.sleep_ns)
                                   : host_monotonic_ns();
}
#endif

uint64_t interp_clock_read(const CPUState* cpu) {
#ifdef CONFIG_USER_ONLY
    return guest_ticks_from_ns(linux_user_clock_ns(cpu), interp_target.user_clock_hz);
#else
    return machine_clock_read(interp_cpu_machine(cpu));
#endif
}

#ifndef CONFIG_USER_ONLY
/* Flat cores and cosimulation expose the reference API's tick contract.
 * They do not take command-line clock options or wait for host input. */
static uint64_t reference_ticks(const MachineState* machine) {
    const VirtualClock* clock = &machine->virtual_clock;
    uint64_t ticks = guest_ticks_from_ns(clock->elapsed_ns, machine->clock.frequency);
    uint64_t retired = machine->cpu->runtime.icount - clock->base_icount;
    return exec_icount_after(ticks, retired / machine->clock.reference_divisor);
}

uint64_t machine_clock_ns(const MachineState* machine) {
    if (machine_reference_clock(machine)) {
        return guest_ns_from_ticks(reference_ticks(machine), machine->clock.frequency);
    }
    const VirtualClock* clock = &machine->virtual_clock;
    uint64_t ns = virtual_clock_read(clock);
    if (machine->icount.enabled) {
        uint64_t retired = machine->cpu->runtime.icount - clock->base_icount;
        ns = guest_icount_ns(retired, machine->icount.shift, ns);
    }
    return ns;
}

uint64_t machine_clock_read(const MachineState* machine) {
    if (machine_reference_clock(machine)) {
        return reference_ticks(machine);
    }
    return guest_ticks_from_ns(machine_clock_ns(machine), machine->clock.frequency);
}

void interp_cpu_timer_rearm(CPUState* cpu) {
    MachineState* machine = interp_cpu_machine(cpu);
    if (!machine || !interp_target.timer.rearm || !cpu->runtime.timer.machine) {
        return;
    }
    interp_target.timer.rearm(cpu, interp_clock_read(cpu));
}

void interp_timer_changed(CPUState* cpu) {
    MachineState* machine = interp_cpu_machine(cpu);
    if (!machine) {
        return;
    }
    if (interp_target.timer.rearm && cpu->runtime.timer.machine) {
        interp_target.timer.rearm(cpu, interp_clock_read(cpu));
    } else {
        event_loop_notify(&machine->events);
    }
}

void interp_request_shutdown(MachineState* machine) {
    machine->shutdown_requested = true;
    interp_request_event(machine->cpu);
}

static void wake_for_event(void* opaque) {
    MachineState* machine = opaque;
    if (machine->cpu) {
        qemu_log_mask(CPU_LOG_TIMER, "event reschedule pc=0x%" PRIx64 " now=%" PRIu64 "\n",
                      interp_current_pc(machine->cpu), machine_clock_read(machine));
        interp_request_event(machine->cpu);
    }
}

void interp_reset_events(CPUState* cpu) {
    MachineState* machine = interp_cpu_machine(cpu);
    uint64_t icount = cpu->runtime.icount;
    machine->events.notify = wake_for_event;
    machine->events.opaque = machine;
    cpu->runtime.next_event_icount = icount;
    machine->events.device_deadline = exec_icount_after(icount, DEVICE_POLL_INSTRUCTIONS);
    machine->events.console_deadline = exec_icount_after(icount, CONSOLE_POLL_INSTRUCTIONS);
}

static void sync_devices(MachineState* machine) {
    uint64_t now = machine_clock_read(machine);
    interp_cpu_timer_rearm(machine->cpu);
    interp_reset_events(machine->cpu);
    machine_update_timers(machine, now);
}

void machine_reset_devices(MachineState* machine) {
    io_bus_reset(&machine->io);
    sync_devices(machine);
}

void machine_devices_loaded(MachineState* machine) {
    if (machine->mode == MACHINE_MODE_SYSTEM) {
        io_bus_post_load(&machine->io);
    }
    sync_devices(machine);
}

/* Only the earliest deadline enters the instruction loop. In instruction
 * time a programmed timer has an exact boundary. Host time needs sampling. */
static uint64_t timer_icount(const MachineState* machine, uint64_t ticks) {
    const VirtualClock* clock = &machine->virtual_clock;
    uint64_t delta;
    if (machine_reference_clock(machine)) {
        uint64_t base = guest_ticks_from_ns(clock->elapsed_ns, machine->clock.frequency);
        unsigned divisor = machine->clock.reference_divisor;
        if (ticks == UINT64_MAX || (ticks > base && ticks - base > UINT64_MAX / divisor)) {
            return UINT64_MAX;
        }
        delta = ticks > base ? (ticks - base) * divisor : 0;
    } else {
        uint64_t ns = guest_ns_from_ticks(ticks, machine->clock.frequency);
        delta = guest_icount_deadline(ns, machine->icount.shift, clock->elapsed_ns);
    }
    return exec_icount_after(clock->base_icount, delta);
}

static uint64_t next_event(const MachineState* machine, uint64_t now) {
    uint64_t icount = machine->cpu->runtime.icount;
    uint64_t next = UINT64_MAX;
    if (machine_uses_icount(machine)) {
        uint64_t ticks = machine_timer_deadline(machine, now, false);
        next = timer_icount(machine, ticks);
    } else if (machine->active_timers) {
        next = exec_icount_after(icount, TIMER_POLL_INSTRUCTIONS);
    }
    if (machine->events.head) {
        next = MIN(next, exec_icount_after(icount, 1));
    }
    if (machine->mode == MACHINE_MODE_SYSTEM) {
        next = MIN(next, machine->events.device_deadline);
        next = MIN(next, machine->events.console_deadline);
    }
    return next;
}

#ifndef CONFIG_DIFF
static InterpStopReason poll_inputs(MachineState* machine, uint64_t icount, bool halted) {
    if (icount >= machine->events.device_deadline) {
        machine->events.device_deadline = exec_icount_after(icount, DEVICE_POLL_INSTRUCTIONS);
        if (io_bus_poll(&machine->io, -1, 0) < 0 && errno != EINTR) {
            perror("poll device events");
            return INTERP_STOP_FAULT;
        }
    }
    bool due = icount >= machine->events.console_deadline;
    if (due) {
        machine->events.console_deadline = exec_icount_after(icount, CONSOLE_POLL_INSTRUCTIONS);
    }
    if (due || halted) {
        console_poll_uart(&machine->io);
        if (console_monitor_requested()) {
            return INTERP_STOP_REQUEST;
        }
    }
    return INTERP_CONTINUE;
}

static bool wait_for_event(MachineState* machine, uint64_t now) {
    VirtualClock* clock = &machine->virtual_clock;
    uint64_t deadline = machine_timer_deadline(machine, now, true);
    uint64_t until = guest_ns_from_ticks(deadline, machine->clock.frequency);
    uint64_t current = machine_clock_ns(machine);
    uint64_t timeout = until == UINT64_MAX ? UINT64_MAX : until > current ? until - current
                                                                          : 0;
    bool warp = machine->icount.enabled && !machine->icount.sleep && until != UINT64_MAX;
    bool sleep = machine->icount.enabled && machine->icount.sleep;

    /* Always sample pending host input before skipping an idle interval.
     * With no guest deadline, wait for external input in either mode. */
    if (sleep) {
        virtual_clock_resume(clock);
    }
    bool receive = console_uart_can_receive(&machine->io);
    bool buffered = console_buffered(receive);
    bool ready = buffered || machine->events.head;
    int events = io_bus_poll(&machine->io, console_poll_fd(receive), ready || warp ? 0 : timeout);
    bool input = events != 0 || ready || machine->events.head;
    if (sleep) {
        virtual_clock_pause(clock);
    } else if (warp && !input) {
        clock->elapsed_ns = exec_icount_after(clock->elapsed_ns, timeout);
    }
    qemu_log_mask(CPU_LOG_TIMER, "timer idle pc=0x%" PRIx64 " now=%" PRIu64 " deadline=%" PRIu64 " advance=%d\n",
                  interp_current_pc(machine->cpu), now, deadline, warp && !input);
    if (events < 0 && errno != EINTR) {
        perror("poll device events");
        return false;
    }
    return true;
}
#endif

InterpStopReason interp_poll_events(CPUState* cpu) {
    MachineState* machine = interp_cpu_machine(cpu);
    InterpRuntime* runtime = &cpu->runtime;
#ifndef CONFIG_DIFF
    const bool board = machine->mode == MACHINE_MODE_SYSTEM;
#endif
    for (;;) {
#ifndef CONFIG_DIFF
        if (board) {
            if (machine->shutdown_requested) {
                runtime->stop_detail = 0;
                runtime->stop = INTERP_STOP_EXIT;
                return INTERP_STOP_EXIT;
            }
            InterpStopReason stop = poll_inputs(machine, runtime->icount, runtime->halted);
            if (stop != INTERP_CONTINUE) {
                return stop;
            }
        }
#endif
        uint64_t now = machine_clock_read(machine);
        machine_run_events(machine, now);
#ifndef CONFIG_DIFF
        /* Only a board waits here. A halted Core returns to its caller. */
        if (board && runtime->halted) {
            if (!interp_cpu_can_wake(cpu)) {
                if (!wait_for_event(machine, now)) {
                    return INTERP_STOP_FAULT;
                }
                continue;
            }
            runtime->halted = false;
        }
#endif
        runtime->next_event_icount = next_event(machine, now);
        return INTERP_CONTINUE;
    }
}
#endif
