#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "exec/interp-control.h"
#include "cpu.h"
#ifndef CONFIG_USER_ONLY
#include "exec/interp-runtime.h"
#endif
#include "fpu/softfloat-helpers.h"
#include <stdio.h>
#include "linux-user/interp.h"
#include <signal.h>

static const char* const riscv_excp_names[] = {
    "misaligned_fetch",
    "fault_fetch",
    "illegal_instruction",
    "breakpoint",
    "misaligned_load",
    "fault_load",
    "misaligned_store",
    "fault_store",
    "user_ecall",
    "supervisor_ecall",
    "hypervisor_ecall",
    "machine_ecall",
    "exec_page_fault",
    "load_page_fault",
    "reserved",
    "store_page_fault",
    "reserved",
    "reserved",
    "reserved",
    "reserved",
    "guest_exec_page_fault",
    "guest_load_page_fault",
    "reserved",
    "guest_store_page_fault",
};

static const char* const riscv_intr_names[] = {
    "u_software",
    "s_software",
    "vs_software",
    "m_software",
    "u_timer",
    "s_timer",
    "vs_timer",
    "m_timer",
    "u_external",
    "s_external",
    "vs_external",
    "m_external",
    "reserved",
    "reserved",
    "reserved",
    "reserved"};

const char* riscv_cpu_get_trap_name(target_ulong cause, bool async) {
    if (async) {
        return (cause < ARRAY_SIZE(riscv_intr_names)) ? riscv_intr_names[cause] : "(unknown)";
    } else {
        return (cause < ARRAY_SIZE(riscv_excp_names)) ? riscv_excp_names[cause] : "(unknown)";
    }
}

void riscv_set_scalar_model(CPURISCVState* env, RISCVScalarModel model) {
    RISCVCPUConfig* cfg = &env_archcpu(env)->cfg;
    bool scalar = model != RISCV_SCALAR_NONE;
    cfg->scalar_model = model;
    cfg->ext_zic64b = model == RISCV_SCALAR_RVA22;
#define SET_EXTENSION(name) cfg->ext_##name = !scalar;
    RISCV_BASELINE_EXTRA_EXTENSIONS(SET_EXTENSION)
#undef SET_EXTENSION
#ifdef CONFIG_USER_ONLY
    cfg->ext_zicntr = model != RISCV_SCALAR_GC;
#endif
    if (scalar) {
        env->misa_ext &= ~(RVB | RVV);
    }
    if (model == RISCV_SCALAR_RVA22) {
        env->misa_ext |= RVB;
        cfg->ext_zba = cfg->ext_zbb = cfg->ext_zbs = true;
        cfg->ext_zfhmin = cfg->ext_zihintpause = cfg->ext_zihpm = true;
        cfg->ext_zicbom = cfg->ext_zicbop = cfg->ext_zicboz = cfg->ext_zicclsm = true;
    }
#ifndef CONFIG_USER_ONLY
    cfg->satp_mode.map = (1U << VM_1_10_MBARE) | (1U << VM_1_10_SV39);
    cfg->pmp_regions = model == RISCV_SCALAR_U54 ? 8 : MAX_RISCV_PMPS;
    if (model != RISCV_SCALAR_U54) {
        cfg->satp_mode.map |= (1U << VM_1_10_SV48) | (1U << VM_1_10_SV57);
    }
    riscv_set_rva23u64(env, cfg->rva23u64);
#endif
}

#ifndef CONFIG_USER_ONLY
void riscv_set_rva23u64(CPURISCVState* env, bool enabled) {
    RISCVCPUConfig* cfg = &env_archcpu(env)->cfg;
    cfg->rva23u64 = enabled;
    cfg->ext_zic64b = enabled || cfg->scalar_model == RISCV_SCALAR_RVA22;
    /* MENVCFG and SENVCFG let firmware and Linux enable cache block operations. */
    if (cfg->ext_zicfilp || cfg->ext_zicfiss || cfg->ext_ssnpm || cfg->ext_smnpm || cfg->ext_smmpm) {
        env->priv_ver = PRIV_VERSION_1_13_0;
        return;
    }
    if (enabled || cfg->ext_zicbom || cfg->ext_zicboz ||
        cfg->ext_sstc || cfg->ext_svinval || cfg->ext_svnapot) {
        env->priv_ver = PRIV_VERSION_1_12_0;
    } else {
        env->priv_ver = cfg->scalar_model == RISCV_SCALAR_U54 ? PRIV_VERSION_1_10_0 : PRIV_VERSION_1_11_0;
    }
}

static uint64_t cpu_riscv_read_rtc(void* opaque, uint64_t now) {
    qemu_log_mask(CPU_LOG_TIMER, "read_rtc:%" PRIu64 "\n", now);
    return now;
}
#endif

void cpu_reset(CPUState* cs) {
#ifndef CONFIG_USER_ONLY
    uint8_t iprio;
    int i, irq, rdzero;
#endif
    RISCVCPU* cpu = RISCV_CPU(cs);
    cpu->cfg.ext_zicntr = true;
    cpu->cfg.ext_zifencei = true;
    cpu->cfg.ext_zicsr = true;
    cpu->cfg.ext_zcd = true;
    cpu->cfg.vlenb = 16;
    cpu->cfg.elen = 64;
    cpu->cfg.ext_zve32x = true;
    cpu->cfg.ext_zve32f = true;
    cpu->cfg.ext_zve64x = true;
    cpu->cfg.ext_zve64f = true;
    cpu->cfg.ext_zve64d = true;
    cpu->cfg.ext_zvfhmin = true;
    cpu->cfg.ext_zvbb = true;
    cpu->cfg.ext_zvkb = true;
    cpu->cfg.cbom_blocksize = 64;
    cpu->cfg.cbop_blocksize = 64;
    cpu->cfg.cboz_blocksize = 64;
    CPURISCVState* env = cpu_env(cs);
    env->misa_mxl = MXL_RV64;
    env->misa_ext = RISCV_MISA_USER | RVU;
    riscv_set_scalar_model(env, RISCV_SCALAR_NONE);
    env->xl = MXL_RV64;
    env->address_xl = MXL_RV64;
    env->vill = true;
    env->load_res = UINT64_MAX;
    set_default_nan_mode(true, &env->fp_status);
    set_float_default_nan_pattern(0x40, &env->fp_status);
    env->priv = PRV_M;
#ifndef CONFIG_USER_ONLY
    env->stimecmp = env->vstimecmp = UINT64_MAX;
    riscv_cpu_set_rdtime_fn(env, cpu_riscv_read_rtc, env);
    cpu->cfg.mmu = true;
    cpu->cfg.pmp = true;
    env->misa_ext |= RVS;
    env->mstatus &= ~(MSTATUS_MIE | MSTATUS_MPRV);
    if (env->misa_mxl > MXL_RV32) {
        /*
         * The reset status of SXL/UXL is undefined, but mstatus is WARL
         * and we must ensure that the value after init is valid for read.
         */
        env->mstatus = set_field(env->mstatus, MSTATUS64_SXL, env->misa_mxl);
        env->mstatus = set_field(env->mstatus, MSTATUS64_UXL, env->misa_mxl);
        if (riscv_has_ext(env, RVH)) {
            env->vsstatus = set_field(env->vsstatus,
                                      MSTATUS64_SXL, env->misa_mxl);
            env->vsstatus = set_field(env->vsstatus,
                                      MSTATUS64_UXL, env->misa_mxl);
            env->mstatus_hs = set_field(env->mstatus_hs,
                                        MSTATUS64_SXL, env->misa_mxl);
            env->mstatus_hs = set_field(env->mstatus_hs,
                                        MSTATUS64_UXL, env->misa_mxl);
        }
    }
    env->mcause = 0;
    env->miclaim = MIP_SGEIP;
    env->pc = env->resetvec;
    env->bins = 0;
    env->two_stage_lookup = false;

    env->menvcfg = (cpu->cfg.ext_svpbmt ? MENVCFG_PBMTE : 0) |
                   (!cpu->cfg.ext_svade && cpu->cfg.ext_svadu ? MENVCFG_ADUE : 0);
    env->henvcfg = 0;

    /* Initialized default priorities of local interrupts. */
    for (i = 0; i < ARRAY_SIZE(env->miprio); i++) {
        iprio = riscv_cpu_default_priority(i);
        env->miprio[i] = (i == IRQ_M_EXT) ? 0 : iprio;
        env->siprio[i] = (i == IRQ_S_EXT) ? 0 : iprio;
        env->hviprio[i] = 0;
    }
    i = 0;
    while (!riscv_cpu_hviprio_index2irq(i, &irq, &rdzero)) {
        if (!rdzero) {
            env->hviprio[irq] = env->miprio[irq];
        }
        i++;
    }
    /* mmte is supposed to have pm.current hardwired to 1 */
    env->mmte |= (EXT_STATUS_INITIAL | MMTE_M_PM_CURRENT);

    /*
     * Bits 10, 6, 2 and 12 of mideleg are read only 1 when the Hypervisor
     * extension is enabled.
     */
    if (riscv_has_ext(env, RVH)) {
        env->mideleg |= HS_MODE_INTERRUPTS;
    }

    /*
     * Clear mseccfg and unlock all the PMP entries upon reset.
     * This is allowed as per the priv and smepmp specifications
     * and is needed to clear stale entries across reboots.
     */
    if (riscv_cpu_cfg(env)->ext_smepmp) {
        env->mseccfg = 0;
    }

    pmp_unlock_entries(env);
#else
    env->priv = PRV_U;
    env->priv_ver = PRIV_VERSION_LATEST;
    env->senvcfg = 0;
    env->menvcfg = 0;
#endif
}

G_NORETURN void riscv_raise_exception(CPURISCVState* env,
                                      uint32_t exception, uintptr_t pc) {
    CPUState* cs = env_cpu(env);
    if (exception == RISCV_EXCP_ILLEGAL_INST) {
        qemu_log_mask(LOG_UNIMP | LOG_GUEST_ERROR,
                      "illegal pc=0x%" PRIx64 " insn=0x%08x\n", env->pc, env->insn);
    }
    cs->exception_index = exception;
    cpu_loop_exit(cs);
}

#ifndef CONFIG_USER_ONLY
void riscv_cpu_set_irq(void* opaque, int irq, int level) {
    RISCVCPU* cpu = RISCV_CPU(opaque);
    CPURISCVState* env = &cpu->env;

    if (irq < IRQ_LOCAL_MAX) {
        switch (irq) {
        case IRQ_U_SOFT:
        case IRQ_S_SOFT:
        case IRQ_VS_SOFT:
        case IRQ_M_SOFT:
        case IRQ_U_TIMER:
        case IRQ_S_TIMER:
        case IRQ_VS_TIMER:
        case IRQ_M_TIMER:
        case IRQ_U_EXT:
        case IRQ_VS_EXT:
        case IRQ_M_EXT:
            // if (kvm_enabled()) {
            //     kvm_riscv_set_irq(cpu, irq, level);
            // } else {
            riscv_cpu_update_mip(env, 1 << irq, BOOL_TO_MASK(level));
            // }
            break;
        case IRQ_S_EXT:
            // if (kvm_enabled()) {
            //     kvm_riscv_set_irq(cpu, irq, level);
            // } else {
            env->external_seip = level;
            riscv_cpu_update_mip(env, 1 << irq,
                                 BOOL_TO_MASK(level | env->software_seip));
            // }
            break;
        default:
            g_assert_not_reached();
        }
    } else if (irq < (IRQ_LOCAL_MAX + IRQ_LOCAL_GUEST_MAX)) {
        /* Require H-extension for handling guest local interrupts */
        if (!riscv_has_ext(env, RVH)) {
            g_assert_not_reached();
        }

        /* Compute bit position in HGEIP CSR */
        irq = irq - IRQ_LOCAL_MAX + 1;
        if (env->geilen < irq) {
            g_assert_not_reached();
        }

        /* Update HGEIP CSR */
        env->hgeip &= ~((target_ulong)1 << irq);
        if (level) {
            env->hgeip |= (target_ulong)1 << irq;
        }

        /* Update mip.SGEIP bit */
        riscv_cpu_update_mip(env, MIP_SGEIP,
                             BOOL_TO_MASK(!!(env->hgeie & env->hgeip)));
    } else {
        g_assert_not_reached();
    }
}
#endif

bool riscv_cpu_is_32bit(RISCVCPU* cpu) {
    return riscv_cpu_mxl(&cpu->env) == MXL_RV32;
}

#ifdef CONFIG_USER_ONLY
void riscv_cpu_do_interrupt(CPUState* cs) {
    LinuxUserFault fault = {.address = cpu_env(cs)->pc};
    int sig;
    switch (cs->exception_index) {
    case RISCV_EXCP_ILLEGAL_INST:
        sig = SIGILL;
        fault.code = ILL_ILLOPC;
        break;
    case RISCV_EXCP_SW_CHECK:
        sig = SIGSEGV;
        fault.code = 10; /* Linux SEGV_CPERR */
        break;
    case RISCV_EXCP_BREAKPOINT:
        sig = SIGTRAP;
        fault.code = TRAP_BRKPT;
        break;
    case RISCV_EXCP_INST_ADDR_MIS:
    case RISCV_EXCP_LOAD_ADDR_MIS:
    case RISCV_EXCP_STORE_AMO_ADDR_MIS:
        sig = SIGBUS;
        fault.address = cpu_env(cs)->badaddr;
        fault.code = BUS_ADRALN;
        break;
    default:
        sig = SIGSEGV;
        fault.address = cpu_env(cs)->badaddr;
        fault.code = SEGV_MAPERR;
        break;
    }
    cpu_user_fault(cs, sig, fault);
}

#endif
