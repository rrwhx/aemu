#include "qemu/osdep.h"
#include "exec/interp-control.h"
#include "insns.h"
#include "internals.h"
#ifdef CONFIG_USER_ONLY
#include "linux-user/interp.h"
#else
#include "hw/intc/loongarch-pch.h"
#endif
#include "exec/interp-runtime.h"

static bool rdtime(CPULoongArchState* env, arg_rr* a, unsigned shift, bool word) {
    if (loongarch_machine_mode(env) != MACHINE_MODE_DIFF) {
        uint64_t counter = interp_clock_read(env_cpu(env)) + env->CSR_CNTC;

        WRITE_RD(word ? sext32(counter >> shift) : counter >> shift);
        set_gpr(env, a->rj, env->CSR_TID);
    }
    return true;
}

bool trans_rdtimel_w(CPULoongArchState* env, arg_rdtimel_w* restrict a) {
    return rdtime(env, a, 0, true);
}

bool trans_rdtimeh_w(CPULoongArchState* env, arg_rdtimeh_w* restrict a) {
    return rdtime(env, a, 32, true);
}

bool trans_rdtime_d(CPULoongArchState* env, arg_rdtime_d* restrict a) {
    return rdtime(env, a, 0, false);
}
bool trans_cpucfg(CPULoongArchState* env, arg_cpucfg* restrict a) {
    uint64_t index = RJ;
    WRITE_RD(index >= ARRAY_SIZE(env->cpucfg) ? 0 : env->cpucfg[index]);
    return true;
}

bool trans_break(CPULoongArchState* env, arg_break* restrict a) {
#if defined(CONFIG_USER_ONLY)
    /* Linux uses BREAK 6 and 7 for arithmetic overflow and division by zero. */
    if (a->imm == 6 || a->imm == 7) {
        do_raise_exception(env, EXCCODE_FPE, 0);
    }
#endif
    do_raise_exception(env, EXCCODE_BRK, 0);
}

bool trans_syscall(InterpInsnContext* ctx, arg_syscall* restrict a) {
    DisasContext* env = ctx->env;
#if defined(CONFIG_USER_ONLY)
    ctx->next_pc = linux_user_syscall(env_cpu(env), LINUX_SYSCALL_NATIVE, ctx->next_pc);
#else
    INTERP_COUNT(env_cpu(env), syscalls);
    do_raise_exception(env, EXCCODE_SYS, 0);
#endif
    return true;
}

#ifdef CONFIG_USER_ONLY
bool trans_csrrd(CPULoongArchState* env, arg_csrrd* restrict a) {
    return false;
}
bool trans_csrwr(CPULoongArchState* env, arg_csrwr* restrict a) {
    return false;
}
bool trans_csrxchg(CPULoongArchState* env, arg_csrxchg* restrict a) {
    return false;
}
bool trans_iocsrrd_b(CPULoongArchState* env, arg_iocsrrd_b* restrict a) {
    return false;
}
bool trans_iocsrrd_h(CPULoongArchState* env, arg_iocsrrd_h* restrict a) {
    return false;
}
bool trans_iocsrrd_w(CPULoongArchState* env, arg_iocsrrd_w* restrict a) {
    return false;
}
bool trans_iocsrrd_d(CPULoongArchState* env, arg_iocsrrd_d* restrict a) {
    return false;
}
bool trans_iocsrwr_b(CPULoongArchState* env, arg_iocsrwr_b* restrict a) {
    return false;
}
bool trans_iocsrwr_h(CPULoongArchState* env, arg_iocsrwr_h* restrict a) {
    return false;
}
bool trans_iocsrwr_w(CPULoongArchState* env, arg_iocsrwr_w* restrict a) {
    return false;
}
bool trans_iocsrwr_d(CPULoongArchState* env, arg_iocsrwr_d* restrict a) {
    return false;
}
bool trans_tlbsrch(CPULoongArchState* env, arg_tlbsrch* restrict a) {
    return false;
}
bool trans_tlbrd(CPULoongArchState* env, arg_tlbrd* restrict a) {
    return false;
}
bool trans_tlbwr(CPULoongArchState* env, arg_tlbwr* restrict a) {
    return false;
}
bool trans_tlbfill(CPULoongArchState* env, arg_tlbfill* restrict a) {
    return false;
}
bool trans_tlbclr(CPULoongArchState* env, arg_tlbclr* restrict a) {
    return false;
}
bool trans_tlbflush(CPULoongArchState* env, arg_tlbflush* restrict a) {
    return false;
}
bool trans_invtlb(CPULoongArchState* env, arg_invtlb* restrict a) {
    return false;
}
bool trans_cacop(CPULoongArchState* env, arg_cacop* restrict a) {
    return false;
}
bool trans_ldpte(CPULoongArchState* env, arg_ldpte* restrict a) {
    return false;
}
bool trans_lddir(CPULoongArchState* env, arg_lddir* restrict a) {
    return false;
}
bool trans_ertn(InterpInsnContext* ctx, arg_ertn* restrict a) {
    return false;
}
bool trans_dbcl(CPULoongArchState* env, arg_dbcl* restrict a) {
    return false;
}
bool trans_idle(CPULoongArchState* env, arg_idle* restrict a) {
    return false;
}

#else

static uint64_t* loongarch_perf_csr(CPULoongArchState* env, unsigned csr_index) {
    unsigned offset = csr_index - LOONGARCH_CSR_PERFCTRL(0);
    unsigned index = offset / 2;

    return offset & 1 ? &env->CSR_PERFCNTR[index] : &env->CSR_PERFCTRL[index];
}

uint64_t helper_read_csr(CPULoongArchState* env, int csr_index) {
    uint64_t old_v = 0;
    if (FIELD_EX32(env->cpucfg[1], CPUCFG1, MSG_INT)) {
        if (csr_index >= LOONGARCH_CSR_MSGIS(0) && csr_index <= LOONGARCH_CSR_MSGIS(3)) {
            return env->CSR_MSGIS[csr_index - LOONGARCH_CSR_MSGIS(0)];
        }
        if (csr_index == LOONGARCH_CSR_MSGIR) {
            for (unsigned i = 0; i < ARRAY_SIZE(env->CSR_MSGIS); i++) {
                if (env->CSR_MSGIS[i]) {
                    unsigned bit = ctz64(env->CSR_MSGIS[i]);
                    env->CSR_MSGIS[i] &= env->CSR_MSGIS[i] - 1;
                    if (!(env->CSR_MSGIS[0] | env->CSR_MSGIS[1] | env->CSR_MSGIS[2] |
                          env->CSR_MSGIS[3])) {
                        env->CSR_ESTAT = FIELD_DP64(env->CSR_ESTAT, CSR_ESTAT, MSGINT, 0);
                    }
                    return 64 * i + bit;
                }
            }
            return 1U << 31;
        }
    }
    switch (csr_index) {
    case LOONGARCH_CSR_CRMD:
        old_v = env->CSR_CRMD;
        break;
    case LOONGARCH_CSR_PRMD:
        old_v = env->CSR_PRMD;
        break;
    case LOONGARCH_CSR_EUEN:
        old_v = env->CSR_EUEN;
        break;
    case LOONGARCH_CSR_MISC:
        old_v = env->CSR_MISC;
        break;
    case LOONGARCH_CSR_ECFG:
        old_v = env->CSR_ECFG;
        break;
    case LOONGARCH_CSR_ESTAT:
        old_v = env->CSR_ESTAT;
        break;
    case LOONGARCH_CSR_ERA:
        old_v = env->CSR_ERA;
        break;
    case LOONGARCH_CSR_BADV:
        old_v = env->CSR_BADV;
        break;
    case LOONGARCH_CSR_BADI:
        old_v = env->CSR_BADI;
        break;
    case LOONGARCH_CSR_EENTRY:
        old_v = env->CSR_EENTRY;
        break;
    case LOONGARCH_CSR_TLBIDX:
        old_v = sextract64(env->CSR_TLBIDX, 0, 32);
        break;
    case LOONGARCH_CSR_TLBEHI:
        old_v = sextract64(env->CSR_TLBEHI, 0, FIELD_EX64(env->cpucfg[1], CPUCFG1, VALEN) + 1);
        break;
    case LOONGARCH_CSR_TLBELO0:
        old_v = env->CSR_TLBELO0;
        break;
    case LOONGARCH_CSR_TLBELO1:
        old_v = env->CSR_TLBELO1;
        break;
    case LOONGARCH_CSR_ASID:
        old_v = env->CSR_ASID;
        break;
    case LOONGARCH_CSR_PGDL:
        old_v = env->CSR_PGDL;
        break;
    case LOONGARCH_CSR_PGDH:
        old_v = env->CSR_PGDH;
        break;
    case LOONGARCH_CSR_PGD:
        old_v = helper_csrrd_pgd(env);
        break;
    case LOONGARCH_CSR_PWCL:
        old_v = sextract64(env->CSR_PWCL, 0, 32);
        break;
    case LOONGARCH_CSR_PWCH:
        old_v = env->CSR_PWCH;
        break;
    case LOONGARCH_CSR_STLBPS:
        old_v = env->CSR_STLBPS;
        break;
    case LOONGARCH_CSR_RVACFG:
        old_v = env->CSR_RVACFG;
        break;
    case LOONGARCH_CSR_CPUID:
        old_v = env->CSR_CPUID;
        break;
    case LOONGARCH_CSR_PRCFG1:
        old_v = env->CSR_PRCFG1;
        break;
    case LOONGARCH_CSR_PRCFG2:
        old_v = env->CSR_PRCFG2;
        break;
    case LOONGARCH_CSR_PRCFG3:
        old_v = env->CSR_PRCFG3;
        break;
    case LOONGARCH_CSR_SAVE(0)... LOONGARCH_CSR_SAVE(15):
        old_v = env->CSR_SAVE[csr_index - LOONGARCH_CSR_SAVE(0)];
        break;
    case LOONGARCH_CSR_TID:
        old_v = sextract64(env->CSR_TID, 0, 32);
        break;
    case LOONGARCH_CSR_TCFG:
        old_v = env->CSR_TCFG;
        break;
    case LOONGARCH_CSR_TVAL:
        old_v = loongarch_timer_remaining(env);
        break;
    case LOONGARCH_CSR_CNTC:
        old_v = env->CSR_CNTC;
        break;
    case LOONGARCH_CSR_TICLR:
        old_v = 0;
        break;
    case LOONGARCH_CSR_LLBCTL:
        old_v = env->CSR_LLBCTL;
        break;
    case LOONGARCH_CSR_IMPCTL1:
        old_v = env->CSR_IMPCTL1;
        break;
    case LOONGARCH_CSR_IMPCTL2:
        old_v = env->CSR_IMPCTL2;
        break;
    case LOONGARCH_CSR_TLBRENTRY:
        old_v = env->CSR_TLBRENTRY;
        break;
    case LOONGARCH_CSR_TLBRBADV:
        old_v = env->CSR_TLBRBADV;
        break;
    case LOONGARCH_CSR_TLBRERA:
        old_v = env->CSR_TLBRERA;
        break;
    case LOONGARCH_CSR_TLBRSAVE:
        old_v = env->CSR_TLBRSAVE;
        break;
    case LOONGARCH_CSR_TLBRELO0:
        old_v = env->CSR_TLBRELO0;
        break;
    case LOONGARCH_CSR_TLBRELO1:
        old_v = env->CSR_TLBRELO1;
        break;
    case LOONGARCH_CSR_TLBREHI:
        old_v = sextract64(env->CSR_TLBREHI, 0, FIELD_EX64(env->cpucfg[1], CPUCFG1, VALEN) + 1);
        break;
    case LOONGARCH_CSR_TLBRPRMD:
        old_v = env->CSR_TLBRPRMD;
        break;
    case LOONGARCH_CSR_MERRCTL:
        old_v = env->CSR_MERRCTL;
        break;
    case LOONGARCH_CSR_MERRINFO1:
        old_v = env->CSR_MERRINFO1;
        break;
    case LOONGARCH_CSR_MERRINFO2:
        old_v = env->CSR_MERRINFO2;
        break;
    case LOONGARCH_CSR_MERRENTRY:
        old_v = env->CSR_MERRENTRY;
        break;
    case LOONGARCH_CSR_MERRERA:
        old_v = env->CSR_MERRERA;
        break;
    case LOONGARCH_CSR_MERRSAVE:
        old_v = env->CSR_MERRSAVE;
        break;
    case LOONGARCH_CSR_CTAG:
        old_v = env->CSR_CTAG;
        break;
    case LOONGARCH_CSR_PERFCTRL(0)... LOONGARCH_CSR_PERFCNTR(15):
        old_v = *loongarch_perf_csr(env, csr_index);
        break;
    case LOONGARCH_CSR_DMW(0):
        old_v = env->CSR_DMW[0];
        break;
    case LOONGARCH_CSR_DMW(1):
        old_v = env->CSR_DMW[1];
        break;
    case LOONGARCH_CSR_DMW(2):
        old_v = env->CSR_DMW[2];
        break;
    case LOONGARCH_CSR_DMW(3):
        old_v = env->CSR_DMW[3];
        break;
    case LOONGARCH_CSR_DBG:
        old_v = env->CSR_DBG;
        break;
    case LOONGARCH_CSR_DERA:
        old_v = env->CSR_DERA;
        break;
    case LOONGARCH_CSR_DSAVE:
        old_v = env->CSR_DSAVE;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "Undefined LoongArch CSR %#x\n", csr_index);
    }
    return old_v;
}

bool trans_csrrd(CPULoongArchState* env, arg_csrrd* restrict a) {
    loongarch_check_privilege(env, 0);
    WRITE_RD(helper_read_csr(env, a->csr));
    switch (a->csr) {
    case LOONGARCH_CSR_TID:
        qemu_log_mask(CPU_LOG_TIMER, "%s pc:%lx CSR_TID:%lx\n", __func__, env->pc, env->CSR_TID);
        break;
    case LOONGARCH_CSR_TCFG:
        qemu_log_mask(CPU_LOG_TIMER, "%s pc:%lx CSR_TCFG:%lx\n", __func__, env->pc,
                      env->CSR_TCFG);
        break;
    case LOONGARCH_CSR_TVAL:
        qemu_log_mask(CPU_LOG_TIMER, "%s pc:%lx CSR_TVAL:%lx\n", __func__, env->pc,
                      RD);
        break;
    case LOONGARCH_CSR_CNTC:
        qemu_log_mask(CPU_LOG_TIMER, "%s pc:%lx CSR_CNTC:%lx\n", __func__, env->pc,
                      env->CSR_CNTC);
        break;
    case LOONGARCH_CSR_TICLR:
        qemu_log_mask(CPU_LOG_TIMER, "%s pc:%lx CSR_TICLR:%lx\n", __func__, env->pc,
                      env->CSR_TICLR);
        break;
    default:
        break;
    }
    return true;
}

#define LOONGARCH_CSR_CRMD_WMASK 0x3ff
#define LOONGARCH_CSR_PRMD_WMASK 0xf
#define LOONGARCH_CSR_EUEN_WMASK 0xf
#define LOONGARCH_CSR_ECFG_WMASK (R_CSR_ECFG_LIE_MASK | R_CSR_ECFG_VS_MASK)
#define LOONGARCH_CSR_ESTAT_WMASK 0x3
#define LOONGARCH_CSR_EENTRY_WMASK ((~0ULL) - 0xfff)
#define LOONGARCH_CSR_RVACFG_WMASK R_CSR_RVACFG_RBITS_MASK
#define LOONGARCH_CSR_TLBIDX_WMASK \
    (R_CSR_TLBIDX_INDEX_MASK | R_CSR_TLBIDX_PS_MASK | R_CSR_TLBIDX_NE_MASK)
#define LOONGARCH_CSR_TLBEHI_64_WMASK R_CSR_TLBEHI_64_VPPN_MASK
#define LOONGARCH_CSR_TLBELO_64_WMASK                                   \
    (R_TLBENTRY_V_MASK | R_TLBENTRY_D_MASK | R_TLBENTRY_PLV_MASK |      \
     R_TLBENTRY_MAT_MASK | R_TLBENTRY_G_MASK | R_TLBENTRY_64_PPN_MASK | \
     R_TLBENTRY_64_NR_MASK | R_TLBENTRY_64_NX_MASK | R_TLBENTRY_64_RPLV_MASK)
#define LOONGARCH_CSR_ASID_WMASK R_CSR_ASID_ASID_MASK
#define LOONGARCH_CSR_PGDL_WMASK ((~0ULL) - 0xfff)
#define LOONGARCH_CSR_PGDH_WMASK ((~0ULL) - 0xfff)
#define LOONGARCH_CSR_PWCL_WMASK 0xffffffff
#define LOONGARCH_CSR_PWCH_WMASK 0x1ffffff
#define LOONGARCH_CSR_STLBPS_WMASK R_CSR_STLBPS_PS_MASK
#define LOONGARCH_CSR_TLBRENTRY_64_WMASK R_TLBENTRY_64_PPN_MASK
#define LOONGARCH_CSR_TLBRERA_WMASK (R_CSR_TLBRERA_ISTLBR_MASK | R_CSR_TLBRERA_PC_MASK)
#define LOONGARCH_CSR_TLBRELO_64_WMASK LOONGARCH_CSR_TLBELO_64_WMASK
#define LOONGARCH_CSR_TLBREHI_64_WMASK (R_CSR_TLBREHI_64_VPPN_MASK | R_CSR_TLBREHI_PS_MASK)
#define LOONGARCH_CSR_TLBRPRMD_WMASK \
    (R_CSR_TLBRPRMD_PPLV_MASK | R_CSR_TLBRPRMD_PIE_MASK | R_CSR_TLBRPRMD_PWE_MASK)
#define LOONGARCH_CSR_DMW_64_WMASK                                     \
    (R_CSR_DMW_PLV0_MASK | R_CSR_DMW_PLV1_MASK | R_CSR_DMW_PLV2_MASK | \
     R_CSR_DMW_PLV3_MASK | R_CSR_DMW_MAT_MASK | R_CSR_DMW_64_VSEG_MASK)
#define LOONGARCH_CSR_TID_WMASK 0xffffffff

uint64_t mask_write(uint64_t old, uint64_t new, uint64_t mask) {
    return (old & ~mask) | (new & mask);
}

uint64_t helper_write_csr(CPULoongArchState* env, int csr_index, uint64_t new_v, uint64_t mask) {
    uint64_t old_v = 0;
    if (FIELD_EX32(env->cpucfg[1], CPUCFG1, MSG_INT) && csr_index >= LOONGARCH_CSR_MSGIS(0) &&
        csr_index <= LOONGARCH_CSR_MSGIS(3)) {
        uint64_t* pending = &env->CSR_MSGIS[csr_index - LOONGARCH_CSR_MSGIS(0)];
        old_v = *pending;
        *pending = mask_write(old_v, new_v, mask);
        bool any = env->CSR_MSGIS[0] | env->CSR_MSGIS[1] | env->CSR_MSGIS[2] | env->CSR_MSGIS[3];
        env->CSR_ESTAT = FIELD_DP64(env->CSR_ESTAT, CSR_ESTAT, MSGINT, any);
        return old_v;
    }
    switch (csr_index) {
    case LOONGARCH_CSR_MISC:
    case LOONGARCH_CSR_BADI:
    case LOONGARCH_CSR_PGD:
    case LOONGARCH_CSR_CPUID:
    case LOONGARCH_CSR_PRCFG1:
    case LOONGARCH_CSR_PRCFG2:
    case LOONGARCH_CSR_PRCFG3:
    case LOONGARCH_CSR_TVAL:
        do_raise_exception(env, EXCCODE_INE, 0);
    case LOONGARCH_CSR_CRMD:
        old_v = env->CSR_CRMD;
        env->CSR_CRMD = mask_write(env->CSR_CRMD, new_v, mask & LOONGARCH_CSR_CRMD_WMASK);
        break;
    case LOONGARCH_CSR_PRMD:
        old_v = env->CSR_PRMD;
        env->CSR_PRMD = mask_write(env->CSR_PRMD, new_v, mask & LOONGARCH_CSR_PRMD_WMASK);
        break;
    case LOONGARCH_CSR_EUEN:
        old_v = env->CSR_EUEN;
        env->CSR_EUEN = mask_write(env->CSR_EUEN, new_v, mask & LOONGARCH_CSR_EUEN_WMASK);
        break;
    case LOONGARCH_CSR_ECFG:
        old_v = env->CSR_ECFG;
        env->CSR_ECFG = mask_write(env->CSR_ECFG, new_v, mask & LOONGARCH_CSR_ECFG_WMASK);
        break;
    case LOONGARCH_CSR_ESTAT:
        old_v = env->CSR_ESTAT;
        env->CSR_ESTAT = mask_write(env->CSR_ESTAT, new_v, mask & LOONGARCH_CSR_ESTAT_WMASK);
        break;
    case LOONGARCH_CSR_ERA:
        old_v = env->CSR_ERA;
        env->CSR_ERA = mask_write(env->CSR_ERA, new_v, mask);
        break;
    case LOONGARCH_CSR_BADV:
        old_v = env->CSR_BADV;
        env->CSR_BADV = mask_write(env->CSR_BADV, new_v, mask);
        break;
    case LOONGARCH_CSR_EENTRY:
        old_v = env->CSR_EENTRY;
        env->CSR_EENTRY = mask_write(env->CSR_EENTRY, new_v, mask & LOONGARCH_CSR_EENTRY_WMASK);
        break;
    case LOONGARCH_CSR_TLBIDX:
        old_v = sextract64(env->CSR_TLBIDX, 0, 32);
        env->CSR_TLBIDX = mask_write(env->CSR_TLBIDX, new_v, mask & LOONGARCH_CSR_TLBIDX_WMASK);
        break;
    case LOONGARCH_CSR_TLBEHI:
        old_v = sextract64(env->CSR_TLBEHI, 0, FIELD_EX64(env->cpucfg[1], CPUCFG1, VALEN) + 1);
        env->CSR_TLBEHI =
            mask_write(env->CSR_TLBEHI, new_v, mask & LOONGARCH_CSR_TLBEHI_64_WMASK);
        break;
    case LOONGARCH_CSR_TLBELO0:
        old_v = env->CSR_TLBELO0;
        env->CSR_TLBELO0 =
            mask_write(env->CSR_TLBELO0, new_v, mask & LOONGARCH_CSR_TLBELO_64_WMASK);
        break;
    case LOONGARCH_CSR_TLBELO1:
        old_v = env->CSR_TLBELO1;
        env->CSR_TLBELO1 =
            mask_write(env->CSR_TLBELO1, new_v, mask & LOONGARCH_CSR_TLBELO_64_WMASK);
        break;
    case LOONGARCH_CSR_ASID:
        old_v = env->CSR_ASID;
        env->CSR_ASID = mask_write(env->CSR_ASID, new_v, mask & LOONGARCH_CSR_ASID_WMASK);
        interp_tlb_flush(env_cpu(env));
        break;
    case LOONGARCH_CSR_PGDL:
        old_v = env->CSR_PGDL;
        env->CSR_PGDL = mask_write(env->CSR_PGDL, new_v, mask & LOONGARCH_CSR_PGDL_WMASK);
        break;
    case LOONGARCH_CSR_PGDH:
        old_v = env->CSR_PGDH;
        env->CSR_PGDH = mask_write(env->CSR_PGDH, new_v, mask & LOONGARCH_CSR_PGDH_WMASK);
        break;
    case LOONGARCH_CSR_PWCL: {
        old_v = sextract64(env->CSR_PWCL, 0, 32);
        uint64_t value = mask_write(env->CSR_PWCL, new_v, mask & LOONGARCH_CSR_PWCL_WMASK);
        unsigned ptbase = FIELD_EX64(value, CSR_PWCL, PTBASE);
        unsigned width = FIELD_EX64(value, CSR_PWCL, PTEWIDTH);

        if (width) {
            qemu_log_mask(LOG_GUEST_ERROR, "Attempted to set a %u-bit PTE width\n", 64U << width);
        }
        if (!check_ps(env, ptbase)) {
            qemu_log_mask(LOG_GUEST_ERROR, "Attempted to set PTBASE to %u\n", ptbase);
        }
        env->CSR_PWCL = FIELD_DP64(value, CSR_PWCL, PTEWIDTH, 0);
        break;
    }
    case LOONGARCH_CSR_PWCH:
        old_v = env->CSR_PWCH;
        env->CSR_PWCH = mask_write(env->CSR_PWCH, new_v, mask & LOONGARCH_CSR_PWCH_WMASK);
        break;
    case LOONGARCH_CSR_STLBPS: {
        old_v = env->CSR_STLBPS;
        uint64_t value = mask_write(env->CSR_STLBPS, new_v, mask & LOONGARCH_CSR_STLBPS_WMASK);
        unsigned ps = FIELD_EX64(value, CSR_STLBPS, PS);

        if (!check_ps(env, ps)) {
            qemu_log_mask(LOG_GUEST_ERROR, "Attempted to set STLBPS to %u\n", ps);
            break;
        }
        env->CSR_STLBPS = value;
        interp_tlb_flush(env_cpu(env));
        break;
    }
    case LOONGARCH_CSR_RVACFG:
        old_v = env->CSR_RVACFG;
        env->CSR_RVACFG = mask_write(env->CSR_RVACFG, new_v, mask & LOONGARCH_CSR_RVACFG_WMASK);
        break;
    case LOONGARCH_CSR_SAVE(0)... LOONGARCH_CSR_SAVE(15): {
        uint64_t* reg = &env->CSR_SAVE[csr_index - LOONGARCH_CSR_SAVE(0)];

        old_v = *reg;
        *reg = mask_write(old_v, new_v, mask);
        break;
    }
    case LOONGARCH_CSR_TID:
        old_v = sextract64(env->CSR_TID, 0, 32);
        env->CSR_TID = mask_write(env->CSR_TID, new_v, mask & LOONGARCH_CSR_TID_WMASK);
        break;
    case LOONGARCH_CSR_TCFG: {
        CPUState* cpu = env_cpu(env);
        bool run_timer = loongarch_machine_mode(env) != MACHINE_MODE_DIFF;
        uint64_t now = 0;
        if (run_timer) {
            now = interp_clock_read(cpu);
            loongarch_timer_update(env, now);
        }
        old_v = env->CSR_TCFG;
        env->CSR_TCFG = mask_write(env->CSR_TCFG, new_v, mask);
        if (run_timer) {
            env->timer_expire = (env->CSR_TCFG & CONSTANT_TIMER_ENABLE)
                                    ? exec_icount_after(now, env->CSR_TCFG & CONSTANT_TIMER_TICK_MASK)
                                    : UINT64_MAX;
            interp_timer_changed(cpu);
        }
        break;
    }
    case LOONGARCH_CSR_CNTC:
        old_v = env->CSR_CNTC;
        env->CSR_CNTC = mask_write(env->CSR_CNTC, new_v, mask);
        break;
    case LOONGARCH_CSR_TICLR:
        old_v = 0;
        if (new_v & mask & 1) {
            if (loongarch_machine_mode(env) != MACHINE_MODE_DIFF) {
                loongarch_timer_update(env, interp_clock_read(env_cpu(env)));
            }
            loongarch_cpu_set_irq(env_cpu(env), IRQ_TIMER, 0);
        }
        break;
    case LOONGARCH_CSR_LLBCTL:
        old_v = env->CSR_LLBCTL;
        if (new_v & mask & R_CSR_LLBCTL_WCLLB_MASK) {
            env->CSR_LLBCTL = FIELD_DP64(env->CSR_LLBCTL, CSR_LLBCTL, ROLLB, 0);
        }
        if (mask & R_CSR_LLBCTL_KLO_MASK) {
            env->CSR_LLBCTL =
                FIELD_DP64(env->CSR_LLBCTL, CSR_LLBCTL, KLO,
                           (new_v & R_CSR_LLBCTL_KLO_MASK) >> R_CSR_LLBCTL_KLO_SHIFT);
        }
        break;
    case LOONGARCH_CSR_IMPCTL1:
        old_v = env->CSR_IMPCTL1;
        env->CSR_IMPCTL1 = mask_write(env->CSR_IMPCTL1, new_v, mask);
        break;
    case LOONGARCH_CSR_IMPCTL2:
        old_v = env->CSR_IMPCTL2;
        env->CSR_IMPCTL2 = mask_write(env->CSR_IMPCTL2, new_v, mask);
        break;
    case LOONGARCH_CSR_TLBRENTRY:
        old_v = env->CSR_TLBRENTRY;
        env->CSR_TLBRENTRY =
            mask_write(env->CSR_TLBRENTRY, new_v, mask & LOONGARCH_CSR_TLBRENTRY_64_WMASK);
        break;
    case LOONGARCH_CSR_TLBRBADV:
        old_v = env->CSR_TLBRBADV;
        env->CSR_TLBRBADV = mask_write(env->CSR_TLBRBADV, new_v, mask);
        break;
    case LOONGARCH_CSR_TLBRERA:
        old_v = env->CSR_TLBRERA;
        env->CSR_TLBRERA =
            mask_write(env->CSR_TLBRERA, new_v, mask & LOONGARCH_CSR_TLBRERA_WMASK);
        break;
    case LOONGARCH_CSR_TLBRSAVE:
        old_v = env->CSR_TLBRSAVE;
        env->CSR_TLBRSAVE = mask_write(env->CSR_TLBRSAVE, new_v, mask);
        break;
    case LOONGARCH_CSR_TLBRELO0:
        old_v = env->CSR_TLBRELO0;
        env->CSR_TLBRELO0 =
            mask_write(env->CSR_TLBRELO0, new_v, mask & LOONGARCH_CSR_TLBRELO_64_WMASK);
        break;
    case LOONGARCH_CSR_TLBRELO1:
        old_v = env->CSR_TLBRELO1;
        env->CSR_TLBRELO1 =
            mask_write(env->CSR_TLBRELO1, new_v, mask & LOONGARCH_CSR_TLBRELO_64_WMASK);
        break;
    case LOONGARCH_CSR_TLBREHI:
        old_v = sextract64(env->CSR_TLBREHI, 0, FIELD_EX64(env->cpucfg[1], CPUCFG1, VALEN) + 1);
        env->CSR_TLBREHI =
            mask_write(env->CSR_TLBREHI, new_v, mask & LOONGARCH_CSR_TLBREHI_64_WMASK);
        break;
    case LOONGARCH_CSR_TLBRPRMD:
        old_v = env->CSR_TLBRPRMD;
        env->CSR_TLBRPRMD =
            mask_write(env->CSR_TLBRPRMD, new_v, mask & LOONGARCH_CSR_TLBRPRMD_WMASK);
        break;
    case LOONGARCH_CSR_MERRCTL:
        old_v = env->CSR_MERRCTL;
        env->CSR_MERRCTL = mask_write(env->CSR_MERRCTL, new_v, mask);
        break;
    case LOONGARCH_CSR_MERRINFO1:
        old_v = env->CSR_MERRINFO1;
        env->CSR_MERRINFO1 = mask_write(env->CSR_MERRINFO1, new_v, mask);
        break;
    case LOONGARCH_CSR_MERRINFO2:
        old_v = env->CSR_MERRINFO2;
        env->CSR_MERRINFO2 = mask_write(env->CSR_MERRINFO2, new_v, mask);
        break;
    case LOONGARCH_CSR_MERRENTRY:
        old_v = env->CSR_MERRENTRY;
        env->CSR_MERRENTRY = mask_write(env->CSR_MERRENTRY, new_v, mask);
        break;
    case LOONGARCH_CSR_MERRERA:
        old_v = env->CSR_MERRERA;
        env->CSR_MERRERA = mask_write(env->CSR_MERRERA, new_v, mask);
        break;
    case LOONGARCH_CSR_MERRSAVE:
        old_v = env->CSR_MERRSAVE;
        env->CSR_MERRSAVE = mask_write(env->CSR_MERRSAVE, new_v, mask);
        break;
    case LOONGARCH_CSR_CTAG:
        old_v = env->CSR_CTAG;
        env->CSR_CTAG = mask_write(env->CSR_CTAG, new_v, mask);
        break;
    case LOONGARCH_CSR_PERFCTRL(0)... LOONGARCH_CSR_PERFCNTR(15): {
        uint64_t* reg = loongarch_perf_csr(env, csr_index);

        old_v = *reg;
        *reg = mask_write(old_v, new_v, mask);
        break;
    }
    case LOONGARCH_CSR_DMW(0)... LOONGARCH_CSR_DMW(3): {
        uint64_t* dmw = &env->CSR_DMW[csr_index - LOONGARCH_CSR_DMW(0)];
        old_v = *dmw;
        *dmw = mask_write(old_v, new_v, mask & LOONGARCH_CSR_DMW_64_WMASK);
        interp_tlb_flush(env_cpu(env));
        break;
    }
    case LOONGARCH_CSR_DBG:
        old_v = env->CSR_DBG;
        env->CSR_DBG = mask_write(old_v, new_v, mask);
        break;
    case LOONGARCH_CSR_DERA:
        old_v = env->CSR_DERA;
        env->CSR_DERA = mask_write(env->CSR_DERA, new_v, mask);
        break;
    case LOONGARCH_CSR_DSAVE:
        old_v = env->CSR_DSAVE;
        env->CSR_DSAVE = mask_write(env->CSR_DSAVE, new_v, mask);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "Undefined LoongArch CSR %#x\n", csr_index);
    }
    switch (csr_index) {
    case LOONGARCH_CSR_TID:
        qemu_log_mask(CPU_LOG_TIMER,
                      "%s pc:%lx CSR_TID:   %016lx old:%016lx new:%016lx mask:%016lx\n", __func__,
                      env->pc, env->CSR_TID, old_v, new_v, mask);
        break;
    case LOONGARCH_CSR_TCFG:
        qemu_log_mask(CPU_LOG_TIMER,
                      "%s pc:%lx CSR_TCFG:  %016lx old:%016lx new:%016lx mask:%016lx\n", __func__,
                      env->pc, env->CSR_TCFG, old_v, new_v, mask);
        break;
    case LOONGARCH_CSR_TVAL:
        qemu_log_mask(CPU_LOG_TIMER, "%s pc:%lx CSR_TVAL: %016lx\n",
                      __func__, env->pc, old_v);
        break;
    case LOONGARCH_CSR_CNTC:
        qemu_log_mask(CPU_LOG_TIMER,
                      "%s pc:%lx CSR_CNTC:  %016lx old:%016lx new:%016lx mask:%016lx\n", __func__,
                      env->pc, env->CSR_CNTC, old_v, new_v, mask);
        break;
    case LOONGARCH_CSR_TICLR:
        qemu_log_mask(CPU_LOG_TIMER,
                      "%s pc:%lx CSR_TICLR: %016lx old:%016lx new:%016lx mask:%016lx\n", __func__,
                      env->pc, env->CSR_TICLR, old_v, new_v, mask);
        break;
    default:
        break;
    }
    return old_v;
}

bool trans_csrwr(CPULoongArchState* env, arg_csrwr* restrict a) {
    loongarch_check_privilege(env, 0);
    WRITE_RD(helper_write_csr(env, a->csr, RD, -1));
    return true;
}
bool trans_csrxchg(CPULoongArchState* env, arg_csrxchg* restrict a) {
    loongarch_check_privilege(env, 0);
    WRITE_RD(helper_write_csr(env, a->csr, RD, RJ));
    return true;
}
/* External interrupt registers are present only on the PCI-capable board. */
static LoongArchPCH* cpu_pch(CPULoongArchState* env) {
    MachineState* machine = env_cpu(env)->runtime.machine;
    return machine ? machine->board : NULL;
}

static uint64_t iocsr_read(CPULoongArchState* env, uint64_t address, unsigned size) {
    LoongArchPCH* pch = cpu_pch(env);
    uint64_t value = 0;
    switch (address & ~UINT64_C(7)) {
    case 0x00:
        value = 0x11;
        break; /* IOCSR version */
    case 0x08:
        value = pch ? (1u << IOCSRF_EXTIOI) | (1u << IOCSRF_MSI) : 0;
        break;
    case 0x10:
        value = UINT64_C(0x6e6f73676e6f6f4c);
        break; /* Loongson */
    case 0x20:
        value = env->cpu_id;
        break;
    default:
        return loongarch_pch_iocsr_read(pch, address, size);
    }
    return extract64(value >> ((address & 7) * 8), 0, size * 8);
}

#define IOCSR_ACCESS(suffix, size)                                   \
    bool trans_iocsrrd_##suffix(CPULoongArchState* env, arg_rr* a) { \
        loongarch_check_privilege(env, 0);                           \
        WRITE_RD(iocsr_read(env, RJ, size));                         \
        return true;                                                 \
    }                                                                \
    bool trans_iocsrwr_##suffix(CPULoongArchState* env, arg_rr* a) { \
        loongarch_check_privilege(env, 0);                           \
        loongarch_pch_iocsr_write(cpu_pch(env), RJ, RD, size);       \
        return true;                                                 \
    }
IOCSR_ACCESS(b, 1)
IOCSR_ACCESS(h, 2)
IOCSR_ACCESS(w, 4)
IOCSR_ACCESS(d, 8)
#undef IOCSR_ACCESS
bool trans_tlbsrch(CPULoongArchState* env, arg_tlbsrch* restrict a) {
    loongarch_check_privilege(env, 0);
    helper_tlbsrch(env);
    return true;
}
bool trans_tlbrd(CPULoongArchState* env, arg_tlbrd* restrict a) {
    loongarch_check_privilege(env, 0);
    helper_tlbrd(env);
    return true;
}
bool trans_tlbwr(CPULoongArchState* env, arg_tlbwr* restrict a) {
    loongarch_check_privilege(env, 0);
    helper_tlbwr(env);
    return true;
}
bool trans_tlbfill(CPULoongArchState* env, arg_tlbfill* restrict a) {
    loongarch_check_privilege(env, 0);
    helper_tlbfill(env);
    return true;
}
bool trans_tlbclr(CPULoongArchState* env, arg_tlbclr* restrict a) {
    loongarch_check_privilege(env, 0);
    helper_tlbclr(env);
    return true;
}
bool trans_tlbflush(CPULoongArchState* env, arg_tlbflush* restrict a) {
    loongarch_check_privilege(env, 0);
    helper_tlbflush(env);
    return true;
}
bool trans_invtlb(CPULoongArchState* env, arg_invtlb* restrict a) {
    loongarch_check_privilege(env, 0);
    switch (a->imm) {
    case 0:
    case 1:
        helper_invtlb_all(env);
        break;
    case 2:
    case 3:
        helper_invtlb_all_g(env, a->imm == 2);
        break;
    case 4:
        helper_invtlb_all_asid(env, RJ);
        break;
    case 5:
        helper_invtlb_page_asid(env, RJ, RK);
        break;
    case 6:
        helper_invtlb_page_asid_or_g(env, RJ, RK);
        break;
    default:
        do_raise_exception(env, EXCCODE_INE, 0);
    }
    return true;
}
bool trans_cacop(CPULoongArchState* env, arg_cacop* restrict a) {
    loongarch_check_privilege(env, 0);
    return true;
}

static _Noreturn void loongarch_pte_fault(CPULoongArchState* env, hwaddr address) {
    if (machine_is_core(env_cpu(env)->runtime.machine)) {
        interp_core_access_fault(env_cpu(env), AEMU_CORE_ADDRESS_PHYSICAL, address);
    }
    env->CSR_BADV = address;
    do_raise_exception(env, EXCCODE_ADEM, 0);
}

bool trans_lddir(CPULoongArchState* env, arg_lddir* restrict a) {
    loongarch_check_privilege(env, 0);
    uint64_t entry = RJ;
    hwaddr address;
    if (!loongarch_lddir(env, &entry, a->imm, false, &address)) {
        loongarch_pte_fault(env, address);
    }
    WRITE_RD(entry);
    return true;
}
bool trans_ldpte(CPULoongArchState* env, arg_ldpte* restrict a) {
    loongarch_check_privilege(env, 0);
    hwaddr address;
    if (loongarch_ldpte(env, RJ, a->imm, &address) == TLBRET_PTW_FAULT) {
        loongarch_pte_fault(env, address);
    }
    return true;
}
bool trans_ertn(InterpInsnContext* ctx, arg_ertn* restrict a) {
    DisasContext* env = ctx->env;
    loongarch_check_privilege(env, 0);
    ctx->next_pc = helper_ertn(env);
    return true;
}
bool trans_idle(CPULoongArchState* env, arg_idle* restrict a) {
    loongarch_check_privilege(env, 0);
    MachineMode mode = loongarch_machine_mode(env);
    if (mode == MACHINE_MODE_SYSTEM || mode == MACHINE_MODE_CORE) {
        env_cpu(env)->runtime.halted = 1;
    }
    return true;
}
bool trans_dbcl(CPULoongArchState* env, arg_dbcl* restrict a) {
    loongarch_check_privilege(env, 0);
    do_raise_exception(env, EXCCODE_DBP, 0);
}
#endif
