#include "qemu/osdep.h"
#include "exec/interp-runtime.h"
#include "fpu/softfloat.h"
#include "migration/checkpoint.h"

int checkpoint_cpu_config(CPUState* cpu, FILE* stream, bool save, bool check_cpu) {
    CPUArchState* env = cpu_env(cpu);
    CKPT_FIXED(env->misa_mxl);
    CKPT_FIXED(env->misa_ext_mask);
    RISCVCPUConfig* cfg = &RISCV_CPU(cpu)->cfg;
    CKPT_FIXED(cfg->scalar_model);
    CKPT_FIXED(cfg->rva23u64);
    /* Restore the live misa CSR. The hypervisor switch is a CPU option. */
    bool hypervisor = !!(env->misa_ext & RVH);
    CKPT_FIELD(env->misa_ext);
    if (check_cpu && hypervisor != !!(env->misa_ext & RVH)) {
        return -EXDEV;
    }
#define FIXED(name, enabled, bit)
#define OPTION(name, enabled, bit) CKPT_CONFIG(cfg->ext_##name);
#include "isa-features.inc"
#undef OPTION
#undef FIXED
    CKPT_CONFIG(cfg->vlenb);
    CKPT_CONFIG(cfg->rvv_ta_all_1s);
    CKPT_CONFIG(cfg->rvv_ma_all_1s);
    CKPT_CONFIG(cfg->rvv_vl_half_avl);
    CKPT_CONFIG(cfg->rvv_vsetvl_x0_vill);
    /* Some fixed capabilities, including Zkt, depend on options or on
     * the clock source. Evaluate them after loading the configuration. */
    uint32_t misa = env->misa_ext;
#define FIXED(name, enabled, bit) CKPT_FIXED(!!(enabled));
#define OPTION(name, enabled, bit)
#include "isa-features.inc"
#undef OPTION
#undef FIXED
    if (!interp_cpu_config_valid(cpu)) {
        return -EINVAL;
    }
    return 0;
}

int checkpoint_cpu_state(CPUState* cpu, FILE* stream, bool save) {
    CPURISCVState* env = cpu_env(cpu);
    CKPT_ARRAY(env->gpr);
    CKPT_ARRAY(env->gprh);
    CKPT_ARRAY(env->fpr);
    CKPT_ARRAY(env->vreg);
    CKPT_FIELD(env->pc);
    CKPT_FIELD(env->load_res);
    CKPT_FIELD(env->load_size);
    CKPT_FIELD(env->load_val);
    CKPT_FIELD(env->frm);
    uint16_t fp_flags = get_float_exception_flags(&env->fp_status);
    CKPT_FIELD(fp_flags);
    if (!save) {
        set_float_exception_flags(fp_flags, &env->fp_status);
    }
    CKPT_FIELD(env->vxrm);
    CKPT_FIELD(env->vxsat);
    CKPT_FIELD(env->vl);
    CKPT_FIELD(env->vstart);
    CKPT_FIELD(env->vtype);
    CKPT_FIELD(env->vill);
    CKPT_FIELD(env->badaddr);
    CKPT_FIELD(env->bins);
    CKPT_FIELD(env->guest_phys_fault_addr);
    CKPT_FIELD(env->jvt);
    CKPT_FIELD(env->elp);
    CKPT_FIELD(env->ssp);
    CKPT_FIELD(env->excp_uw2);
    CKPT_FIELD(env->sw_check_code);
    CKPT_FIELD(env->priv);
    CKPT_FIELD(env->menvcfg);
    CKPT_FIELD(env->senvcfg);
    CKPT_FIELD(env->virt_enabled);
    CKPT_FIELD(env->geilen);
    CKPT_FIELD(env->resetvec);
    CKPT_FIELD(env->mhartid);
    CKPT_FIELD(env->mstatus);
    CKPT_FIELD(env->mip);
    CKPT_FIELD(env->external_seip);
    CKPT_FIELD(env->software_seip);
    CKPT_FIELD(env->miclaim);
    CKPT_FIELD(env->mie);
    CKPT_FIELD(env->mideleg);
    CKPT_FIELD(env->sie);
    CKPT_FIELD(env->vsie);
    CKPT_FIELD(env->satp);
    CKPT_FIELD(env->stval);
    CKPT_FIELD(env->medeleg);
    CKPT_FIELD(env->stvec);
    CKPT_FIELD(env->sepc);
    CKPT_FIELD(env->scause);
    CKPT_FIELD(env->mtvec);
    CKPT_FIELD(env->mepc);
    CKPT_FIELD(env->mcause);
    CKPT_FIELD(env->mtval);

    CKPT_BYTES(env->miprio);
    CKPT_BYTES(env->siprio);
    CKPT_FIELD(env->miselect);
    CKPT_FIELD(env->siselect);
    CKPT_FIELD(env->mvien);
    CKPT_FIELD(env->mvip);
    CKPT_FIELD(env->hstatus);
    CKPT_FIELD(env->hedeleg);
    CKPT_FIELD(env->hideleg);
    CKPT_FIELD(env->hcounteren);
    CKPT_FIELD(env->htval);
    CKPT_FIELD(env->htinst);
    CKPT_FIELD(env->hgatp);
    CKPT_FIELD(env->hgeie);
    CKPT_FIELD(env->hgeip);
    CKPT_FIELD(env->htimedelta);
    CKPT_FIELD(env->hvien);
    CKPT_FIELD(env->hvip);
    CKPT_FIELD(env->hvictl);
    CKPT_BYTES(env->hviprio);
    CKPT_FIELD(env->mscratchh);
    CKPT_FIELD(env->sscratchh);
    CKPT_FIELD(env->vsstatus);
    CKPT_FIELD(env->vstvec);
    CKPT_FIELD(env->vsscratch);
    CKPT_FIELD(env->vsepc);
    CKPT_FIELD(env->vscause);
    CKPT_FIELD(env->vstval);
    CKPT_FIELD(env->vsatp);
    CKPT_FIELD(env->vsiselect);
    CKPT_FIELD(env->mtval2);
    CKPT_FIELD(env->mtinst);
    CKPT_FIELD(env->stvec_hs);
    CKPT_FIELD(env->sscratch_hs);
    CKPT_FIELD(env->sepc_hs);
    CKPT_FIELD(env->scause_hs);
    CKPT_FIELD(env->stval_hs);
    CKPT_FIELD(env->satp_hs);
    CKPT_FIELD(env->mstatus_hs);
    CKPT_FIELD(env->two_stage_lookup);
    CKPT_FIELD(env->two_stage_indirect_lookup);
    CKPT_FIELD(env->scounteren);
    CKPT_FIELD(env->mcounteren);
    CKPT_FIELD(env->mcountinhibit);
    CKPT_FIELD(env->mcyclecfg);
    CKPT_FIELD(env->mcyclecfgh);
    CKPT_FIELD(env->minstretcfg);
    CKPT_FIELD(env->minstretcfgh);
    CKPT_FIELD(env->sscratch);
    CKPT_FIELD(env->mscratch);
    CKPT_FIELD(env->stimecmp);
    CKPT_FIELD(env->vstimecmp);
    CKPT_FIELD(env->mseccfg);
    CKPT_FIELD(env->trigger_cur);
    CKPT_FIELD(env->mcontext);
    CKPT_FIELD(env->last_icount);
    CKPT_FIELD(env->itrigger_enabled);
    CKPT_FIELD(env->mmte);
    CKPT_FIELD(env->mpmmask);
    CKPT_FIELD(env->mpmbase);
    CKPT_FIELD(env->spmmask);
    CKPT_FIELD(env->spmbase);
    CKPT_FIELD(env->upmmask);
    CKPT_FIELD(env->upmbase);
    CKPT_FIELD(env->henvcfg);
    CKPT_FIELD(env->cur_pmmask);
    CKPT_FIELD(env->cur_pmbase);
    CKPT_FIELD(env->vstime_irq);
    CKPT_ARRAY(env->mhpmevent_val);
    CKPT_ARRAY(env->mhpmeventh_val);
    CKPT_ARRAY(env->tdata1);
    CKPT_ARRAY(env->tdata2);
    CKPT_ARRAY(env->tdata3);
    CKPT_ARRAY(env->mstateen);
    CKPT_ARRAY(env->hstateen);
    CKPT_ARRAY(env->sstateen);

    for (size_t i = 0; i < ARRAY_SIZE(env->pmu_ctrs); i++) {
        PMUCTRState* counter = &env->pmu_ctrs[i];
        CKPT_FIELD(counter->mhpmcounter_val);
        CKPT_FIELD(counter->mhpmcounterh_val);
        CKPT_FIELD(counter->mhpmcounter_prev);
        CKPT_FIELD(counter->mhpmcounterh_prev);
        CKPT_FIELD(counter->irq_overflow_left);
    }
    for (size_t i = 0; i < ARRAY_SIZE(env->pmu_fixed_ctrs); i++) {
        PMUFixedCtrState* counter = &env->pmu_fixed_ctrs[i];
        CKPT_ARRAY(counter->counter);
        CKPT_ARRAY(counter->counter_prev);
        CKPT_ARRAY(counter->counter_virt);
        CKPT_ARRAY(counter->counter_virt_prev);
    }
    for (size_t i = 0; i < ARRAY_SIZE(env->pmp_state.pmp); i++) {
        pmp_entry_t* entry = &env->pmp_state.pmp[i];
        CKPT_FIELD(entry->addr_reg);
        CKPT_FIELD(entry->cfg_reg);
    }
    RISCVCPUConfig* cfg = &RISCV_CPU(cpu)->cfg;
    if (!save) {
        riscv_set_rva23u64(env, cfg->rva23u64);
        if (env->priv != PRV_U && env->priv != PRV_S && env->priv != PRV_M) {
            return -EINVAL;
        }
        env->xl = cpu_recompute_xl(env);
        for (unsigned i = 0; i < cfg->pmp_regions; i++) {
            pmp_update_rule_addr(env, i);
        }
        pmp_update_rule_nums(env);
    }
    return 0;
}
