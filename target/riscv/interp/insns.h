#ifndef AEMU_RISCV_INTERP_INSNS_H
#define AEMU_RISCV_INTERP_INSNS_H

#include "exec/risc-insn.h"
#include "operands.h"

typedef CPURISCVState DisasContext;
#include "trans_rv32.h"
#include "trans_rv16.h"

#ifdef TARGET_RISCV32
#define get_xl(env) MXL_RV32
#elif defined(CONFIG_USER_ONLY)
#define get_xl(env) MXL_RV64
#else
#define get_xl(env) ((env)->xl)
#endif

static inline target_ulong riscv_pc_address(DisasContext* env, target_ulong address) {
    if (get_xl(env) == MXL_RV32) {
        return (int32_t)address;
    }
    return address;
}

/* Accessing FP registers in system mode checks and dirties mstatus.FS. */
static inline bool riscv_require_fpu(CPURISCVState* env) {
    INSN_COUNT(env, COUNTER_INST_FP);
#ifndef CONFIG_USER_ONLY
    if (riscv_cpu_cfg(env)->ext_zfinx) {
        return true;
    }
    if (!riscv_cpu_fp_enabled(env)) {
        return false;
    }
    riscv_mark_state_dirty(env, MSTATUS_FS);
#endif
    return true;
}

#define REQUIRE_FPU(env)               \
    do {                               \
        if (!riscv_require_fpu(env)) { \
            return false;              \
        }                              \
    } while (0)

#define REQUIRE_FP(env, available) \
    do {                           \
        if (!(available)) {        \
            return false;          \
        }                          \
        REQUIRE_FPU(env);          \
    } while (0)

#ifdef TARGET_RISCV32
#define get_address_xl(env) MXL_RV32
#elif defined(CONFIG_USER_ONLY)
#define get_address_xl(env) MXL_RV64
#else
#define get_address_xl(env) ((env)->address_xl)
#endif

#define RS1 get_gpr(env, a->rs1)
#define RS2 get_gpr(env, a->rs2)

static inline uint64_t or_combine_bytes(uint64_t value) {
    /* Fold each lane into its low bit, then expand that bit to a byte. */
    value |= value >> 4;
    value |= value >> 2;
    value |= value >> 1;
    return (value & UINT64_C(0x0101010101010101)) * 255;
}

static inline bool riscv_has_fp_s(DisasContext* env) {
    return riscv_has_ext(env, RVF) || riscv_cpu_cfg(env)->ext_zfinx;
}

static inline bool riscv_has_fp_d(DisasContext* env) {
    return riscv_has_ext(env, RVD) || riscv_cpu_cfg(env)->ext_zdinx;
}

/* Compute a canonical address from a register plus offset. */
static inline target_ulong get_address(DisasContext* env, int rs1, target_long imm) {
    target_long src1 = get_gpr(env, rs1);
    target_ulong addr = (target_ulong)src1 + imm;
    if (get_address_xl(env) == MXL_RV32) {
        addr = (uint32_t)addr;
    }
    return addr;
}

static inline void gen_set_rm(CPURISCVState* env, int rm) {
    helper_set_rounding_mode(env, rm);
}

#endif
