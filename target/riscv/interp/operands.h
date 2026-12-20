#ifndef AEMU_RISCV_OPERANDS_H
#define AEMU_RISCV_OPERANDS_H

#include "exec/risc-gpr.h"

/* Zfinx aliases scalar floating-point operands to the integer file. */
static inline uint64_t get_fpr(CPURISCVState* env, unsigned reg) {
    return riscv_cpu_cfg(env)->ext_zfinx ? get_gpr(env, reg) : env->fpr[reg];
}

static inline void set_fpr(CPURISCVState* env, unsigned reg, uint64_t value) {
    if (riscv_cpu_cfg(env)->ext_zfinx) {
        set_gpr(env, reg, value);
    } else {
        env->fpr[reg] = value;
    }
}

static inline uint8_t* rvv_reg(CPURISCVState* env, unsigned reg) {
    return (uint8_t*)env->vreg + reg * riscv_cpu_cfg(env)->vlenb;
}

#endif
