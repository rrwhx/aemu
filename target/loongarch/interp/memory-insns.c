#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "exec/memory-access.h"
#include "exec/interp-runtime.h"
#include "insns.h"
#include "internals.h"
#ifdef CONFIG_USER_ONLY
#include "linux-user/mmap.h"
#include "qemu/atomic.h"
#include "qemu/host-atomic.h"
#else
#include "exec/system-memory.h"
#endif

#ifndef CONFIG_USER_ONLY
InterpDataAddress interp_fill_tlb(CPUState* cpu, uint64_t va, unsigned size,
                                  MMUAccessType access, unsigned context) {
    int mode = (context & R_CSR_CRMD_PLV_MASK) == 0 ? MMU_KERNEL_IDX : MMU_USER_IDX;
    hwaddr pa;
    int prot;
    check_get_physical_address(cpu_env(cpu), &pa, &prot, va, access, mode);
    return interp_cache_access(cpu, va, pa, access);
}

uint64_t interp_mmio_fault(CPUState* cpu, uint64_t va, uint64_t pa, unsigned size,
                           MMUAccessType access) {
    assert(access == MMU_INST_FETCH);
    cpu_env(cpu)->CSR_BADV = va;
    do_raise_exception(cpu_env(cpu), EXCCODE_ADEF, 0);
}
#endif

static int8_t ld_b(CPULoongArchState* env, uint64_t va) {
    return cpu_ld(env_cpu(env), va, 1);
}

static void st_b(CPULoongArchState* env, uint64_t va, uint8_t data) {
    cpu_st(env_cpu(env), va, 1, data);
}

static int16_t ld_h(CPULoongArchState* env, uint64_t va) {
    return cpu_ld(env_cpu(env), va, 2);
}

static void st_h(CPULoongArchState* env, uint64_t va, uint16_t data) {
    cpu_st(env_cpu(env), va, 2, data);
}

static int32_t ld_w(CPULoongArchState* env, uint64_t va) {
    return cpu_ld(env_cpu(env), va, 4);
}

static void st_w(CPULoongArchState* env, uint64_t va, uint32_t data) {
    cpu_st(env_cpu(env), va, 4, data);
}

static int64_t ld_d(CPULoongArchState* env, uint64_t va) {
    return cpu_ld(env_cpu(env), va, 8);
}

static void st_d(CPULoongArchState* env, uint64_t va, uint64_t data) {
    cpu_st(env_cpu(env), va, 8, data);
}

GPR_INSN(ld_b, ld_b(env, RJ + a->imm))
GPR_INSN(ld_h, ld_h(env, RJ + a->imm))
GPR_INSN(ld_w, ld_w(env, RJ + a->imm))
GPR_INSN(ld_d, ld_d(env, RJ + a->imm))
GPR_INSN(ld_bu, (uint8_t)ld_b(env, RJ + a->imm))
GPR_INSN(ld_hu, (uint16_t)ld_h(env, RJ + a->imm))
GPR_INSN(ld_wu, (uint32_t)ld_w(env, RJ + a->imm))
GPR_INSN(ldx_b, ld_b(env, RJ + RK))
GPR_INSN(ldx_h, ld_h(env, RJ + RK))
GPR_INSN(ldx_w, ld_w(env, RJ + RK))
GPR_INSN(ldx_d, ld_d(env, RJ + RK))
GPR_INSN(ldx_bu, (uint8_t)ld_b(env, RJ + RK))
GPR_INSN(ldx_hu, (uint16_t)ld_h(env, RJ + RK))
GPR_INSN(ldx_wu, (uint32_t)ld_w(env, RJ + RK))
GPR_INSN(ldptr_w, ld_w(env, RJ + a->imm))
GPR_INSN(ldptr_d, ld_d(env, RJ + a->imm))

#define STORE_INSN(name, store, offset)                   \
    bool trans_##name(DisasContext* env, arg_##name* a) { \
        store(env, RJ + (offset), RD);                    \
        return true;                                      \
    }

STORE_INSN(st_b, st_b, a->imm)
STORE_INSN(st_h, st_h, a->imm)
STORE_INSN(st_w, st_w, a->imm)
STORE_INSN(st_d, st_d, a->imm)
STORE_INSN(stx_b, st_b, RK)
STORE_INSN(stx_h, st_h, RK)
STORE_INSN(stx_w, st_w, RK)
STORE_INSN(stx_d, st_d, RK)
STORE_INSN(stptr_w, st_w, a->imm)
STORE_INSN(stptr_d, st_d, a->imm)

#undef STORE_INSN

bool trans_preld(CPULoongArchState* env, arg_preld* restrict a) {
    return true;
}
bool trans_preldx(CPULoongArchState* env, arg_preldx* restrict a) {
    return true;
}
bool trans_dbar(CPULoongArchState* env, arg_dbar* restrict a) {
#ifdef CONFIG_USER_ONLY
    if (a->imm != 0xf && a->imm != 0x1f) {
        smp_mb();
    }
#endif
    return true;
}
bool trans_ibar(CPULoongArchState* env, arg_ibar* restrict a) {
    return true;
}
/* Bound-checking memory operations compare addresses as unsigned values.
 * ASRT*, in contrast, compares signed integers. BADV records Rj in both. */
static void check_bound(CPULoongArchState* env, int rj, int rk, bool greater) {
    if ((get_gpr(env, rj) > get_gpr(env, rk)) != greater) {
        env->CSR_BADV = get_gpr(env, rj);
        do_raise_exception(env, EXCCODE_BCE, 0);
    }
}

#define BOUND_MEM(NAME, BASE, GT)                              \
    bool trans_##NAME(CPULoongArchState* env, arg_##NAME* a) { \
        arg_rr_i op = {.rd = a->rd, .rj = a->rj, .imm = 0};    \
        check_bound(env, a->rj, a->rk, GT);                    \
        return trans_##BASE(env, &op);                         \
    }

BOUND_MEM(ldgt_b, ld_b, true)
BOUND_MEM(ldgt_h, ld_h, true)
BOUND_MEM(ldgt_w, ld_w, true)
BOUND_MEM(ldgt_d, ld_d, true)
BOUND_MEM(ldle_b, ld_b, false)
BOUND_MEM(ldle_h, ld_h, false)
BOUND_MEM(ldle_w, ld_w, false)
BOUND_MEM(ldle_d, ld_d, false)
BOUND_MEM(stgt_b, st_b, true)
BOUND_MEM(stgt_h, st_h, true)
BOUND_MEM(stgt_w, st_w, true)
BOUND_MEM(stgt_d, st_d, true)
BOUND_MEM(stle_b, st_b, false)
BOUND_MEM(stle_h, st_h, false)
BOUND_MEM(stle_w, st_w, false)
BOUND_MEM(stle_d, st_d, false)
#undef BOUND_MEM
static void check_atomic_alignment(CPULoongArchState* env, uint64_t addr, unsigned size) {
    if (addr & (size - 1)) {
        env->CSR_BADV = addr;
        do_raise_exception(env, EXCCODE_ALE, 0);
    }
}

enum AtomicOp {
    AM_SWAP,
    AM_ADD,
    AM_AND,
    AM_OR,
    AM_XOR,
    AM_MAX,
    AM_MIN,
    AM_MAXU,
    AM_MINU,
    AM_CAS
};

static uint64_t atomic_result(enum AtomicOp op, uint64_t old, uint64_t operand,
                              unsigned bits) {
    switch (op) {
    case AM_SWAP:
        return operand;
    case AM_ADD:
        return old + operand;
    case AM_AND:
        return old & operand;
    case AM_OR:
        return old | operand;
    case AM_XOR:
        return old ^ operand;
    case AM_MAX:
        return MAX(sextract64(old, 0, bits), sextract64(operand, 0, bits));
    case AM_MIN:
        return MIN(sextract64(old, 0, bits), sextract64(operand, 0, bits));
    case AM_MAXU:
        return MAX(old, operand);
    case AM_MINU:
        return MIN(old, operand);
    default:
        g_assert_not_reached();
    }
}

static bool atomic_rmw(CPULoongArchState* env, arg_rrr* a, enum AtomicOp op, unsigned size) {
    if (op != AM_CAS && a->rd && (a->rd == a->rj || a->rd == a->rk)) {
        return false;
    }

    CPUState* cpu = env_cpu(env);
    uint64_t addr = RJ;
    unsigned bits = 8 * size;
    uint64_t operand = extract64(RK, 0, bits);
    uint64_t expected = op == AM_CAS ? extract64(RD, 0, bits) : 0;
    uint64_t old, result;

    check_atomic_alignment(env, addr, size);
#ifdef CONFIG_USER_ONLY
    void* host = linux_user_access_in_page(cpu, addr, size, PROT_READ | PROT_WRITE);
    if (op == AM_CAS) {
        old = expected;
        result = host_atomic_cas_le(host, size, &old, operand) ? operand : old;
    } else {
        old = host_atomic_load_le(host, size);
        do {
            result = atomic_result(op, old, operand, bits);
        } while (!host_atomic_cas_le(host, size, &old, result));
    }
    INSN_COUNT(env, COUNTER_INST_LOAD);
    INSN_COUNT(env, COUNTER_INST_STORE);
    interp_plugin_value(addr, old, size, false);
    interp_plugin_value(addr, result, size, true);
#else
    /* The board runs one CPU and serializes execution with device polling. */
    old = cpu_ld(cpu, addr, size);
    result = op == AM_CAS ? (old == expected ? operand : old) : atomic_result(op, old, operand, bits);
    cpu_st(cpu, addr, size, result);
#endif
    interp_plugin_atomic(addr, size, op == AM_CAS ? AEMU_ATOMIC_CAS : AEMU_ATOMIC_RMW,
                         op != AM_CAS || old == expected);
    WRITE_RD(sextract64(old, 0, bits));
    return true;
}

/* The DB encodings have the same memory ordering in this in-order model. */
#define ATOMIC_OP(name, suffix, size, op, feature)                          \
    bool trans_am##name##_##suffix(CPULoongArchState* env, arg_rrr* a) {    \
        if (!FIELD_EX32(env->cpucfg[2], CPUCFG2, feature)) {                \
            return false;                                                   \
        }                                                                   \
        return atomic_rmw(env, a, op, size);                                \
    }                                                                       \
    bool trans_am##name##_db_##suffix(CPULoongArchState* env, arg_rrr* a) { \
        return trans_am##name##_##suffix(env, a);                           \
    }

#define ATOMIC_WD(name, op) ATOMIC_OP(name, w, 4, op, LAM) ATOMIC_OP(name, d, 8, op, LAM)
ATOMIC_WD(swap, AM_SWAP)
ATOMIC_WD(add, AM_ADD)
ATOMIC_WD(and, AM_AND)
ATOMIC_WD(or, AM_OR)
ATOMIC_WD(xor, AM_XOR)
ATOMIC_WD(max, AM_MAX)
ATOMIC_WD(min, AM_MIN)
ATOMIC_OP(max, wu, 4, AM_MAXU, LAM)
ATOMIC_OP(max, du, 8, AM_MAXU, LAM)
ATOMIC_OP(min, wu, 4, AM_MINU, LAM)
ATOMIC_OP(min, du, 8, AM_MINU, LAM)
ATOMIC_OP(add, b, 1, AM_ADD, LAM_BH)
ATOMIC_OP(add, h, 2, AM_ADD, LAM_BH)
ATOMIC_OP(swap, b, 1, AM_SWAP, LAM_BH)
ATOMIC_OP(swap, h, 2, AM_SWAP, LAM_BH)
ATOMIC_OP(cas, b, 1, AM_CAS, LAMCAS)
ATOMIC_OP(cas, h, 2, AM_CAS, LAMCAS)
ATOMIC_OP(cas, w, 4, AM_CAS, LAMCAS)
ATOMIC_OP(cas, d, 8, AM_CAS, LAMCAS)
#undef ATOMIC_WD
#undef ATOMIC_OP

static bool load_linked(CPULoongArchState* env, arg_rr_i* a, unsigned size) {
    uint64_t addr = RJ + a->imm;
    check_atomic_alignment(env, addr, size);
    bool pair = size == 8 && !(addr & 15) && FIELD_EX32(env->cpucfg[2], CPUCFG2, SCQ);
    uint64_t old;
    if (pair) {
        uint64_t words[2];
        interp_load_words(env_cpu(env), addr, words, sizeof(words));
        old = words[0];
        env->llval_hi = words[1];
    } else {
        old = size == 8 ? ld_d(env, addr) : ld_w(env, addr);
    }
    env->llsize = pair ? 16 : size;
    interp_plugin_atomic(addr, size, AEMU_ATOMIC_LR, true);
    env->lladdr = addr;
    env->llval = old;
    env->CSR_LLBCTL = FIELD_DP64(env->CSR_LLBCTL, CSR_LLBCTL, ROLLB, 1);
    WRITE_RD(old);
    return true;
}

static bool try_store_conditional(CPULoongArchState* env, uint64_t addr,
                                  uint64_t low, uint64_t high, unsigned size) {
    CPUState* cpu = env_cpu(env);
#ifdef CONFIG_USER_ONLY
    void* host = linux_user_access_in_page(cpu, addr, size, PROT_READ | PROT_WRITE);
    uint64_t observed[2] = {env->llval, env->llval_hi};
    bool success;
    if (size < 16) {
        unsigned bits = size * 8;
        observed[0] = extract64(env->llval, 0, bits);
        success = (uint64_t)sextract64(observed[0], 0, bits) == env->llval &&
                  host_atomic_cas_le(host, size, observed, low);
    } else {
        AtomicPair expected = {cpu_to_le64(env->llval), cpu_to_le64(env->llval_hi)};
        AtomicPair desired = {cpu_to_le64(low), cpu_to_le64(high)};
        AtomicPair old = interp_cas_pair(host, expected, desired);
        observed[0] = le64_to_cpu(old.lo);
        observed[1] = le64_to_cpu(old.hi);
        success = old.lo == expected.lo && old.hi == expected.hi;
    }
    INSN_COUNT(env, COUNTER_INST_LOAD);
    interp_plugin_value(addr, ((__uint128_t)observed[1] << 64) | observed[0], size, false);
    if (success) {
        INSN_COUNT(env, COUNTER_INST_STORE);
        interp_plugin_value(addr, ((__uint128_t)high << 64) | low, size, true);
    }
    return success;
#else
    uint64_t words[2] = {low, high};
    if (size == 16) {
        uint64_t old[2];
        interp_load_words(cpu, addr, old, size);
        if (old[0] != env->llval || old[1] != env->llval_hi) {
            return false;
        }
        interp_store_words(cpu, addr, words, size);
    } else {
        uint64_t old = size == 4 ? ld_w(env, addr) : ld_d(env, addr);
        if (old != env->llval) {
            return false;
        }
        cpu_st(cpu, addr, size, low);
    }
    return true;
#endif
}

static bool store_conditional(CPULoongArchState* env, unsigned rd, uint64_t addr, uint64_t high,
                              unsigned size) {
    bool success = FIELD_EX64(env->CSR_LLBCTL, CSR_LLBCTL, ROLLB) && env->lladdr == addr &&
                   (size != 16 || env->llsize == 16);
    if (success) {
        check_atomic_alignment(env, addr, size);
        success = try_store_conditional(env, addr, get_gpr(env, rd), high, size);
    }
    env->CSR_LLBCTL = FIELD_DP64(env->CSR_LLBCTL, CSR_LLBCTL, ROLLB, 0);
    interp_plugin_atomic(addr, size, AEMU_ATOMIC_SC, success);
    set_gpr(env, rd, success);
    return true;
}

#define LLSC(suffix, size)                                          \
    bool trans_ll_##suffix(CPULoongArchState* env, arg_rr_i* a) {   \
        return load_linked(env, a, size);                           \
    }                                                               \
    bool trans_sc_##suffix(CPULoongArchState* env, arg_rr_i* a) {   \
        return store_conditional(env, a->rd, RJ + a->imm, 0, size); \
    }
LLSC(w, 4)
LLSC(d, 8)
#undef LLSC

bool trans_sc_q(DisasContext* env, arg_sc_q* a) {
    /* As in QEMU's LA64 decoder, SC.Q without a pair reservation fails.
     * CPUCFG2.SCQ controls whether LL.D establishes that reservation. */
    return store_conditional(env, a->rd, RJ, RK, 16);
}

bool trans_fld_s(CPULoongArchState* env, arg_fld_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    set_fpr(env, a->fd, nanbox_word(ld_w(env, RJ + a->imm)));
    return true;
}
bool trans_fst_s(CPULoongArchState* env, arg_fst_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    st_w(env, RJ + a->imm, get_fpr(env, a->fd));
    return true;
}
bool trans_fld_d(CPULoongArchState* env, arg_fld_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    set_fpr(env, a->fd, ld_d(env, RJ + a->imm));
    return true;
}
bool trans_fst_d(CPULoongArchState* env, arg_fst_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    st_d(env, RJ + a->imm, get_fpr(env, a->fd));
    return true;
}
bool trans_fldx_s(CPULoongArchState* env, arg_fldx_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    set_fpr(env, a->fd, nanbox_word(ld_w(env, RJ + RK)));
    return true;
}
bool trans_fldx_d(CPULoongArchState* env, arg_fldx_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    set_fpr(env, a->fd, ld_d(env, RJ + RK));
    return true;
}
bool trans_fstx_s(CPULoongArchState* env, arg_fstx_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    st_w(env, RJ + RK, get_fpr(env, a->fd));
    return true;
}
bool trans_fstx_d(CPULoongArchState* env, arg_fstx_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    st_d(env, RJ + RK, get_fpr(env, a->fd));
    return true;
}
#define BOUND_FMEM(NAME, BASE, GT)                             \
    bool trans_##NAME(CPULoongArchState* env, arg_##NAME* a) { \
        arg_fr_i op = {.fd = a->fd, .rj = a->rj, .imm = 0};    \
        if (!loongarch_begin_fpu(env, 8)) {                    \
            return false;                                      \
        }                                                      \
        check_bound(env, a->rj, a->rk, GT);                    \
        return trans_##BASE(env, &op);                         \
    }

BOUND_FMEM(fldgt_s, fld_s, true)
BOUND_FMEM(fldgt_d, fld_d, true)
BOUND_FMEM(fldle_s, fld_s, false)
BOUND_FMEM(fldle_d, fld_d, false)
BOUND_FMEM(fstgt_s, fst_s, true)
BOUND_FMEM(fstgt_d, fst_d, true)
BOUND_FMEM(fstle_s, fst_s, false)
BOUND_FMEM(fstle_d, fst_d, false)
#undef BOUND_FMEM

bool trans_vld(CPULoongArchState* env, arg_vld* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    interp_load_words(env_cpu(env), RJ + a->imm,
                      vreg(env, a->vd)->UD, 16);
    return true;
}
bool trans_vst(CPULoongArchState* env, arg_vst* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    interp_store_words(env_cpu(env), RJ + a->imm,
                       vreg(env, a->vd)->UD, 16);
    return true;
}
bool trans_vldx(CPULoongArchState* env, arg_vldx* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    uint64_t va = RJ + RK;
    interp_load_words(env_cpu(env), va, vreg(env, a->vd)->UD, 16);
    return true;
}
bool trans_vstx(CPULoongArchState* env, arg_vstx* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    uint64_t va = RJ + RK;
    interp_store_words(env_cpu(env), va, vreg(env, a->vd)->UD, 16);
    return true;
}
bool trans_vldrepl_b(CPULoongArchState* env, arg_vldrepl_b* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    int8_t data = ld_b(env, RJ + a->imm);
    for (size_t i = 0; i < 16; i++) {
        vreg(env, a->vd)->B[i] = data;
    }
    return true;
}
bool trans_vldrepl_h(CPULoongArchState* env, arg_vldrepl_h* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    int16_t data = ld_h(env, RJ + a->imm);
    for (size_t i = 0; i < 8; i++) {
        vreg(env, a->vd)->H[i] = data;
    }
    return true;
}
bool trans_vldrepl_w(CPULoongArchState* env, arg_vldrepl_w* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    int32_t data = ld_w(env, RJ + a->imm);
    for (size_t i = 0; i < 4; i++) {
        vreg(env, a->vd)->W[i] = data;
    }
    return true;
}
bool trans_vldrepl_d(CPULoongArchState* env, arg_vldrepl_d* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    int64_t data = ld_d(env, RJ + a->imm);
    for (size_t i = 0; i < 2; i++) {
        vreg(env, a->vd)->D[i] = data;
    }
    return true;
}
bool trans_vstelm_b(CPULoongArchState* env, arg_vstelm_b* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    st_b(env, RJ + a->imm, vreg(env, a->vd)->B[a->imm2]);
    return true;
}
bool trans_vstelm_h(CPULoongArchState* env, arg_vstelm_h* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    st_h(env, RJ + a->imm, vreg(env, a->vd)->H[a->imm2]);
    return true;
}
bool trans_vstelm_w(CPULoongArchState* env, arg_vstelm_w* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    st_w(env, RJ + a->imm, vreg(env, a->vd)->W[a->imm2]);
    return true;
}
bool trans_vstelm_d(CPULoongArchState* env, arg_vstelm_d* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    st_d(env, RJ + a->imm, vreg(env, a->vd)->D[a->imm2]);
    return true;
}

bool trans_xvld(CPULoongArchState* env, arg_xvld* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    interp_load_words(env_cpu(env), RJ + a->imm,
                      vreg(env, a->vd)->UD, 32);
    return true;
}
bool trans_xvldrepl_b(CPULoongArchState* env, arg_xvldrepl_b* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int8_t data = ld_b(env, RJ + a->imm);
    for (size_t i = 0; i < 32; i++) {
        vreg(env, a->vd)->B[i] = data;
    }
    return true;
}
bool trans_xvldrepl_h(CPULoongArchState* env, arg_xvldrepl_h* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int16_t data = ld_h(env, RJ + a->imm);
    for (size_t i = 0; i < 16; i++) {
        vreg(env, a->vd)->H[i] = data;
    }
    return true;
}
bool trans_xvldrepl_w(CPULoongArchState* env, arg_xvldrepl_w* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int32_t data = ld_w(env, RJ + a->imm);
    for (size_t i = 0; i < 8; i++) {
        vreg(env, a->vd)->W[i] = data;
    }
    return true;
}
bool trans_xvldrepl_d(CPULoongArchState* env, arg_xvldrepl_d* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int64_t data = ld_d(env, RJ + a->imm);
    for (size_t i = 0; i < 4; i++) {
        vreg(env, a->vd)->D[i] = data;
    }
    return true;
}
bool trans_xvldx(CPULoongArchState* env, arg_xvldx* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    uint64_t va = RJ + RK;
    interp_load_words(env_cpu(env), va, vreg(env, a->vd)->UD, 32);
    return true;
}

bool trans_xvst(CPULoongArchState* env, arg_xvst* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    interp_store_words(env_cpu(env), RJ + a->imm,
                       vreg(env, a->vd)->UD, 32);
    return true;
}
bool trans_xvstelm_b(CPULoongArchState* env, arg_xvstelm_b* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    st_b(env, RJ + a->imm, vreg(env, a->vd)->B[a->imm2]);
    return true;
}
bool trans_xvstelm_h(CPULoongArchState* env, arg_xvstelm_h* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    st_h(env, RJ + a->imm, vreg(env, a->vd)->H[a->imm2]);
    return true;
}
bool trans_xvstelm_w(CPULoongArchState* env, arg_xvstelm_w* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    st_w(env, RJ + a->imm, vreg(env, a->vd)->W[a->imm2]);
    return true;
}
bool trans_xvstelm_d(CPULoongArchState* env, arg_xvstelm_d* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    st_d(env, RJ + a->imm, vreg(env, a->vd)->D[a->imm2]);
    return true;
}
bool trans_xvstx(CPULoongArchState* env, arg_xvstx* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    uint64_t va = RJ + RK;
    interp_store_words(env_cpu(env), va, vreg(env, a->vd)->UD, 32);
    return true;
}
