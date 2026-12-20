#include "qemu/osdep.h"
#include "exec/interp-runtime.h"
#include "migration/checkpoint.h"
#ifdef TARGET_X86_64
#include "interp/insns.h"
#endif

static int checkpoint_segment(X86Segment* seg, FILE* stream, bool save) {
    CKPT_FIELD(seg->selector);
    CKPT_FIELD(seg->limit);
    CKPT_FIELD(seg->base);
    CKPT_FIELD(seg->attr);
    return 0;
}

int checkpoint_cpu_config(CPUState* cpu, FILE* stream, bool save, bool check_cpu) {
    CPUArchState* a = cpu_env(cpu);
    FeatureWordArray options;
    x86_configurable_features(options);
    CKPT_FIXED(a->cfg.cpuid_version);
    for (size_t i = 0; i < FEATURE_WORDS; i++) {
        CKPT_CONFIG_MASK(a->cfg.features[i], options[i]);
    }
    if (!interp_cpu_config_valid(cpu)) {
        return -EINVAL;
    }
    return 0;
}

int checkpoint_cpu_state(CPUState* cpu, FILE* stream, bool save) {
    CPUArchState* a = cpu_env(cpu);
    CKPT_FIELD(cpu_env(cpu)->pc);
    for (unsigned i = 0; i < X86_APX_FIRST_GPR; i++) {
        CKPT_FIELD(a->gpr[i]);
    }
    CKPT_ARRAY(a->cr);
    CKPT_ARRAY(a->dr);
    CKPT_FIELD(a->flags);
    CKPT_FIELD(a->efer);
    CKPT_FIELD(a->fs_base);
    CKPT_FIELD(a->gs_base);
    CKPT_FIELD(a->kernel_gs_base);
    CKPT_FIELD(a->star);
    CKPT_FIELD(a->lstar);
    CKPT_FIELD(a->cstar);
    CKPT_FIELD(a->sfmask);
    CKPT_FIELD(a->sysenter_cs);
    CKPT_FIELD(a->sysenter_eip);
    CKPT_FIELD(a->sysenter_esp);
    CKPT_FIELD(a->gdt_base);
    CKPT_FIELD(a->idt_base);
    CKPT_FIELD(a->apic_base);
    CKPT_FIELD(a->pat);
    CKPT_FIELD(a->gdt_limit);
    CKPT_FIELD(a->idt_limit);
    CKPT_FIELD(a->long_mode);
    CKPT_FIELD(a->supervisor_access);
    CKPT_FIELD(a->fault_in_delivery);
    CKPT_FIELD(a->irq_unmask_at);

    for (size_t i = 0; i < ARRAY_SIZE(a->seg); i++) {
        int status = checkpoint_segment(&a->seg[i], stream, save);
        if (status) {
            return status;
        }
    }
    for (size_t i = 0; i < ARRAY_SIZE(a->user_tls); i++) {
        int status = checkpoint_segment(&a->user_tls[i], stream, save);
        if (status) {
            return status;
        }
    }
    int status = checkpoint_segment(&a->tr, stream, save);
    if (!status) {
        status = checkpoint_segment(&a->ldt, stream, save);
    }
    if (status) {
        return status;
    }

    for (size_t i = 0; i < ARRAY_SIZE(a->vec); i++) {
        CKPT_BYTES(a->vec[i].b);
    }
    CKPT_FIELD(a->mxcsr);
    CKPT_FIELD(a->fcw);
    CKPT_FIELD(a->fsw);
    CKPT_FIELD(a->fp_valid);
    for (size_t i = 0; i < ARRAY_SIZE(a->fp); i++) {
        CKPT_FIELD(a->fp[i].low);
        CKPT_FIELD(a->fp[i].high);
    }
    CKPT_FIELD(a->fip);
    CKPT_FIELD(a->fdp);
    CKPT_FIELD(a->fop);
    CKPT_FIELD(a->xcr0);
    CKPT_FIELD(a->umwait_control);
#ifdef X86_HAVE_APX
    if (x86_has(a, X86_FEAT_APX)) {
        for (unsigned i = X86_APX_FIRST_GPR; i < ARRAY_SIZE(a->gpr); i++) {
            CKPT_FIELD(a->gpr[i]);
        }
    }
#endif
    if ((a->umwait_control & UINT64_C(0xffffffff00000002)) ||
        (a->umwait_control && !x86_has(a, X86_FEAT_WAITPKG)) ||
        !x86_paging_supported(a, a->cr[4]) ||
        ((a->cr[4] & X86_CR4_PKE) && !x86_has(a, X86_FEAT_PKU)) ||
        ((a->cr[4] & X86_CR4_UINTR) && !x86_has(a, X86_FEAT_UINTR)) ||
        ((a->cr[4] & X86_CR4_CET) && (!x86_has_cet(a) || !(a->cr[0] & (1 << 16)))) ||
        !x86_valid_xcr0(a, a->xcr0) ||
        (!x86_has(a, X86_FEAT_XSAVE) && (a->xcr0 != X86_XSTATE_X87 || (a->cr[4] & X86_CR4_OSXSAVE)))) {
        return -EINVAL;
    }
    CKPT_ARRAY(a->opmask);
#ifdef TARGET_X86_64
    if (x86_has(a, X86_FEAT_AMX_TILE)) {
        uint8_t config[X86_AMX_CFG_BYTES];
        if (save) {
            memcpy(config, a->tilecfg, sizeof(config));
        }
        CKPT_BYTES(config);
        CKPT_BYTES(a->tile);
        CKPT_FIELD(a->tile_in_use);
        CKPT_FIELD(a->xfd);
        CKPT_FIELD(a->xfd_err);
        if (((a->xfd | a->xfd_err) & ~(uint64_t)x86_xfd_supported(a)) ||
            (!save && !x86_amx_load_config(a, config, false))) {
            return -EINVAL;
        }
    } else if (!save) {
        a->xfd = a->xfd_err = 0;
        x86_amx_reset(a);
    }
    if (x86_has(a, X86_FEAT_ACE)) {
        CKPT_BYTES(a->scaledata);
    }
    if (x86_has(a, X86_FEAT_PKU)) {
        CKPT_FIELD(a->pkru);
    } else if (!save) {
        a->pkru = 0;
    }
    if (x86_has(a, X86_FEAT_USER_MSR)) {
        CKPT_FIELD(a->user_msr_ctl);
        CKPT_FIELD(a->uarch_misc_ctl);
        if (!x86_valid_user_msr_ctl(a, a->user_msr_ctl) ||
            (a->uarch_misc_ctl & ~(uint64_t)X86_UARCH_MISC_CTL_DOITM)) {
            return -EINVAL;
        }
    } else if (!save) {
        a->user_msr_ctl = a->uarch_misc_ctl = 0;
    }
#endif
    if (x86_has(a, X86_FEAT_MPX)) {
        for (unsigned i = 0; i < ARRAY_SIZE(a->bounds); i++) {
            CKPT_ARRAY(a->bounds[i]);
        }
        CKPT_FIELD(a->bndcfgu);
        CKPT_FIELD(a->bndstatus);
        CKPT_FIELD(a->bndcfgs);
        if (((a->bndcfgu | a->bndcfgs) & 0xffc) ||
            x86_canonicalize(a, a->bndcfgu) != a->bndcfgu ||
            x86_canonicalize(a, a->bndcfgs) != a->bndcfgs) {
            return -EINVAL;
        }
    } else if (!save) {
        memset(a->bounds, 0, sizeof(a->bounds));
        a->bndcfgu = a->bndstatus = a->bndcfgs = 0;
    }
#ifdef TARGET_X86_64
    if (x86_has_xsaves(a)) {
        CKPT_FIELD(a->xss);
        if (a->xss & ~(uint64_t)x86_supported_xss(a)) {
            return -EINVAL;
        }
    } else if (!save) {
        a->xss = 0;
    }
    if (x86_has(a, X86_FEAT_UINTR)) {
        CKPT_FIELD(a->uintr_unmask_at);
        CKPT_FIELD(a->uintr.uif);
        CKPT_ARRAY(a->local_ipi);
        for (unsigned index = X86_MSR_UINTR_RR; index <= X86_MSR_UINTR_TT; index++) {
            uint64_t* slot = x86_uintr_msr(&a->uintr, index);
            CKPT_FIELD(*slot);
            if (!x86_uintr_msr_valid(a, index, *slot)) {
                return -EINVAL;
            }
        }
        if (a->local_ipi[0] & 0xffff) {
            return -EINVAL;
        }
    } else if (!save) {
        a->uintr_unmask_at = 0;
        a->uintr = (X86UserInterrupts){0};
        memset(a->local_ipi, 0, sizeof(a->local_ipi));
    }
    if (x86_has_cet(a)) {
        CKPT_ARRAY(a->cet_control);
        if (!x86_cet_control_valid(a, a->cet_control[0]) || !x86_cet_control_valid(a, a->cet_control[1])) {
            return -EINVAL;
        }
    } else if (!save) {
        memset(a->cet_control, 0, sizeof(a->cet_control));
    }
    if (x86_has(a, X86_FEAT_CET_SHSTK)) {
        CKPT_FIELD(a->ssp);
        CKPT_ARRAY(a->pl_ssp);
        CKPT_FIELD(a->interrupt_ssp_table);
        for (unsigned i = 0; i < ARRAY_SIZE(a->pl_ssp); i++) {
            if ((a->pl_ssp[i] & 3) || x86_canonicalize(a, a->pl_ssp[i]) != a->pl_ssp[i]) {
                return -EINVAL;
            }
        }
        if ((a->interrupt_ssp_table & 7) || x86_canonicalize(a, a->interrupt_ssp_table) != a->interrupt_ssp_table) {
            return -EINVAL;
        }
    } else if (!save) {
        a->ssp = a->interrupt_ssp_table = 0;
        memset(a->pl_ssp, 0, sizeof(a->pl_ssp));
    }
#endif
    if (x86_has_tsc_aux(a)) {
        CKPT_FIELD(a->tsc_aux);
        if (a->tsc_aux > UINT32_MAX) {
            return -EINVAL;
        }
    }
    uint16_t fp_flags = a->fp_status.float_exception_flags;
    CKPT_FIELD(fp_flags);
    if (!save) {
        x86_x87_configure(a);
        a->fp_status.float_exception_flags = fp_flags;
    }
    return 0;
}
