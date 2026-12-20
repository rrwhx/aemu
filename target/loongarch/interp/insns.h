#ifndef AEMU_LOONGARCH_INTERP_INSNS_H
#define AEMU_LOONGARCH_INTERP_INSNS_H

#include "exec/risc-insn.h"
#include "exec/risc-gpr.h"

typedef CPULoongArchState DisasContext;
#include "trans_la.h"

static inline bool loongarch_has_fpu(const CPULoongArchState* env, unsigned bytes) {
    switch (bytes) {
    case 8:
        return FIELD_EX32(env->cpucfg[2], CPUCFG2, FP);
    case 16:
        return FIELD_EX32(env->cpucfg[2], CPUCFG2, LSX);
    case 32:
        return FIELD_EX32(env->cpucfg[2], CPUCFG2, LASX);
    default:
        g_assert_not_reached();
    }
}

static inline void loongarch_check_euen(CPULoongArchState* env, unsigned bytes) {
#ifndef CONFIG_USER_ONLY
    switch (bytes) {
    case 8:
        if (!FIELD_EX64(env->CSR_EUEN, CSR_EUEN, FPE)) {
            do_raise_exception(env, EXCCODE_FPD, 0);
        }
        break;
    case 16:
        if (!FIELD_EX64(env->CSR_EUEN, CSR_EUEN, SXE)) {
            do_raise_exception(env, EXCCODE_SXD, 0);
        }
        break;
    case 32:
        if (!FIELD_EX64(env->CSR_EUEN, CSR_EUEN, ASXE)) {
            do_raise_exception(env, EXCCODE_ASXD, 0);
        }
        break;
    }
#endif
}

/* Enter exactly once, after decoding and before touching any operands. */
static inline bool loongarch_begin_fpu(CPULoongArchState* env, unsigned bytes) {
    if (!loongarch_has_fpu(env, bytes)) {
        return false;
    }
    loongarch_check_euen(env, bytes);
    INSN_COUNT(env, bytes == 8 ? COUNTER_INST_FP : bytes == 16 ? COUNTER_INST_LSX
                                                               : COUNTER_INST_LASX);
    return true;
}

static inline void loongarch_begin_lbt(CPULoongArchState* env) {
#ifndef CONFIG_USER_ONLY
    if (!FIELD_EX64(env->CSR_EUEN, CSR_EUEN, BTE)) {
        do_raise_exception(env, EXCCODE_BTD, 0);
    }
#endif
    INSN_COUNT(env, COUNTER_INST_LBT);
}

#ifndef CONFIG_USER_ONLY
static inline void loongarch_check_privilege(CPULoongArchState* env, unsigned plv) {
    if (FIELD_EX64(env->CSR_CRMD, CSR_CRMD, PLV) != plv) {
        do_raise_exception(env, EXCCODE_IPE, 0);
    }
}
#endif

#define RD get_gpr(env, a->rd)
#define RJ get_gpr(env, a->rj)
#define RK get_gpr(env, a->rk)

static inline bool get_fcc(const CPULoongArchState* env, unsigned reg) {
    return env->cf[reg];
}

static inline void set_fcc(CPULoongArchState* env, unsigned reg, bool value) {
    env->cf[reg] = value;
}

static inline VReg* vreg(CPULoongArchState* env, unsigned reg) {
    return &env->fpr[reg].vreg;
}

/* LBT's rotating register stack only applies to scalar FP accesses. */
static inline unsigned fpr_index(const CPULoongArchState* env, unsigned reg) {
    return reg < 8 && (env->fcsr0 & (1 << 6)) ? (reg + env->x86_top) & 7 : reg;
}

static inline int64_t get_fpr(CPULoongArchState* env, unsigned reg) {
    return vreg(env, fpr_index(env, reg))->D[0];
}

static inline void set_fpr(CPULoongArchState* env, unsigned reg, int64_t value) {
    vreg(env, fpr_index(env, reg))->D[0] = value;
}

static inline uint64_t nanbox_word(uint32_t word) {
    return UINT64_C(0xffffffff00000000) | word;
}

__attribute__((visibility("hidden"))) uint32_t loongarch_fcmp_flags(int cond);

#endif
