#ifndef AEMU_INTERP_RUNTIME_H
#define AEMU_INTERP_RUNTIME_H

#include "exec/exec-events.h"
#include "exec/cpu-model.h"
#include "cpu.h"

static inline void interp_tlb_flush(CPUState* cpu) {
#ifndef CONFIG_USER_ONLY
    soft_tlb_flush(&cpu->runtime.tlb);
#endif
}

static inline MachineState* interp_cpu_machine(const CPUState* cpu) {
    return cpu->runtime.machine;
}

static inline uint64_t interp_current_pc(const CPUState* cpu) {
    return cpu_env(cpu)->pc;
}

static inline uint64_t* interp_pc_slot(CPUState* cpu) {
    return &cpu_env(cpu)->pc;
}

/* A target executes one instruction with the faulting PC still visible.
 * The shared run loop publishes the returned PC before reporting retirement. */
__attribute__((visibility("hidden"))) uint64_t interp_step(CPUState* cpu);

static inline void interp_commit_pc(CPUState* cpu, uint64_t next_pc) {
    *interp_pc_slot(cpu) = next_pc;
}

static inline uint64_t* interp_gprs(CPUState* cpu) {
#ifdef TARGET_AARCH64
    return cpu_env(cpu)->x;
#else
    return cpu_env(cpu)->gpr;
#endif
}

static inline _Noreturn void interp_core_exception(CPUState* cpu, AemuCoreExceptionSource source,
                                                   uint64_t code, AemuCoreAddressSpace space,
                                                   uint64_t address) {
    interp_record_exception(&cpu->runtime, source, code, space, address);
    interp_stop(&cpu->runtime, INTERP_STOP_EXCEPTION, code);
}

static inline _Noreturn void interp_core_trap(CPUState* cpu, uint64_t code,
                                              bool has_address, uint64_t address) {
    interp_core_exception(cpu, AEMU_CORE_EXCEPTION_CPU, code,
                          has_address ? AEMU_CORE_ADDRESS_VIRTUAL : AEMU_CORE_ADDRESS_NONE,
                          has_address ? address : 0);
}

static inline _Noreturn void interp_core_access_fault(CPUState* cpu, AemuCoreAddressSpace space,
                                                      uint64_t address) {
    interp_record_exception(&cpu->runtime, AEMU_CORE_EXCEPTION_ACCESS, 0, space, address);
    interp_stop(&cpu->runtime, INTERP_STOP_FAULT, address);
}

static inline void interp_request_event(CPUState* cpu) {
#ifndef CONFIG_USER_ONLY
    if (interp_cpu_machine(cpu)) {
        cpu->runtime.next_event_icount = exec_icount_after(cpu->runtime.icount, 1);
    }
#endif
}

/* A machine owns its attached CPU. With a null machine, the caller owns it. */
CPUState* interp_cpu_create(MachineState* machine);
void interp_cpu_destroy(CPUState* cpu);
bool interp_cpu_reset_core(MachineState* machine, const char* model, InterpCPUError* error);
#ifndef CONFIG_USER_ONLY
void interp_request_shutdown(MachineState* machine);
#endif
__attribute__((visibility("hidden"))) void interp_cpu_init(CPUState* cpu);
_Noreturn void interp_exit(CPUState* cpu, unsigned status);

#endif
