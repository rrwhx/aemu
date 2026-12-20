/* SPDX-License-Identifier: GPL-2.0-or-later */
/* RISC-V little-endian atomics and LR/SC reservations. */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/host-atomic.h"
#include "exec/interp-runtime.h"
#include "insns.h"
#ifdef CONFIG_USER_ONLY
#include "linux-user/mmap.h"
#include <sys/mman.h>
#else
#include "exec/system-memory.h"
#include "hw/core/machine.h"
#endif

enum AtomicOp {
    AMO_SWAP,
    AMO_ADD,
    AMO_AND,
    AMO_OR,
    AMO_XOR,
    AMO_MIN,
    AMO_MAX,
    AMO_MINU,
    AMO_MAXU,
    AMO_LR,
    AMO_SC,
};

static uint64_t amo_result(enum AtomicOp op, uint64_t old, uint64_t val, unsigned size) {
    int64_t signed_old = sextract64(old, 0, size * 8);
    int64_t signed_val = sextract64(val, 0, size * 8);
    switch (op) {
    case AMO_SWAP:
        return val;
    case AMO_ADD:
        return old + val;
    case AMO_AND:
        return old & val;
    case AMO_OR:
        return old | val;
    case AMO_XOR:
        return old ^ val;
    case AMO_MIN:
        return MIN(signed_old, signed_val);
    case AMO_MAX:
        return MAX(signed_old, signed_val);
    case AMO_MINU:
        return MIN(old, val);
    case AMO_MAXU:
        return MAX(old, val);
    default:
        g_assert_not_reached();
    }
}

static void* atomic_address(CPURISCVState* env, uint64_t va, unsigned size,
                            bool store, bool allow_unaligned, hwaddr* pa) {
    va = riscv_data_address(env, va);
    if ((va & (size - 1)) && (!allow_unaligned || (va & 15) + size > 16)) {
        env->badaddr = va;
        riscv_raise_exception(env, store ? RISCV_EXCP_STORE_AMO_ADDR_MIS : RISCV_EXCP_LOAD_ADDR_MIS, 0);
    }
#ifdef CONFIG_USER_ONLY
    *pa = va;
    return linux_user_access(env_cpu(env), *pa, size, store ? PROT_WRITE : PROT_READ);
#else
    MMUAccessType access = store ? MMU_DATA_STORE : MMU_DATA_LOAD;
    InterpDataAddress addr = interp_data_address(env_cpu(env), va, size, access);
    *pa = addr.physical;
    void* p = addr.host;
    MachineState* machine = env_cpu(env)->runtime.machine;
    if (!p) {
        if (machine_is_core(machine)) {
            interp_core_access_fault(env_cpu(env), AEMU_CORE_ADDRESS_PHYSICAL, *pa);
        }
        env->badaddr = va;
        riscv_raise_exception(env, store ? RISCV_EXCP_STORE_AMO_ACCESS_FAULT : RISCV_EXCP_LOAD_ACCESS_FAULT, 0);
    }
    return p;
#endif
}

static bool rv_atomic(CPURISCVState* env, int rd, int rs1, int rs2,
                      unsigned size, enum AtomicOp op) {
    uint64_t va = get_address(env, rs1, 0);
    hwaddr pa;
    bool unaligned = va & (size - 1);
    bool allow_unaligned = unaligned && size >= 4 && op != AMO_LR && op != AMO_SC &&
                           riscv_cpu_cfg(env)->ext_zama16b;
    void* p = atomic_address(env, va, size, op != AMO_LR, allow_unaligned, &pa);
    uint64_t val = op == AMO_LR ? 0 : extract64(get_gpr(env, rs2), 0, size * 8);
    if (op == AMO_SC) {
        uint64_t expected = env->load_val;
        bool ok = env->load_res == pa && env->load_size == size;
        env->load_res = UINT64_MAX;
        if (ok) {
            ok = host_atomic_cas_le(p, size, &expected, val);
        }
        if (ok) {
            interp_plugin_value(va, val, size, true);
        }
        interp_plugin_atomic(va, size, AEMU_ATOMIC_SC, ok);
        set_gpr(env, rd, !ok);
        return true;
    }
    uint64_t old = unaligned ? ldn_le_p(p, size) : host_atomic_load_le(p, size);
    uint64_t desired = 0;
    if (op == AMO_LR) {
        env->load_res = pa;
        env->load_size = size;
        env->load_val = old;
    } else {
        if (unaligned) {
            /* The interpreter completes the read and write before running
             * another guest instruction on the same CPU. */
            desired = amo_result(op, old, val, size);
            __atomic_thread_fence(__ATOMIC_RELEASE);
            stn_le_p(p, size, desired);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
        } else {
            do {
                desired = amo_result(op, old, val, size);
            } while (!host_atomic_cas_le(p, size, &old, desired));
        }
        invalidate_reservation(env, pa, size);
    }
    interp_plugin_value(va, old, size, false);
    if (op != AMO_LR) {
        interp_plugin_value(va, desired, size, true);
    }
    interp_plugin_atomic(va, size, op == AMO_LR ? AEMU_ATOMIC_LR : AEMU_ATOMIC_RMW, true);
    set_gpr(env, rd, sextract64(old, 0, size * 8));
    return true;
}

#define RV_ATOMIC(name, op, src)                                  \
    bool trans_##name##_w(DisasContext* env, arg_##name##_w* a) { \
        return rv_atomic(env, a->rd, a->rs1, src, 4, op);         \
    }                                                             \
    bool trans_##name##_d(DisasContext* env, arg_##name##_d* a) { \
        return rv_atomic(env, a->rd, a->rs1, src, 8, op);         \
    }

RV_ATOMIC(lr, AMO_LR, 0)
RV_ATOMIC(sc, AMO_SC, a->rs2)
RV_ATOMIC(amoswap, AMO_SWAP, a->rs2)
RV_ATOMIC(amoadd, AMO_ADD, a->rs2)
RV_ATOMIC(amoand, AMO_AND, a->rs2)
RV_ATOMIC(amoor, AMO_OR, a->rs2)
RV_ATOMIC(amoxor, AMO_XOR, a->rs2)
RV_ATOMIC(amomin, AMO_MIN, a->rs2)
RV_ATOMIC(amomax, AMO_MAX, a->rs2)
RV_ATOMIC(amominu, AMO_MINU, a->rs2)
RV_ATOMIC(amomaxu, AMO_MAXU, a->rs2)
#undef RV_ATOMIC

#define RV_SMALL_AMO(name, op, suffix, size)                                    \
    bool trans_##name##_##suffix(DisasContext* env, arg_##name##_##suffix* a) { \
        return riscv_cpu_cfg(env)->ext_zabha &&                                 \
               rv_atomic(env, a->rd, a->rs1, a->rs2, size, op);                 \
    }

#define RV_SUBWORD_AMO(name, op) \
    RV_SMALL_AMO(name, op, b, 1) \
    RV_SMALL_AMO(name, op, h, 2)

RV_SUBWORD_AMO(amoswap, AMO_SWAP)
RV_SUBWORD_AMO(amoadd, AMO_ADD)
RV_SUBWORD_AMO(amoand, AMO_AND)
RV_SUBWORD_AMO(amoor, AMO_OR)
RV_SUBWORD_AMO(amoxor, AMO_XOR)
RV_SUBWORD_AMO(amomin, AMO_MIN)
RV_SUBWORD_AMO(amomax, AMO_MAX)
RV_SUBWORD_AMO(amominu, AMO_MINU)
RV_SUBWORD_AMO(amomaxu, AMO_MAXU)

static bool rv_ordered_access(CPURISCVState* env, arg_atomic* a,
                              unsigned size, bool store) {
    if (!riscv_cpu_cfg(env)->ext_zalasr || !(store ? a->rl : a->aq)) {
        return false;
    }

    uint64_t va = get_address(env, a->rs1, 0);
    hwaddr pa;
    void* p = atomic_address(env, va, size, store, false, &pa);

    if (store) {
        uint64_t value = RS2;

        /* A seq_cst store also orders the following load in an RCsc pair. */
        host_atomic_store_le(p, size, value);
        invalidate_reservation(env, pa, size);
        interp_plugin_value(va, value, size, true);
    } else {
        uint64_t value = host_atomic_load_le(p, size);

        WRITE_RD(sextract64(value, 0, size * 8));
        interp_plugin_value(va, value, size, false);
    }
    return true;
}

#define RV_ORDERED(name, size, store)                                   \
    bool trans_##name##_aqrl(DisasContext* env, arg_##name##_aqrl* a) { \
        return rv_ordered_access(env, a, size, store);                  \
    }

RV_ORDERED(lb, 1, false)
RV_ORDERED(lh, 2, false)
RV_ORDERED(lw, 4, false)
RV_ORDERED(ld, 8, false)
RV_ORDERED(sb, 1, true)
RV_ORDERED(sh, 2, true)
RV_ORDERED(sw, 4, true)
RV_ORDERED(sd, 8, true)

static bool rv_cas(CPURISCVState* env, arg_atomic* a, unsigned size) {
    const RISCVCPUConfig* cfg = riscv_cpu_cfg(env);
    if (!cfg->ext_zacas || (size < 4 && !cfg->ext_zabha)) {
        return false;
    }

    uint64_t va = get_address(env, a->rs1, 0);
    hwaddr pa;
    void* p = atomic_address(env, va, size, true, false, &pa);
    uint64_t old = extract64(get_gpr(env, a->rd), 0, size * 8);
    uint64_t desired = extract64(RS2, 0, size * 8);

    bool success = host_atomic_cas_le(p, size, &old, desired);
    interp_plugin_value(va, old, size, false);
    if (success) {
        invalidate_reservation(env, pa, size);
        interp_plugin_value(va, desired, size, true);
    }
    interp_plugin_atomic(va, size, AEMU_ATOMIC_CAS, success);
    WRITE_RD(sextract64(old, 0, size * 8));
    return true;
}

#define RV_CAS(suffix, size)                                                \
    bool trans_amocas_##suffix(DisasContext* env, arg_amocas_##suffix* a) { \
        return rv_cas(env, a, size);                                        \
    }

RV_CAS(b, 1)
RV_CAS(h, 2)
RV_CAS(w, 4)
RV_CAS(d, 8)

static AtomicPair cas_reg_pair(CPURISCVState* env, unsigned reg) {
    if (reg == 0) {
        return (AtomicPair){0};
    }
    return (AtomicPair){cpu_to_le64(get_gpr(env, reg)), cpu_to_le64(get_gpr(env, reg + 1))};
}

bool trans_amocas_q(DisasContext* env, arg_amocas_q* a) {
    if (!riscv_cpu_cfg(env)->ext_zacas || ((a->rs2 | a->rd) & 1)) {
        return false;
    }
    uint64_t va = get_address(env, a->rs1, 0);
    hwaddr pa;
    AtomicPair* p = atomic_address(env, va, sizeof(*p), true, false, &pa);
    AtomicPair expected = cas_reg_pair(env, a->rd);
    AtomicPair desired = cas_reg_pair(env, a->rs2);
    AtomicPair old = interp_cas_pair(p, expected, desired);
    AtomicPair old_regs = {le64_to_cpu(old.lo), le64_to_cpu(old.hi)};

    interp_plugin_memory(va, &old, 16, false);
    bool success = old.lo == expected.lo && old.hi == expected.hi;
    if (success) {
        invalidate_reservation(env, pa, sizeof(*p));
        interp_plugin_memory(va, &desired, 16, true);
    }
    interp_plugin_atomic(va, 16, AEMU_ATOMIC_CAS, success);
    if (a->rd != 0) {
        WRITE_RD(old_regs.lo);
        set_gpr(env, a->rd + 1, old_regs.hi);
    }
    return true;
}

static bool wait_on_reservation(DisasContext* env, bool no_timeout) {
    if (!riscv_cpu_cfg(env)->ext_zawrs) {
        return false;
    }
#ifndef CONFIG_USER_ONLY
    if (no_timeout) {
        helper_wrs_nto(env);
    }
#endif
    /* Like QEMU, complete the wait immediately and discard the reservation. */
    env->load_res = UINT64_MAX;
    return true;
}

bool trans_wrs_nto(DisasContext* env, arg_wrs_nto* a) {
    return wait_on_reservation(env, true);
}

bool trans_wrs_sto(DisasContext* env, arg_wrs_sto* a) {
    return wait_on_reservation(env, false);
}

static void* shadow_address(CPURISCVState* env, target_ulong addr, unsigned size) {
    addr = riscv_data_address(env, addr);
    if (addr & (size - 1)) {
        env->badaddr = addr;
        riscv_raise_exception(env, RISCV_EXCP_STORE_AMO_ACCESS_FAULT, 0);
    }
#ifdef CONFIG_USER_ONLY
    return linux_user_shadow_ptr(env_cpu(env), addr, size, true);
#else
    return riscv_shadow_ptr(env, addr, size);
#endif
}

bool trans_sspush(DisasContext* env, arg_sspush* a) {
    if (!cpu_get_bcfien(env)) {
        return false;
    }
    unsigned size = env->xl == MXL_RV64 ? 8 : 4;
    target_ulong addr = env->ssp - size;
    uint64_t value = RS2;
    host_atomic_store_le(shadow_address(env, addr, size), size, value);
    interp_plugin_value(addr, value, size, true);
    env->ssp = addr;
    return true;
}

bool trans_sspopchk(DisasContext* env, arg_sspopchk* a) {
    if (!cpu_get_bcfien(env)) {
        return false;
    }
    unsigned size = env->xl == MXL_RV64 ? 8 : 4;
    uint64_t value = host_atomic_load_le(shadow_address(env, env->ssp, size), size);
    interp_plugin_value(env->ssp, value, size, false);
    if (value != extract64(RS1, 0, size * 8)) {
        env->sw_check_code = RISCV_EXCP_SW_CHECK_BCFI_TVAL;
        riscv_raise_exception(env, RISCV_EXCP_SW_CHECK, 0);
    }
    env->ssp += size;
    return true;
}

bool trans_ssrdp(DisasContext* env, arg_ssrdp* a) {
    if (!cpu_get_bcfien(env) || !a->rd) {
        return false;
    }
    WRITE_RD(env->ssp);
    return true;
}

static bool shadow_swap(CPURISCVState* env, arg_amoswap_w* a, unsigned size) {
    if (!riscv_cpu_cfg(env)->ext_zicfiss || !riscv_has_ext(env, RVA) ||
        (size == 8 && env->xl != MXL_RV64)) {
        return false;
    }
    target_ulong va = RS1;
    if (env->priv == PRV_M) {
        env->badaddr = va;
        riscv_raise_exception(env, RISCV_EXCP_STORE_AMO_ACCESS_FAULT, 0);
    }
    if (!cpu_get_bcfien(env)) {
#ifndef CONFIG_USER_ONLY
        if (env->virt_enabled && (env->menvcfg & MENVCFG_SSE)) {
            riscv_raise_exception(env, RISCV_EXCP_VIRT_INSTRUCTION_FAULT, 0);
        }
#endif
        return false;
    }
    void* p = shadow_address(env, va, size);
    uint64_t old = host_atomic_load_le(p, size);
    uint64_t value = RS2;
    while (!host_atomic_cas_le(p, size, &old, value)) {
    }
    interp_plugin_value(va, old, size, false);
    interp_plugin_value(va, value, size, true);
    interp_plugin_atomic(va, size, AEMU_ATOMIC_RMW, true);
    WRITE_RD(sextract64(old, 0, size * 8));
    return true;
}

bool trans_ssamoswap_w(DisasContext* env, arg_ssamoswap_w* a) {
    return shadow_swap(env, a, 4);
}

bool trans_ssamoswap_d(DisasContext* env, arg_ssamoswap_d* a) {
    return shadow_swap(env, a, 8);
}
