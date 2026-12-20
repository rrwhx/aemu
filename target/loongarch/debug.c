#include "qemu/osdep.h"
#include "exec/interp-runtime.h"
#include "exec/target-registers.h"
#include "internals.h"

void interp_target_dump_id(CPUState* cpu, FILE* out) {
    fprintf(out, " PRID=0x%08x PLV%u", cpu_env(cpu)->cpucfg[0],
            (unsigned)cpu_env(cpu)->CSR_CRMD & 3);
}

#ifndef CONFIG_USER_ONLY
void interp_target_dump_irq(CPUState* cpu, FILE* out) {
    fprintf(out, "CPU ESTAT=%016" PRIx64 " ECFG=%016" PRIx64 "\n",
            cpu_env(cpu)->CSR_ESTAT, cpu_env(cpu)->CSR_ECFG);
}
#endif

bool interp_target_reg(CPUState* cpu, AemuRegGroup group, unsigned index, InterpRegister* reg) {
    CPULoongArchState* env = cpu_env(cpu);
    if (group == AEMU_REG_FP) {
        return index < 32 && interp_reg_lanes(reg, "f", index, env->fpr[index].vreg.D, 8);
    }
    if (group == AEMU_REG_VECTOR) {
        if (index < 32 && (env->cpucfg[2] & R_CPUCFG2_LSX_MASK)) {
            return interp_reg_lanes(reg, "vr", index, env->fpr[index].vreg.D, 16);
        }
        return index >= 32 && index < 64 && (env->cpucfg[2] & R_CPUCFG2_LASX_MASK) &&
               interp_reg_lanes(reg, "xr", index - 32, env->fpr[index - 32].vreg.D, 32);
    }
#ifdef CONFIG_USER_ONLY
    uint64_t tval = env->CSR_TVAL;
#else
    uint64_t tval = loongarch_timer_remaining(env);
#endif
    const InterpScalar regs[] = {
#define CSR(name) {"CSR_" #name, env->CSR_##name}
        CSR(CRMD),
        CSR(PRMD),
        CSR(EUEN),
        CSR(MISC),
        CSR(ECFG),
        CSR(ESTAT),
        CSR(ERA),
        CSR(BADV),
        CSR(BADI),
        CSR(EENTRY),
        CSR(TLBIDX),
        CSR(TLBEHI),
        CSR(TLBELO0),
        CSR(TLBELO1),
        CSR(ASID),
        CSR(PGDL),
        CSR(PGDH),
        CSR(PGD),
        CSR(PWCL),
        CSR(PWCH),
        CSR(STLBPS),
        CSR(RVACFG),
        CSR(CPUID),
        CSR(PRCFG1),
        CSR(PRCFG2),
        CSR(PRCFG3),
        CSR(TID),
        CSR(TCFG),
        {"CSR_TVAL", tval},
        CSR(CNTC),
        CSR(TICLR),
        CSR(LLBCTL),
        CSR(IMPCTL1),
        CSR(IMPCTL2),
        CSR(TLBRENTRY),
        CSR(TLBRBADV),
        CSR(TLBRERA),
        CSR(TLBRSAVE),
        CSR(TLBRELO0),
        CSR(TLBRELO1),
        CSR(TLBREHI),
        CSR(TLBRPRMD),
        CSR(MERRCTL),
        CSR(MERRINFO1),
        CSR(MERRINFO2),
        CSR(MERRENTRY),
        CSR(MERRERA),
        CSR(MERRSAVE),
        {"FCSR", env->fcsr0, 4},
        CSR(CTAG),
        CSR(DMW[0]),
        CSR(DMW[1]),
        CSR(DMW[2]),
        CSR(DMW[3]),
#undef CSR
    };
    return interp_reg_scalar(reg, index, regs, ARRAY_SIZE(regs));
}

static void dump_vzoui(FILE* out, uint32_t bits) {
    for (int i = 4; i >= 0; i--) {
        fputc(bits & (1u << i) ? "IUOZV"[i] : '-', out);
    }
}

static void dump_fcsr(FILE* out, uint32_t fcsr) {
    int rm = (fcsr >> 8) & 0x3;
    static const char* rm_mode[4] = {
        "RNE",
        "RZ",
        "RP",
        "RM",
    };

    fprintf(out, "RM:%d(%s)", rm, rm_mode[rm]);
    fprintf(out, ",Enables:");
    dump_vzoui(out, fcsr);
    fprintf(out, ",Flags:");
    dump_vzoui(out, fcsr >> 16);
    fprintf(out, ",Cause:");
    dump_vzoui(out, fcsr >> 24);
    fprintf(out, "\n");
}

void interp_dump_fpu(CPUState* cpu, FILE* out) {
    CPULoongArchState* env = cpu_env(cpu);
    interp_dump_fp_bank(cpu, out, AEMU_REG_FP, "f");
    for (int i = 0; i < 8; i++) {
        fprintf(out, "fcc%d:%d ", i, env->cf[i]);
    }
    fprintf(out, "\nfcsr:%08x\n", env->fcsr0);
    dump_fcsr(out, env->fcsr0);
}

#ifndef CONFIG_USER_ONLY
void loongarch_dump_exceptions(CPUState* cpu, FILE* out) {
    fprintf(out, "tlb-refill-exceptions:%" PRIu64 "\n", cpu_env(cpu)->tlbr_count);
    static const struct {
        const char* name;
        unsigned code;
    } exceptions[] = {
#define EXC(code) {#code, EXCCODE_##code}
        EXC(PIL),
        EXC(PIS),
        EXC(PIF),
        EXC(PME),
        EXC(PNR),
        EXC(PNX),
        EXC(PPI),
        EXC(ADEF),
        EXC(ADEM),
        EXC(ALE),
        EXC(BCE),
        EXC(SYS),
        EXC(BRK),
        EXC(INE),
        EXC(IPE),
        EXC(FPD),
        EXC(SXD),
        EXC(ASXD),
        EXC(FPE),
        EXC(VFPE),
        EXC(WPEF),
        EXC(WPEM),
        EXC(BTD),
        EXC(BTE),
        EXC(DBP),
#undef EXC
    };
    for (unsigned i = 0; i < ARRAY_SIZE(exceptions); i++) {
        fprintf(out, "%-4s: %10" PRIu64 "%c", exceptions[i].name,
                cpu_env(cpu)->ecounter[exceptions[i].code],
                (i % 3 == 2 || i + 1 == ARRAY_SIZE(exceptions)) ? '\n' : ' ');
    }
}
#endif
