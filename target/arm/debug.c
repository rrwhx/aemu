#include "qemu/osdep.h"
#include "exec/interp-runtime.h"
#include "exec/target-registers.h"

void interp_target_dump_id(CPUState* cpu, FILE* out) {
    fprintf(out, " MIDR=0x%08x EL%u", cpu_env(cpu)->cfg.model->midr,
            (unsigned)(cpu_env(cpu)->pstate >> 2) & 3);
}

#ifndef CONFIG_USER_ONLY
void interp_target_dump_irq(CPUState* cpu, FILE* out) {
    fprintf(out, "CPU external=%d\n", cpu->runtime.external_irq);
}
#endif

bool interp_target_reg(CPUState* cpu, AemuRegGroup group, unsigned index, InterpRegister* reg) {
    CPUArchState* a = cpu_env(cpu);
    if (group == AEMU_REG_FP) {
        return index < 32 && interp_reg_lanes(reg, "d", index, a->v[index], 8);
    }
    if (group == AEMU_REG_VECTOR) {
        if (index < 32) {
            return interp_reg_lanes(reg, "v", index, a->v[index], 16);
        }
        unsigned vl = a64_vector_length(a);
        if (!vl) {
            return false;
        }
        index -= 32;
        if (index < 32) {
            return interp_reg_lanes(reg, "z", index, a->v[index], vl);
        }
        index -= 32;
        return index < A64_FFR && interp_reg_lanes(reg, "p", index, a->sve_p[index], vl / 8);
    }
    const InterpScalar regs[] = {
        {"PSTATE", a->pstate},
        {"FPCR", a->fpcr, 4},
        {"FPSR", a->fpsr, 4},
#ifndef CONFIG_USER_ONLY
        {"SCTLR_EL1", a->sctlr},
        {"TCR_EL1", a->tcr},
        {"TTBR0_EL1", a->ttbr0},
        {"TTBR1_EL1", a->ttbr1},
        {"MAIR_EL1", a->mair},
        {"VBAR_EL1", a->vbar},
        {"ELR_EL1", a->elr},
        {"SPSR_EL1", a->spsr},
        {"ESR_EL1", a->esr},
        {"FAR_EL1", a->far},
#endif
    };
    return interp_reg_scalar(reg, index, regs, ARRAY_SIZE(regs));
}

void interp_dump_fpu(CPUState* cpu, FILE* out) {
    const CPUArchState* a = cpu_env(cpu);
    fprintf(out, "fpcr=%08x fpsr=%08x\n", a->fpcr, a->fpsr);
    interp_dump_fp_bank(cpu, out, AEMU_REG_VECTOR, "v");
}
