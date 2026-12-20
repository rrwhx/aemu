/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef AEMU_RISCV_INTERP_DATA_ACCESS_H
#define AEMU_RISCV_INTERP_DATA_ACCESS_H

#include "cpu.h"
#include "exec/memory-access.h"

static inline void riscv_check_data_alignment(CPURISCVState* env, uint64_t addr,
                                              unsigned size, bool store) {
    if (unlikely((addr & (size - 1)) && !riscv_cpu_cfg(env)->ext_zicclsm)) {
        env->badaddr = addr;
        riscv_raise_exception(env, store ? RISCV_EXCP_STORE_AMO_ADDR_MIS : RISCV_EXCP_LOAD_ADDR_MIS, 0);
    }
}

static inline uint64_t riscv_ld(CPURISCVState* env, uint64_t addr, unsigned size) {
    addr = riscv_data_address(env, addr);
    riscv_check_data_alignment(env, addr, size, false);
    uint64_t value = cpu_ld(env_cpu(env), addr, size);
    if (riscv_cpu_cfg(env)->ext_ztso) {
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
    }
    return value;
}

static inline void riscv_st(CPURISCVState* env, uint64_t addr, unsigned size,
                            uint64_t value) {
    addr = riscv_data_address(env, addr);
    riscv_check_data_alignment(env, addr, size, true);
    if (riscv_cpu_cfg(env)->ext_ztso) {
        __atomic_thread_fence(__ATOMIC_RELEASE);
    }
    cpu_st(env_cpu(env), addr, size, value);
}

#endif
