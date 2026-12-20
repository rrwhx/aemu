#include "qemu/osdep.h"
#include "exec/plugin.h"
#include "qemu/emu-utils.h"
#include "exec-loop.h"
#include "exec/interp-runtime.h"
#include "hw/core/machine.h"
#include "linux-user/interp.h"
#include "hw/core/clock.h"

#ifdef CONFIG_USER_ONLY
#include "linux-user/signal.h"
#endif

int qemu_loglevel;
FILE* logfile;

_Noreturn void cpu_loop_exit(CPUState* cpu) {
    /* Drop decoder temporaries before touching the guest exception frame. */
    interp_abort_insn(&cpu->runtime);
}

_Noreturn void cpu_fault(CPUState* cpu, const char* fmt, ...) {
    if (machine_is_core(interp_cpu_machine(cpu))) {
        interp_record_exception(&cpu->runtime, AEMU_CORE_EXCEPTION_INTERNAL, 0,
                                AEMU_CORE_ADDRESS_NONE, 0);
        interp_stop(&cpu->runtime, INTERP_STOP_FAULT, cpu_env(cpu)->pc);
    }
    va_list ap;
    fprintf(stderr, "aemu: pc=%#" PRIx64 " icount=%" PRIu64 ": ", cpu_env(cpu)->pc, cpu->runtime.icount);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    interp_stop(&cpu->runtime, INTERP_STOP_FAULT, cpu_env(cpu)->pc);
}

static __attribute__((cold)) void log_instruction(CPUState* cpu) {
    if (qemu_loglevel_mask(CPU_LOG_HISTORY)) {
        InterpHistory* h = &cpu->runtime.history;
        unsigned index = h->count++ % INTERP_HISTORY_SIZE;
        h->entries[index].pc = interp_current_pc(cpu);
        h->entries[index].icount = cpu->runtime.icount;
    }
    if (qemu_loglevel_mask(CPU_LOG_EXEC)) {
        qemu_log("pc:%" PRIx64 "\n", interp_current_pc(cpu));
    }
    if (qemu_loglevel_mask(CPU_LOG_TB_CPU)) {
        FILE* out = logfile ? logfile : stderr;
        interp_dump_registers(cpu, out);
        if (qemu_loglevel_mask(CPU_LOG_TB_FPU)) {
            interp_dump_fpu(cpu, out);
        }
    }
}

typedef struct InterpRunControl {
    bool core;
    uint64_t start, budget;
} InterpRunControl;

_Noreturn void interp_exit(CPUState* cpu, unsigned status) {
    interp_stop(&cpu->runtime, INTERP_STOP_EXIT, status & 255);
}

_Noreturn void cpu_user_signal(CPUState* cpu, int sig) {
#ifdef CONFIG_USER_ONLY
    cpu_user_fault(cpu, sig, (LinuxUserFault){.address = interp_current_pc(cpu)});
#else
    if (machine_is_core(interp_cpu_machine(cpu))) {
        interp_core_exception(cpu, AEMU_CORE_EXCEPTION_SIGNAL, sig, AEMU_CORE_ADDRESS_NONE, 0);
    }
    interp_stop(&cpu->runtime, INTERP_STOP_SIGNAL, sig);
#endif
}

#ifdef CONFIG_USER_ONLY
_Noreturn void cpu_user_fault(CPUState* cpu, int sig, LinuxUserFault fault) {
    if (machine_is_core(interp_cpu_machine(cpu))) {
        interp_core_exception(cpu, AEMU_CORE_EXCEPTION_SIGNAL, sig, AEMU_CORE_ADDRESS_NONE, 0);
    }
    qemu_log_mask(CPU_LOG_INT | LOG_GUEST_ERROR | (sig == SIGILL ? LOG_UNIMP : 0),
                  "signal=%d pc=0x%" PRIx64 " trap=%d code=%d address=0x%" PRIx64 "\n",
                  sig, interp_current_pc(cpu), (int)fault.trap, fault.code, (uint64_t)fault.address);
    cpu->runtime.user.fault = fault;
    interp_stop(&cpu->runtime, INTERP_STOP_SIGNAL, sig);
}
#endif

/* Capture the bank before a return from exception can change privilege. */
static inline uint64_t* interp_retirement_counter(CPUState* cpu) {
#if defined(CONFIG_STAT) && !defined(CONFIG_USER_ONLY)
    return &cpu->runtime.insn_counters[interp_privilege(cpu_env(cpu))][COUNTER_INST];
#else
    return NULL;
#endif
}

static inline InterpStopReason interp_check_run_limit(CPUState* cpu, const InterpRunControl* control,
                                                      uint64_t icount) {
    if (control->core) {
        if (cpu->runtime.stop != INTERP_CONTINUE) {
            return cpu->runtime.stop;
        }
        if (cpu->runtime.halted) {
            return INTERP_STOP_HALTED;
        }
    }
    if (control->budget != UINT64_MAX && icount - control->start == control->budget) {
        return INTERP_STOP_BUDGET;
    }
    if (control->core) {
        cpu->runtime.exception.pc = interp_current_pc(cpu);
    }
    return INTERP_CONTINUE;
}

/* As in QEMU's cpu_exec_loop, keep the instruction loop outside the
 * sigsetjmp frame so the compiler can keep live values in registers. */
static InterpStopReason __attribute__((noinline))
interp_run_loop(CPUState* cpu, const InterpRunControl* control, InterpStopCheck check, void* opaque) {
    InterpRuntime* runtime = &cpu->runtime;
    bool core = control->core;
    bool check_limit = core || control->budget != UINT64_MAX;
#ifndef CONFIG_USER_ONLY
    MachineState* machine = interp_cpu_machine(cpu);
    bool run_board = machine && machine->mode == MACHINE_MODE_SYSTEM;
    bool run_events = run_board || (machine && machine->timer_count &&
                                    (core || machine->mode == MACHINE_MODE_COSIM));
#endif
    InterpStopReason stop;
    for (;;) {
        if (unlikely(check_limit)) {
            stop = interp_check_run_limit(cpu, control, runtime->icount);
            if (stop != INTERP_CONTINUE) {
#ifndef CONFIG_USER_ONLY
                if (run_board && machine->shutdown_requested) {
                    stop = interp_poll_events(cpu);
                }
#endif
                return stop;
            }
        }
#ifndef CONFIG_USER_ONLY
        if (unlikely(run_events && (runtime->icount >= runtime->next_event_icount ||
                                    (run_board && runtime->halted)))) {
            stop = interp_poll_events(cpu);
            if (stop != INTERP_CONTINUE) {
                return stop;
            }
        }
        if (unlikely(interp_cpu_irq_pending(cpu))) {
            if (interp_cpu_deliver_irq(cpu)) {
                INTERP_COUNT(cpu, interrupts);
            }
            if (core) {
                runtime->exception.pc = interp_current_pc(cpu);
            }
        }
#endif
        /* IRQ and exception delivery can select a different instruction. */
        if (unlikely(check)) {
            stop = check(cpu, opaque);
            if (stop != INTERP_CONTINUE) {
                return stop;
            }
        }
        if (unlikely(qemu_loglevel_mask(CPU_LOG_EXEC | CPU_LOG_TB_CPU | CPU_LOG_HISTORY))) {
            log_instruction(cpu);
        }
#ifdef CONFIG_PLUGIN
        bool observed = unlikely(runtime->plugin) && interp_plugin_begin(cpu);
#endif
        /* Only a normally completed instruction publishes a successor and
         * retires. Faults and explicit stops return through the trap above. */
        uint64_t* counter = interp_retirement_counter(cpu);
        uint64_t next_pc = interp_step(cpu);
        interp_commit_pc(cpu, next_pc);
        ++runtime->icount;
        if (counter) {
            ++*counter;
        }
#ifdef CONFIG_PLUGIN
        if (unlikely(observed)) {
            interp_plugin_end(cpu, true);
        }
#endif
    }
}

InterpStopReason interp_run_until(CPUState* cpu, uint64_t budget, InterpStopCheck check,
                                  void* opaque) {
    MachineState* machine = interp_cpu_machine(cpu);
    InterpRuntime* runtime = &cpu->runtime;
    runtime->stop = INTERP_CONTINUE;
    runtime->stop_detail = 0;
    runtime->exception = (AemuCoreException){0};
    bool core = machine_is_core(machine);
    const InterpRunControl control = {
        .core = core,
        .start = runtime->icount,
        .budget = budget,
    };
#ifndef CONFIG_USER_ONLY
    const bool host_paced = machine && machine->mode != MACHINE_MODE_DIFF && !machine_uses_icount(machine);
    if (host_paced) {
        virtual_clock_resume(&machine->virtual_clock);
    }
#endif

    InterpStopReason stop;
    if (sigsetjmp(runtime->trap, 0) != 0) {
        /* A Linux-user trap can re-enter here when translated into a signal.
         * Count only the final delivery, including a handled guest signal. */
        if (runtime->stop == INTERP_STOP_EXCEPTION || runtime->stop == INTERP_STOP_SIGNAL ||
            runtime->stop == INTERP_STOP_FAULT) {
            INTERP_COUNT(cpu, exceptions);
        }
#ifdef CONFIG_PLUGIN
        interp_plugin_suspend();
#endif
#ifdef CONFIG_USER_ONLY
        if (runtime->stop == INTERP_STOP_SIGNAL && linux_user_setup_signal(cpu)) {
            runtime->stop = INTERP_CONTINUE;
            runtime->stop_detail = 0;
            goto run;
        }
#endif
        if (runtime->stop == INTERP_STOP_EXIT || runtime->stop == INTERP_STOP_SIGNAL ||
            runtime->stop == INTERP_STOP_FAULT) {
            stop = runtime->stop;
            goto stopped;
        }
        if (runtime->stop == INTERP_CONTINUE) {
            /* A target can redirect into a handler, stop a flat core or
             * translate the trap to a Linux signal and re-enter above. */
            interp_cpu_deliver_exception(cpu);
            INTERP_COUNT(cpu, exceptions);
        }
        if (core) {
            stop = runtime->stop == INTERP_CONTINUE ? INTERP_STOP_EXCEPTION : runtime->stop;
            goto stopped;
        }
#if !defined(CONFIG_USER_ONLY) && !defined(CONFIG_DIFF)
        /* Fault loops may make no retirement progress. Keep host input
         * responsive without advancing guest time or timer deadlines. */
        if (machine && machine->mode == MACHINE_MODE_SYSTEM) {
            if (machine->events.console_deadline > runtime->icount) {
                machine->events.console_deadline--;
            }
            if (machine->events.device_deadline > runtime->icount) {
                machine->events.device_deadline--;
            }
            runtime->next_event_icount = MIN(runtime->next_event_icount,
                                             MIN(machine->events.console_deadline, machine->events.device_deadline));
        }
#endif
    }

#ifdef CONFIG_USER_ONLY
run:
#endif
#ifdef CONFIG_PLUGIN
    /* A handled trap now has its actual handler PC. */
    interp_plugin_end(cpu, false);
#endif
    stop = interp_run_loop(cpu, &control, check, opaque);

stopped:
#ifdef CONFIG_PLUGIN
    interp_plugin_end(cpu, false);
#endif
#ifndef CONFIG_USER_ONLY
    if (host_paced) {
        virtual_clock_pause(&machine->virtual_clock);
    }
#endif
    return stop;
}
