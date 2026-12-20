#include "qemu/osdep.h"
#include "exec/interp-runtime.h"
#include "exec/target-registers.h"
#include "interp/operands.h"

void interp_target_dump_id(CPUState* cpu, FILE* out) {
    fprintf(out, " misa_ext=0x%x priv=%u", cpu_env(cpu)->misa_ext, (unsigned)cpu_env(cpu)->priv);
    if (cpu_env(cpu)->misa_ext & RVV) {
        fprintf(out, " vlen=%u", (unsigned)riscv_cpu_cfg(cpu_env(cpu))->vlenb * 8);
    }
}

#ifndef CONFIG_USER_ONLY
void interp_target_dump_irq(CPUState* cpu, FILE* out) {
    fprintf(out, "CPU mip=%016" PRIx64 " mie=%016" PRIx64 "\n", cpu_env(cpu)->mip, cpu_env(cpu)->mie);
}
#endif

bool interp_target_reg(CPUState* cpu, AemuRegGroup group, unsigned index, InterpRegister* reg) {
    CPURISCVState* env = cpu_env(cpu);
    if (group == AEMU_REG_FP) {
        return (env->misa_ext & RVF) && index < 32 &&
               interp_reg_lanes(reg, "f", index, &env->fpr[index], 8);
    }
    if (group == AEMU_REG_VECTOR) {
        unsigned bytes = riscv_cpu_cfg(env)->vlenb;
        return (env->misa_ext & RVV) && index < 32 &&
               interp_reg_lanes(reg, "v", index, rvv_reg(env, index), bytes);
    }
    const InterpScalar regs[] = {
#define CSR(name) {#name, env->name}
#ifndef CONFIG_USER_ONLY
        CSR(mstatus),
        CSR(mtvec),
        CSR(stvec),
        CSR(mepc),
        CSR(mcause),
        CSR(mtval),
        CSR(sepc),
        CSR(scause),
        CSR(stval),
        CSR(satp),
        CSR(mie),
        CSR(mip),
#endif
        CSR(frm),
        CSR(vl),
        CSR(vtype),
        CSR(vstart),
#undef CSR
    };
    return interp_reg_scalar(reg, index, regs, ARRAY_SIZE(regs));
}

void interp_dump_fpu(CPUState* cpu, FILE* out) {
    interp_dump_fp_bank(cpu, out, AEMU_REG_FP, "f");
}
