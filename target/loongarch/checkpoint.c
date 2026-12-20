#include "qemu/osdep.h"
#include "migration/checkpoint.h"
#include "exec/interp-runtime.h"
#include "internals.h"

int checkpoint_cpu_config(CPUState* cpu, FILE* stream, bool save, bool check_cpu) {
    CPUArchState* env = cpu_env(cpu);
    CKPT_FIELD(env->hardware_ptw);
    for (unsigned i = 0; i < ARRAY_SIZE(env->cpucfg); i++) {
        CKPT_CONFIG_MASK(env->cpucfg[i], loongarch_cpucfg_mask(i));
    }
    if (!interp_cpu_config_valid(cpu)) {
        return -EINVAL;
    }
    return 0;
}

int checkpoint_cpu_state(CPUState* cpu, FILE* stream, bool save) {
    CPULoongArchState* env = cpu_env(cpu);
    CKPT_FIELD(env->pc);
    CKPT_ARRAY(env->gpr);
    CKPT_ARRAY(env->cf);
    for (size_t i = 0; i < ARRAY_SIZE(env->fpr); i++) {
        CKPT_ARRAY(env->fpr[i].vreg.UD);
    }
    CKPT_FIELD(env->fcsr0);
    CKPT_FIELD(env->lladdr);
    CKPT_FIELD(env->llsize);
    CKPT_FIELD(env->llval);
    CKPT_FIELD(env->llval_hi);

    uint32_t flags = eflags2int(env->x86_flags);
    CKPT_FIELD(flags);
    CKPT_FIELD(env->x86_top);
    CKPT_ARRAY(env->scr);

    CKPT_FIELD(env->CSR_CRMD);
    CKPT_FIELD(env->CSR_PRMD);
    CKPT_FIELD(env->CSR_EUEN);
    CKPT_FIELD(env->CSR_MISC);
    CKPT_FIELD(env->CSR_ECFG);
    CKPT_FIELD(env->CSR_ESTAT);
    CKPT_FIELD(env->CSR_ERA);
    CKPT_FIELD(env->CSR_BADV);
    CKPT_FIELD(env->CSR_BADI);
    CKPT_FIELD(env->CSR_EENTRY);
    CKPT_FIELD(env->CSR_TLBIDX);
    CKPT_FIELD(env->CSR_TLBEHI);
    CKPT_FIELD(env->CSR_TLBELO0);
    CKPT_FIELD(env->CSR_TLBELO1);
    CKPT_FIELD(env->CSR_ASID);
    CKPT_FIELD(env->CSR_PGDL);
    CKPT_FIELD(env->CSR_PGDH);
    CKPT_FIELD(env->CSR_PWCL);
    CKPT_FIELD(env->CSR_PWCH);
    CKPT_FIELD(env->CSR_STLBPS);
    CKPT_FIELD(env->CSR_RVACFG);
    CKPT_FIELD(env->CSR_CPUID);
    CKPT_FIELD(env->CSR_PRCFG1);
    CKPT_FIELD(env->CSR_PRCFG2);
    CKPT_FIELD(env->CSR_PRCFG3);
    CKPT_FIELD(env->CSR_TID);
    CKPT_FIELD(env->CSR_TCFG);
    CKPT_FIELD(env->CSR_CNTC);
    CKPT_FIELD(env->CSR_LLBCTL);
    CKPT_FIELD(env->CSR_IMPCTL1);
    CKPT_FIELD(env->CSR_IMPCTL2);
    CKPT_FIELD(env->CSR_TLBRENTRY);
    CKPT_FIELD(env->CSR_TLBRBADV);
    CKPT_FIELD(env->CSR_TLBRERA);
    CKPT_FIELD(env->CSR_TLBRSAVE);
    CKPT_FIELD(env->CSR_TLBRELO0);
    CKPT_FIELD(env->CSR_TLBRELO1);
    CKPT_FIELD(env->CSR_TLBREHI);
    CKPT_FIELD(env->CSR_TLBRPRMD);
    CKPT_FIELD(env->CSR_MERRCTL);
    CKPT_FIELD(env->CSR_MERRINFO1);
    CKPT_FIELD(env->CSR_MERRINFO2);
    CKPT_FIELD(env->CSR_MERRENTRY);
    CKPT_FIELD(env->CSR_MERRERA);
    CKPT_FIELD(env->CSR_MERRSAVE);
    CKPT_FIELD(env->CSR_CTAG);
    CKPT_FIELD(env->CSR_DBG);
    CKPT_FIELD(env->CSR_DERA);
    CKPT_FIELD(env->CSR_DSAVE);
    CKPT_ARRAY(env->CSR_MSGIS);
    CKPT_ARRAY(env->CSR_SAVE);
    CKPT_ARRAY(env->CSR_DMW);

    /* A reference machine may restore with an instruction-driven clock. */
    uint64_t timer_remaining = save ? loongarch_timer_remaining(env) : 0;
    bool timer_armed = env->timer_expire != UINT64_MAX;
    CKPT_FIELD(timer_remaining);
    CKPT_FIELD(timer_armed);
    CKPT_ARRAY(env->CSR_PERFCTRL);
    CKPT_ARRAY(env->CSR_PERFCNTR);
    if (!save) {
        restore_fp_status(env);
        env->x86_flags = int2eflags(flags);
        env->CSR_TVAL = timer_remaining;
        env->timer_expire = timer_armed && cpu->runtime.machine->mode != MACHINE_MODE_DIFF
                                ? exec_icount_after(interp_clock_read(cpu), timer_remaining)
                                : UINT64_MAX;
        env->CSR_TICLR = 0;
    }
    return 0;
}
