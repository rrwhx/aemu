#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "exec/interp-runtime.h"
#include "hw/core/machine.h"
#include "exec/target.h"
#ifdef CONFIG_USER_ONLY
#include "linux-user/interp.h"
#include "linux-user/mmap.h"
#endif

#include <assert.h>
#include <sys/mman.h>

void interp_cpu_destroy(CPUState* cpu) {
#ifdef CONFIG_USER_ONLY
    linux_user_memory_destroy(cpu);
#endif
    munmap(cpu, sizeof(ArchCPU));
}

static CPUState* prepare_cpu(MachineState* machine) {
    /* Leave the decode cache on demand-zero pages until the guest uses it. */
    CPUState* cpu = mmap(NULL, sizeof(ArchCPU), PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (cpu == MAP_FAILED) {
        return NULL;
    }
    cpu->runtime.stop = INTERP_CONTINUE;
    cpu->runtime.machine = machine;
    interp_cpu_init(cpu);
    return cpu;
}

#ifndef CONFIG_USER_ONLY
static void cpu_timer_fire(void* opaque, uint64_t now) {
    CPUState* cpu = opaque;
    interp_target.timer.rearm(cpu, now);
}

static uint64_t cpu_timer_idle_deadline(void* opaque, uint64_t now) {
    CPUState* cpu = opaque;
    return interp_target.timer.idle_deadline(cpu, now);
}
#endif

static void attach_cpu(MachineState* machine, CPUState* cpu) {
    machine_attach_cpu(machine, cpu, interp_cpu_destroy);
#ifndef CONFIG_USER_ONLY
    if (machine->mode != MACHINE_MODE_DIFF && interp_target.timer.rearm) {
        GuestTimer* timer = &cpu->runtime.timer;
        bool registered = guest_timer_init(timer, machine, interp_target.timer.name,
                                           cpu_timer_fire, cpu);
        assert(registered);
        timer->owner = cpu;
        if (interp_target.timer.idle_deadline) {
            timer->idle_deadline = cpu_timer_idle_deadline;
        }
        interp_target.timer.rearm(cpu, interp_clock_read(cpu));
    }
    interp_reset_events(cpu);
#endif
}

CPUState* interp_cpu_create(MachineState* machine) {
    CPUState* cpu = prepare_cpu(machine);
    if (machine && cpu) {
        attach_cpu(machine, cpu);
    }
    return cpu;
}

bool interp_cpu_reset_core(MachineState* machine, const char* model, InterpCPUError* error) {
    /* No board devices hold CPU references on a flat core. Prepare all
     * fallible state before replacing its CPU and CPU-owned timers. */
    assert(machine_is_core(machine));
    CPUState* cpu = prepare_cpu(machine);
    if (!cpu) {
        return interp_cpu_error(error, "cannot allocate CPU");
    }
    if (!interp_cpu_apply(cpu, model, error)) {
        interp_cpu_destroy(cpu);
        return false;
    }
    /* Flat cores start at zero even when reset selects a firmware vector. */
    interp_commit_pc(cpu, 0);
#ifdef CONFIG_USER_ONLY
    if (!linux_user_init_registers(cpu)) {
        interp_cpu_destroy(cpu);
        return interp_cpu_error(error, "cannot initialize CPU");
    }
#else
    if (interp_target.init_flat) {
        interp_target.init_flat(cpu);
    }
#endif
    machine_release_cpu(machine);
    attach_cpu(machine, cpu);
    return true;
}
