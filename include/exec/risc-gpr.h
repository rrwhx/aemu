#ifndef AEMU_RISC_GPR_H
#define AEMU_RISC_GPR_H

#include "exec/gpr.h"
#include "cpu.h"
#include "exec/insn-ops.h"

/* RV64 and LA64 keep gpr[0] zero, including after bulk state imports. */
static inline uint64_t get_gpr(const CPUArchState* env, unsigned reg) {
    return interp_gpr_read(env->gpr, reg);
}

/* Discard only the write. Computing the result may access memory or trap. */
static inline void set_gpr(CPUArchState* env, unsigned reg, uint64_t value) {
    if (reg) {
        interp_gpr_write(env->gpr, reg, value);
    }
}

/* For decodetree handlers with one integer destination named rd. */
#define WRITE_RD(value) set_gpr(env, a->rd, (value))

#endif
