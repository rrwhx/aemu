#include "qemu/osdep.h"
#include "exec/interp-runtime.h"
#include "exec/target-registers.h"
#include "interp/x87.h"

void interp_target_dump_id(CPUState* cpu, FILE* out) {
    fprintf(out, " CPUID.1:EAX=0x%08x CPL%u", cpu_env(cpu)->cfg.cpuid_version, x86_cpl(cpu_env(cpu)));
}

#ifndef CONFIG_USER_ONLY
void interp_target_dump_irq(CPUState* cpu, FILE* out) {
    fprintf(out, "CPU external=%d\n", cpu->runtime.external_irq);
}
#endif

static void mark_fp_valid(CPUState* cpu, unsigned physical) {
    cpu_env(cpu)->fp_valid |= 1u << physical;
}

bool interp_target_reg(CPUState* cpu, AemuRegGroup group, unsigned index, InterpRegister* reg) {
    CPUArchState* a = cpu_env(cpu);
    if (group == AEMU_REG_FP) {
        if (index >= ARRAY_SIZE(a->fp)) {
            return false;
        }
        reg->number = st_index(a, index);
        reg->written = mark_fp_valid;
        floatx80* slot = x86_fp_dest(a, reg->number);
        reg->high = &slot->high;
        return interp_reg_lanes(reg, "st", index, &slot->low, 10);
    }
    if (group == AEMU_REG_VECTOR) {
        bool avx512 = x86_has(a, X86_FEAT_AVX512F);
        unsigned count = a->long_mode ? (avx512 ? 32 : 16) : 8;
        unsigned bank = index / count, n = index % count;
        if (bank == 0) {
            return interp_reg_lanes(reg, "xmm", n, a->vec[n].q, 16);
        }
        if (bank == 1 && x86_has(a, X86_FEAT_XSAVE)) {
            return interp_reg_lanes(reg, "ymm", n, a->vec[n].q, 32);
        }
        if (bank == 2 && avx512) {
            return interp_reg_lanes(reg, "zmm", n, a->vec[n].q, 64);
        }
        return bank == 3 && avx512 && n < ARRAY_SIZE(a->opmask) &&
               interp_reg_lanes(reg, "k", n, &a->opmask[n], 8);
    }
    const InterpScalar regs[] = {
#ifndef CONFIG_USER_ONLY
        {"CR0", a->cr[0]},
        {"CR2", a->cr[2]},
        {"CR3", a->cr[3]},
        {"CR4", a->cr[4]},
        {"EFER", a->efer},
        {"GDT", a->gdt_base},
        {"IDT", a->idt_base},
#endif
        {"XCR0", a->xcr0},
        {"RFLAGS", a->flags},
        {"MXCSR", a->mxcsr, 4},
        {"FCW", a->fcw, 2},
        {"FSW", a->fsw, 2},
        {"FTW", a->fp_valid, 1},
    };
    return interp_reg_scalar(reg, index, regs, ARRAY_SIZE(regs));
}

void interp_dump_fpu(CPUState* cpu, FILE* out) {
    const CPUArchState* a = cpu_env(cpu);
    fprintf(out, "fcw=%04x fsw=%04x mxcsr=%08x\n", a->fcw, a->fsw, a->mxcsr);
    interp_dump_fp_bank(cpu, out, AEMU_REG_FP, "st");
    interp_dump_fp_bank(cpu, out, AEMU_REG_VECTOR, "xmm");
}
