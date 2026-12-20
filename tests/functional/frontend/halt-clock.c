/* Exercise the 10000-instruction poll and a timed idle wakeup. */
#include "qemu/osdep.h"
#include "hw/core/interp-machine.h"
#include "hw/char/console.h"
#include "hw/core/machine-boot.h"
#include "exec/interp-control.h"
#include "migration/checkpoint.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { ARM_AT = 401,
       ACTIVE_DEADLINE = ARM_AT + 31,
       HALT_AT = 10000,
       DEADLINE = HALT_AT + 513,
       INPUT_DEADLINE = 2000000000 };
enum { TIMER_IRQ = 1,
       SERIAL_IRQ = 2 };
static enum { TIMER_ONLY,
              SERIAL_FIRST,
              TIMER_FIRST,
              BOTH_READY } wake_order;
const MachineClass machine_class = {
    .name = "test",
    .default_cpu_type = "max", /* Deliberately different from each system target. */
    .default_cmdline = "",
    .kernel_format = "test RAM size in bytes",
    .boot_example = "-kernel 4294967296",
    .clock = {.frequency = 1000000000, .reference_divisor = 1},
};

static unsigned active_polls;
static unsigned pending, delivered;
static bool monitor_active, fast_forward;
static bool active_timer_fired;
static uint64_t active_deadline = UINT64_MAX;
static uint64_t deadline;
static GuestTimer test_timer;
static void timer_fire(void* opaque, uint64_t now);
static uint64_t test_timer_deadline(void* opaque, uint64_t now);

bool board_map_ram(MachineState* machine, uint64_t size) {
    return machine_map_ram(machine, 0, size);
}

static size_t uart_capacity(void* opaque) {
    CPUState* cpu = opaque;
    if (!cpu->runtime.halted) {
        if (cpu->runtime.icount != HALT_AT) {
            exit(1);
        }
        ++active_polls;
    }
    return cpu->runtime.halted && wake_order != TIMER_ONLY && !monitor_active;
}

static void uart_receive(void* opaque, const uint8_t* bytes, size_t count) {
    CPUState* cpu = opaque;
    if (count != 1 || bytes[0] != 'x') {
        exit(1);
    }
    pending |= SERIAL_IRQ;
    cpu->runtime.external_irq = true;
}

static const DeviceClass test_uart = {
    .checkpoint_policy = IO_CHECKPOINT_STATELESS,
    .access = {
        .widths = IO_WIDTH_1,
    },
    .console_rx_capacity = uart_capacity,
    .console_rx = uart_receive,
};

/* A device may first discover a writeback error during teardown. */
static void disk_close_error(void* opaque) {
    MachineState* machine = opaque;
    machine->disk_write_failed = true;
    fputs("late disk error\n", stderr);
}

bool board_realize(MachineState* machine, const EmuOptions* opts) {
    if (!opts->cpu && !opts->restore && strcmp(machine->cpu->model_name, "max")) {
        return false;
    }
    if (!opts->restore && machine->ram_size != strtoull(opts->kernel, NULL, 10)) {
        return false;
    }
    if (opts->append && !strcmp(opts->append, "disk-close-error")) {
        static const DeviceClass disk = {
            .access.widths = IO_WIDTH_1,
            .fini = disk_close_error,
            .checkpoint_policy = IO_CHECKPOINT_BLOCKED,
        };
        IoResource port = {.base = 2, .size = 1};
        if (!io_register_device(&machine->io, IO_PORT, port, machine, &disk)) {
            abort();
        }
        machine->shutdown_requested = true;
        return true;
    }
    fast_forward = opts->icount.enabled && !opts->icount.sleep;
    if (opts->append) {
        if (!strcmp(opts->append, "timer-first")) {
            wake_order = TIMER_FIRST;
        } else if (!strcmp(opts->append, "both-ready")) {
            wake_order = BOTH_READY;
        } else {
            wake_order = SERIAL_FIRST;
        }
    }
    assert(guest_timer_init(&test_timer, machine, "test", timer_fire, machine->cpu));
    test_timer.idle_deadline = test_timer_deadline;
    IoResource port = {.base = 1, .size = 1};
    DeviceState* uart = io_register_device(&machine->io, IO_PORT, port, machine->cpu, &test_uart);
    return machine->cpu->runtime.machine == machine && io_connect_console(&machine->io, uart);
}

int checkpoint_cpu_config(CPUState* cpu, FILE* stream, bool save, bool check_cpu) {
    return 0;
}

int checkpoint_cpu_state(CPUState* cpu, FILE* stream, bool save) {
    return -ENOTSUP;
}

static void timer_fire(void* opaque, uint64_t now) {
    CPUState* cpu = opaque;
    if (cpu->runtime.halted && cpu->runtime.icount < HALT_AT + 1) {
        exit(1);
    }
    if (wake_order == TIMER_ONLY && active_deadline != UINT64_MAX && now >= active_deadline) {
        if (cpu->runtime.icount != ACTIVE_DEADLINE) {
            exit(1);
        }
        active_timer_fired = true;
        active_deadline = UINT64_MAX;
        cpu->runtime.external_irq = true;
    }
    if (deadline && deadline != UINT64_MAX && now >= deadline && wake_order != TIMER_ONLY) {
        pending |= TIMER_IRQ;
        cpu->runtime.external_irq = true;
        deadline = UINT64_MAX;
    }
}

bool interp_cpu_can_wake(CPUState* cpu) {
    if (wake_order == TIMER_ONLY) {
        return interp_clock_read(cpu) >= deadline;
    }
    if (!delivered && pending && wake_order == BOTH_READY && pending != (TIMER_IRQ | SERIAL_IRQ)) {
        exit(1);
    }
    return pending != 0;
}

void interp_cpu_deliver_exception(CPUState* cpu) {
    abort();
}

bool interp_cpu_deliver_irq(CPUState* cpu) {
    if (cpu->runtime.halted) {
        exit(1);
    }
    if (wake_order != TIMER_ONLY) {
        unsigned irq = pending & TIMER_IRQ ? TIMER_IRQ : SERIAL_IRQ;
        unsigned first = wake_order == SERIAL_FIRST ? SERIAL_IRQ : TIMER_IRQ;
        if (!(pending & irq) || (delivered & irq) || (!delivered && irq != first)) {
            exit(1);
        }
        pending &= ~irq;
        delivered |= irq;
        if (wake_order == TIMER_FIRST && irq == TIMER_IRQ) {
            puts("timer handled");
            fflush(stdout);
        }
    }
    cpu->runtime.external_irq = pending != 0;
    return true;
}

static uint64_t test_timer_deadline(void* opaque, uint64_t now) {
    (void)opaque;
    (void)now;
    if (wake_order == SERIAL_FIRST && !delivered) {
        puts("waiting for serial");
        fflush(stdout);
    }
    return monitor_active || !deadline || deadline == UINT64_MAX ? UINT64_MAX : deadline;
}

static void arm_idle_timer(void) {
    if (deadline && deadline != UINT64_MAX && !monitor_active) {
        guest_timer_mod(&test_timer, deadline);
    } else {
        guest_timer_del(&test_timer);
    }
}

int monitor_run(CPUState* cpu, const struct EmuOptions* opts) {
    monitor_active = true;
    console_enable_monitor();
    if (interp_run_until(cpu, UINT64_MAX, NULL, NULL) != INTERP_STOP_REQUEST ||
        !cpu->runtime.halted || cpu->runtime.icount != HALT_AT + 1) {
        return 1;
    }
    uint64_t paused_at = interp_clock_read(cpu);
    nanosleep(&(struct timespec){.tv_nsec = 20000000}, NULL);
    if (interp_clock_read(cpu) != paused_at) {
        return 1;
    }
    int request = console_monitor_take_request();
    if (request == CONSOLE_MONITOR_QUIT) {
        return 0;
    }
    if (request != CONSOLE_MONITOR_SWITCH) {
        return 1;
    }
    puts("monitor entered");
    fflush(stdout);
    if (console_monitor_read() != CONSOLE_MONITOR_SWITCH) {
        return 1;
    }
    uint8_t input[2];
    return console_read(input, sizeof(input)) != sizeof(input) ||
           input[0] != 0x01 || input[1] != 0x03;
}

uint64_t interp_step(CPUState* cpu) {
    if (cpu->runtime.icount == ARM_AT && wake_order == TIMER_ONLY) {
        active_deadline = ACTIVE_DEADLINE;
        guest_timer_mod(&test_timer, active_deadline);
        interp_request_event(cpu);
    } else if (cpu->runtime.icount == HALT_AT) {
        if (active_polls != 1 || (wake_order == TIMER_ONLY && !active_timer_fired)) {
            exit(1);
        }
        uint64_t now = interp_clock_read(cpu);
        if (wake_order == TIMER_ONLY) {
            deadline = DEADLINE;
        } else if (wake_order == BOTH_READY) {
            deadline = now;
        } else if (wake_order == SERIAL_FIRST) {
            deadline = fast_forward ? UINT64_MAX : now + INPUT_DEADLINE;
        } else {
            /* A connected but silent UART must not hold up a 10 s warp. */
            deadline = now + (fast_forward ? UINT64_C(10000000000) : DEADLINE - HALT_AT);
        }
        arm_idle_timer();
        cpu->runtime.halted = true;
    } else if (cpu->runtime.icount >= HALT_AT + 1) {
        if (wake_order == TIMER_ONLY) {
            exit(interp_clock_read(cpu) != deadline);
        }
        if (delivered == (TIMER_IRQ | SERIAL_IRQ)) {
            exit(0);
        }
        if (delivered == SERIAL_IRQ) {
            /* Keep a long initial deadline for host input and a short second wait. */
            deadline = interp_clock_read(cpu) + DEADLINE - HALT_AT;
            arm_idle_timer();
        }
        cpu->runtime.halted = true;
    }
    return cpu_env(cpu)->pc + 1;
}
