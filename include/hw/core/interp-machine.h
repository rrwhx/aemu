#ifndef AEMU_INTERP_MACHINE_H
#define AEMU_INTERP_MACHINE_H

#include "exec/interp-memory.h"
#include "exec/interp-runtime.h"
#include "hw/core/machine.h"

static inline bool interp_is_core(const CPUState* cpu) {
    return machine_is_core(cpu->runtime.machine);
}

static inline void interp_check_fetch_alignment(CPUState* cpu, uint64_t pc) {
    if (interp_is_core(cpu)) {
        interp_core_access_fault(cpu, AEMU_CORE_ADDRESS_VIRTUAL, pc);
    }
}

#endif
