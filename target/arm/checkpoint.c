#include "qemu/osdep.h"
#include "exec/interp-runtime.h"
#include "migration/checkpoint.h"

int checkpoint_cpu_config(CPUState* cpu, FILE* stream, bool save, bool check_cpu) {
    /* The common header pins the model name. Reconstruct ID registers
     * from the saved switches before checking the architectural state. */
    ARMCPUConfig* cfg = &cpu_env(cpu)->cfg;
    CKPT_FIXED(cfg->model->midr);
    CKPT_CONFIG(cfg->sve_vq);
    CKPT_CONFIG(cfg->sme_vq);
    ARMISARegisters id = cfg->isar;
    for (size_t i = 0; i < NUM_ID_IDX; i++) {
        CKPT_CONFIG(id.idregs[i]);
    }
    if (!save && !check_cpu) {
        ARMISAOptions options = a64_isa_options(&id);
        if (!a64_configure_isa(cfg, &options) ||
            memcmp(id.idregs, cfg->isar.idregs, sizeof(id.idregs))) {
            return -EXDEV;
        }
    }
    return 0;
}

int checkpoint_cpu_state(CPUState* cpu, FILE* stream, bool save) {
    CPUArchState* a = cpu_env(cpu);
    CKPT_FIELD(cpu_env(cpu)->pc);
    CKPT_ARRAY(a->x);
    for (size_t i = 0; i < ARRAY_SIZE(a->v); i++) {
        CKPT_FIELD(a->v[i][0]);
        CKPT_FIELD(a->v[i][1]);
    }

    CKPT_FIELD(a->pstate);
    CKPT_FIELD(a->sp_el0);
    CKPT_FIELD(a->sp_el1);
    CKPT_FIELD(a->sctlr);
    CKPT_FIELD(a->tcr);
    CKPT_FIELD(a->ttbr0);
    CKPT_FIELD(a->ttbr1);
    CKPT_FIELD(a->mair);
    CKPT_FIELD(a->vbar);
    CKPT_FIELD(a->elr);
    CKPT_FIELD(a->spsr);
    CKPT_FIELD(a->esr);
    CKPT_FIELD(a->far);
    CKPT_FIELD(a->tpidr_el0);
    CKPT_FIELD(a->tpidrro_el0);
    CKPT_FIELD(a->tpidr_el1);
    CKPT_FIELD(a->cpacr);
    CKPT_FIELD(a->contextidr);
    CKPT_FIELD(a->cntkctl);
    CKPT_ARRAY(a->cval);
    CKPT_ARRAY(a->ctl);
    CKPT_FIELD(a->exclusive);
    CKPT_FIELD(a->exclusive_size);
    CKPT_ARRAY(a->exclusive_data);
    CKPT_FIELD(a->fpcr);
    CKPT_FIELD(a->fpsr);
    const ARMCPUConfig* cfg = &a->cfg;
    CKPT_FIELD(a->csselr);
    if (a->csselr > 15) {
        return -EINVAL;
    }
    for (unsigned i = 0; i < A64_PAC_KEYS; i++) {
        CKPT_FIELD(a->pac_keys[i].lo);
        CKPT_FIELD(a->pac_keys[i].hi);
    }
    CKPT_FIELD(a->fpmr);
    /* EL1 may change vector lengths without changing CPU capabilities. */
    CKPT_FIELD(a->sme_vl);
    CKPT_FIELD(a->svcr);
    CKPT_FIELD(a->smcr);
    CKPT_FIELD(a->tpidr2_el0);
    CKPT_FIELD(a->sve_vl);
    CKPT_FIELD(a->zcr_el1);
    if (!interp_cpu_config_valid(cpu) || a->svcr > 3 || (!a->sme_vl && a->svcr) ||
        a->zcr_el1 > 15 ||
        (a->sve_vl && a->sve_vl != a64_select_vl(cfg->sve_vq, 16 * (a->zcr_el1 + 1))) ||
        (a->sme_vl && a->sme_vl != a64_select_vl(cfg->sme_vq, 16 * ((a->smcr & 15) + 1)))) {
        return -EINVAL;
    }
    if (a->svcr & A64_SVCR_ZA) {
        for (unsigned i = 0; i < a->sme_vl * a->sme_vl / 8; i++) {
            CKPT_FIELD(a->za[i]);
        }
        CKPT_ARRAY(a->zt0);
    }
    for (size_t r = 0; r < ARRAY_SIZE(a->v); r++) {
        for (unsigned i = 2; i < a64_vector_length(a) / 8; i++) {
            CKPT_FIELD(a->v[r][i]);
        }
    }
    if (a64_vector_length(a)) {
        for (size_t i = 0; i < ARRAY_SIZE(a->sve_p); i++) {
            CKPT_ARRAY(a->sve_p[i]);
        }
    }
    return 0;
}
