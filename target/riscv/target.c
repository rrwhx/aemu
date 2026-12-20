#include "qemu/osdep.h"
#include "hw/core/interp-machine.h"
#include "exec/target.h"

void interp_cpu_init(CPUState* cpu) {
    cpu_reset(cpu);
    interp_tlb_flush(cpu);
}


#ifndef CONFIG_USER_ONLY
static void set_hypervisor(CPURISCVState* env, bool enabled) {
    if (enabled) {
        env->misa_ext |= RVH;
        env->mideleg |= HS_MODE_INTERRUPTS;
        uint64_t width = env->mstatus & (MSTATUS64_SXL | MSTATUS64_UXL);
        env->vsstatus |= width;
        env->mstatus_hs |= width;
    } else {
        env->misa_ext &= ~RVH;
        env->mideleg &= ~HS_MODE_INTERRUPTS;
    }
}
#endif

static void init_max(CPUState* cpu) {
    RISCVCPUConfig* cfg = &RISCV_CPU(cpu)->cfg;
#define ENABLE_EXT(name, bit) cfg->ext_##name = true;
    RISCV_OPTIONAL_EXTENSIONS(ENABLE_EXT)
#undef ENABLE_EXT
    cfg->ext_zicfilp = cfg->ext_zicfiss = true;
    cfg->ext_ztso = true;
    cfg->ext_zama16b = true;
    cfg->ext_zkr = true;
    cfg->ext_zvfbfa = true;
    cfg->ext_zic64b = true;
#ifndef CONFIG_USER_ONLY
    riscv_set_rva23u64(cpu_env(cpu), true);
    set_hypervisor(cpu_env(cpu), true);
    cfg->ext_ssnpm = cfg->ext_smnpm = cfg->ext_smmpm = true;
    cfg->ext_svinval = true;
    cfg->ext_svnapot = true;
    cfg->ext_sstc = true;
    cpu_env(cpu)->misa_ext |= RVB;
#endif
}

static void init_rv64gc(CPUState* cpu) {
    riscv_set_scalar_model(cpu_env(cpu), RISCV_SCALAR_GC);
}

static void init_sifive_u54(CPUState* cpu) {
    riscv_set_scalar_model(cpu_env(cpu), RISCV_SCALAR_U54);
}

static void init_rva22u64(CPUState* cpu) {
    riscv_set_scalar_model(cpu_env(cpu), RISCV_SCALAR_RVA22);
}

static void init_rva23u64(CPUState* cpu) {
    cpu_env(cpu)->misa_ext |= RVB;
#ifdef CONFIG_USER_ONLY
    RISCV_CPU(cpu)->cfg.rva23u64 = true;
    RISCV_CPU(cpu)->cfg.ext_zic64b = true;
#else
    RISCV_CPU(cpu)->cfg.ext_ssnpm = true;
    riscv_set_rva23u64(cpu_env(cpu), true);
#endif
}

static const struct {
    const char* name;
    size_t offset;
} extensions[] = {
#define OPTION(name, enabled, bit) {#name, offsetof(RISCVCPUConfig, ext_##name)},
#define FIXED(name, enabled, bit)
#include "isa-features.inc"
#undef FIXED
#undef OPTION
};

static const struct {
    const char* name;
    size_t offset;
} policies[] = {
    {"rvv_ta_all_1s", offsetof(RISCVCPUConfig, rvv_ta_all_1s)},
    {"rvv_ma_all_1s", offsetof(RISCVCPUConfig, rvv_ma_all_1s)},
    {"rvv_vl_half_avl", offsetof(RISCVCPUConfig, rvv_vl_half_avl)},
    {"rvv_vsetvl_x0_vill", offsetof(RISCVCPUConfig, rvv_vsetvl_x0_vill)},
};

/* The base ISA can mask a configured extension. Keep explicit overrides
 * consistent with the extension predicates used by hwprobe and the DTB. */
static bool extension_visible(const CPUState* cpu, const bool* field) {
    const RISCVCPUConfig* cfg = riscv_cpu_cfg(cpu_env(cpu));
    uint32_t misa = cpu_env(cpu)->misa_ext;
#define FIXED(name, enabled, bit)
#define OPTION(name, enabled, bit)   \
    if (field == &cfg->ext_##name) { \
        return enabled;              \
    }
#include "isa-features.inc"
#undef FIXED
#undef OPTION
    g_assert_not_reached();
}

/* Enabling an extension implies a value for another extension. Apply
 * that implication in both directions for command-line changes. Restoring
 * a checkpoint validates the same rules without changing the saved bits. */
typedef struct ExtensionRule {
    size_t source, target;
    bool value;
} ExtensionRule;

#define EXT(name) offsetof(RISCVCPUConfig, ext_##name)
static const ExtensionRule extension_rules[] = {
    {EXT(zcd), EXT(zcmp), false},
    {EXT(zcd), EXT(zcmt), false},
    {EXT(zhinx), EXT(zhinxmin), true},
    {EXT(zhinxmin), EXT(zfinx), true},
    {EXT(zdinx), EXT(zfinx), true},
    {EXT(zvfbfwma), EXT(zfbfmin), true},
    {EXT(zvfbfwma), EXT(zvfbfmin), true},
    {EXT(zvfbfa), EXT(zfbfmin), true},
};
#undef EXT

static void set_extension(RISCVCPUConfig* cfg, size_t field, bool value) {
    char* base = (char*)cfg;
    *(bool*)(base + field) = value;
    for (unsigned i = 0; i < ARRAY_SIZE(extension_rules); i++) {
        const ExtensionRule* r = &extension_rules[i];
        if (r->source == field && value && *(bool*)(base + r->target) != r->value) {
            set_extension(cfg, r->target, r->value);
        } else if (r->target == field && value != r->value && *(bool*)(base + r->source)) {
            set_extension(cfg, r->source, false);
        }
    }
}

static bool set_feature(CPUState* cpu, const char* name, bool enabled,
                        InterpCPUError* error) {
#ifndef CONFIG_USER_ONLY
    if (!strcmp(name, "h")) {
        set_hypervisor(cpu_env(cpu), enabled);
        return true;
    }
#endif
    RISCVCPUConfig* cfg = &RISCV_CPU(cpu)->cfg;
    for (size_t i = 0; i < ARRAY_SIZE(extensions); i++) {
        if (!strcmp(name, extensions[i].name)) {
            bool* field = (bool*)((char*)cfg + extensions[i].offset);
            set_extension(cfg, extensions[i].offset, enabled);
            if (cfg->ext_zcd) {
                cpu_env(cpu)->misa_ext |= RVC;
            } else {
                cpu_env(cpu)->misa_ext &= ~RVC;
            }
            if (cfg->ext_zfinx) {
                cpu_env(cpu)->misa_ext &= ~(RVF | RVD | RVV);
            } else {
                cpu_env(cpu)->misa_ext |= RVF | RVD;
                if (cfg->scalar_model == RISCV_SCALAR_NONE) {
                    cpu_env(cpu)->misa_ext |= RVV;
                }
            }
            if (enabled && !extension_visible(cpu, field)) {
                return interp_cpu_error(error, "%s unavailable with the selected base ISA", name);
            }
#ifndef CONFIG_USER_ONLY
            riscv_set_rva23u64(cpu_env(cpu), cfg->rva23u64);
#endif
            return true;
        }
    }
    for (size_t i = 0; i < ARRAY_SIZE(policies); i++) {
        if (!strcmp(name, policies[i].name)) {
            *(bool*)((char*)cfg + policies[i].offset) = enabled;
            return true;
        }
    }
    return interp_cpu_error(error, "unknown RISC-V CPU feature '%s'", name);
}

static bool valid_vlen(unsigned long bits) {
    return bits >= 128 && bits <= RV_VLEN_MAX && is_power_of_2(bits);
}

bool interp_cpu_config_valid(const CPUState* cpu) {
    const RISCVCPUConfig* cfg = riscv_cpu_cfg(cpu_env(cpu));
    /* These constraints concern configured extensions. The live misa CSR is
     * restored separately and can hide an otherwise configured extension. */
    const char* base = (const char*)cfg;
    for (unsigned i = 0; i < ARRAY_SIZE(extension_rules); i++) {
        const ExtensionRule* r = &extension_rules[i];
        if (*(const bool*)(base + r->source) && *(const bool*)(base + r->target) != r->value) {
            return false;
        }
    }
    return valid_vlen(cfg->vlenb * 8);
}

static bool set_property(CPUState* cpu, const char* name, const char* value,
                         InterpCPUError* error) {
    RISCVCPUConfig* cfg = &RISCV_CPU(cpu)->cfg;
    if (!strcmp(name, "vlen")) {
        char* end;
        unsigned long vlen = strtoul(value, &end, 0);
        if (*end || !valid_vlen(vlen)) {
            return interp_cpu_error(error, "RISC-V vlen must be a power of two from 128 through %u bits", RV_VLEN_MAX);
        }
        cfg->vlenb = vlen / 8;
        return true;
    }

    return interp_cpu_error(error, "unknown RISC-V CPU property '%s'", name);
}

static InterpHWCaps report_cpu(const CPUState* cpu, InterpCPUReport* report) {
    const CPUArchState* env = cpu_env(cpu);
    const RISCVCPUConfig* cfg = riscv_cpu_cfg(cpu_env(cpu));
    uint32_t misa = env->misa_ext;
    InterpHWCaps caps = {.hwcap = misa & RISCV_MISA_USER};
    if (!report) {
        return caps;
    }
#ifndef CONFIG_USER_ONLY
    interp_cpu_report_feature(report, "h", misa & RVH, true);
    static const char letters[] = "imafdcvbus";
#else
    static const char letters[] = "imafdcvbu";
#endif
    for (const char* letter = letters; *letter; letter++) {
        char name[] = {*letter, 0};
        interp_cpu_report_feature(report, name, misa & (1U << (*letter - 'a')), false);
    }
#define FIXED(name, enabled, bit) interp_cpu_report_feature(report, #name, enabled, false);
#define OPTION(name, enabled, bit) interp_cpu_report_feature(report, #name, enabled, true);
#include "isa-features.inc"
#undef FIXED
#undef OPTION
#ifndef CONFIG_USER_ONLY
    interp_cpu_report_feature(report, "sv39", cfg->mmu && (cfg->satp_mode.map & (1U << VM_1_10_SV39)), false);
    interp_cpu_report_feature(report, "sv48", cfg->mmu && (cfg->satp_mode.map & (1U << VM_1_10_SV48)), false);
    interp_cpu_report_feature(report, "sv57", cfg->mmu && (cfg->satp_mode.map & (1U << VM_1_10_SV57)), false);
    interp_cpu_report_feature(report, "pmp", cfg->pmp, false);
#endif
    interp_cpu_report_property(report, "vlen");
    for (size_t i = 0; i < ARRAY_SIZE(policies); i++) {
        interp_cpu_report_property(report, policies[i].name);
    }
    return caps;
}

static const InterpCPUModel models[] = {
    {
        .name = "rv64gc",
        .init = init_rv64gc,
        .description = "Test software targeting the scalar RV64GC ISA.",
    },
    {
        .name = "sifive-u54",
        .init = init_sifive_u54,
        .description = "SiFive U54 scalar RV64GC with counters. System mode supports Sv39 and eight PMP regions.",
        .system_limit = "Generic AEMU board and cache configuration.",
    },
    {
        .name = "rva22u64",
        .init = init_rva22u64,
        .description = "Scalar RVA22U64 subset with B, Zfhmin and 64-byte cache block operations.",
        .security_limit = "System Zkt timing requires the instruction-counted clock (-icount).",
    },
    {
        .name = "rva23u64",
        .init = init_rva23u64,
#ifdef CONFIG_USER_ONLY
        .description = "Programs built for the implemented subset of the RVA23U64 profile.",
#else
        .description = "RVA23U64 subset with B, V, "
                       "menvcfg/senvcfg and extended ISA data in the device tree.",
#endif
        .security_limit = "System Zkt/Zvkt timing requires the instruction-counted clock (-icount).",
    },
    {.name = "max", .init = init_max, .description = "The widest implemented RISC-V instruction set for this mode."},
    {0},
};

static const char* const gpr_names[] = {
    "x0/zero",
    "x1/ra",
    "x2/sp",
    "x3/gp",
    "x4/tp",
    "x5/t0",
    "x6/t1",
    "x7/t2",
    "x8/s0",
    "x9/s1",
    "x10/a0",
    "x11/a1",
    "x12/a2",
    "x13/a3",
    "x14/a4",
    "x15/a5",
    "x16/a6",
    "x17/a7",
    "x18/s2",
    "x19/s3",
    "x20/s4",
    "x21/s5",
    "x22/s6",
    "x23/s7",
    "x24/s8",
    "x25/s9",
    "x26/s10",
    "x27/s11",
    "x28/t3",
    "x29/t4",
    "x30/t5",
    "x31/t6",
};

#ifndef CONFIG_USER_ONLY
static bool riscv_stimer_enabled(CPURISCVState* env) {
    return riscv_cpu_cfg(env)->ext_sstc && env->rdtime_fn && (env->menvcfg & MENVCFG_STCE);
}

static bool riscv_vstimer_enabled(CPURISCVState* env) {
    return riscv_has_ext(env, RVH) && (env->henvcfg & HENVCFG_STCE);
}

static void riscv_stimer_update(CPUState* cpu, uint64_t now) {
    CPURISCVState* env = cpu_env(cpu);
    if (!riscv_stimer_enabled(env)) {
        env->vstime_irq = false;
        return;
    }
    uint64_t time = env->rdtime_fn(env->rdtime_fn_arg, now);
    bool level = time >= env->stimecmp;
    if (level != ((env->mip & MIP_STIP) != 0)) {
        riscv_cpu_update_mip(env, MIP_STIP, level ? MIP_STIP : 0);
    }
    env->vstime_irq = riscv_vstimer_enabled(env) &&
                      time + env->htimedelta >= env->vstimecmp;
}

static uint64_t riscv_stimer_deadline(CPURISCVState* env, uint64_t now, bool idle) {
    if (!riscv_stimer_enabled(env)) {
        return UINT64_MAX;
    }
    uint64_t time = env->rdtime_fn(env->rdtime_fn_arg, now);
    uint64_t next = UINT64_MAX;
    if (!idle || (env->mie & MIP_STIP)) {
        next = guest_timer_compare_deadline(now, time, env->stimecmp, idle);
    }
    if (riscv_vstimer_enabled(env) && (!idle || (env->mie & MIP_VSTIP))) {
        next = MIN(next, guest_timer_compare_deadline(now, time + env->htimedelta, env->vstimecmp, idle));
    }
    return next;
}

static void riscv_stimer_rearm(CPUState* cpu, uint64_t now) {
    CPURISCVState* env = cpu_env(cpu);
    riscv_stimer_update(cpu, now);
    guest_timer_mod(&cpu->runtime.timer, riscv_stimer_deadline(env, now, false));
}

static uint64_t riscv_stimer_idle_deadline(CPUState* cpu, uint64_t now) {
    return riscv_stimer_deadline(cpu_env(cpu), now, true);
}

void riscv_stimer_reschedule(CPURISCVState* env) {
    interp_timer_changed(env_cpu(env));
}
#endif

const InterpTarget interp_target = {
    .name = "riscv64",
    .linux_machine = "riscv64",
    .elf = {EM_RISCV, ELFCLASS64},
    .word_bits = 64,
    .gpr_count = 32,
    .sp_reg = 2,
    .gpr_names = gpr_names,
    .zero_reg = true,
    .user_clock_hz = 1000000000,
    .options = TARGET_OPTION_BIOS,
    .models = models,
    .default_model = "rva23u64",
#ifndef CONFIG_USER_ONLY
    .privilege_names = {[PRV_U] = "user      ", [PRV_S] = "supervisor", [PRV_M] = "machine   "},
    .timer = {
        .name = "stimecmp/vstimecmp",
        .rearm = riscv_stimer_rearm,
        .idle_deadline = riscv_stimer_idle_deadline,
    },
#endif
    .report_cpu = report_cpu,
    .set_feature = set_feature,
    .set_property = set_property,
};

static bool trap_has_address(int exception) {
    switch (exception) {
    case RISCV_EXCP_INST_ADDR_MIS:
    case RISCV_EXCP_INST_ACCESS_FAULT:
    case RISCV_EXCP_LOAD_ADDR_MIS:
    case RISCV_EXCP_LOAD_ACCESS_FAULT:
    case RISCV_EXCP_STORE_AMO_ADDR_MIS:
    case RISCV_EXCP_STORE_AMO_ACCESS_FAULT:
    case RISCV_EXCP_INST_PAGE_FAULT:
    case RISCV_EXCP_LOAD_PAGE_FAULT:
    case RISCV_EXCP_STORE_PAGE_FAULT:
    case RISCV_EXCP_INST_GUEST_PAGE_FAULT:
    case RISCV_EXCP_LOAD_GUEST_ACCESS_FAULT:
    case RISCV_EXCP_STORE_GUEST_AMO_ACCESS_FAULT:
        return true;
    default:
        return false;
    }
}

void interp_cpu_deliver_exception(CPUState* cpu) {
    if (interp_is_core(cpu)) {
        interp_core_trap(cpu, cpu->exception_index, trap_has_address(cpu->exception_index),
                         cpu_env(cpu)->badaddr);
    }
    riscv_cpu_do_interrupt(cpu);
}

#ifndef CONFIG_USER_ONLY
bool interp_cpu_can_wake(CPUState* cpu) {
    CPUArchState* env = cpu_env(cpu);
    return riscv_cpu_all_pending(env) != 0 || riscv_cpu_sirq_pending(env) != RISCV_EXCP_NONE ||
           riscv_cpu_vsirq_pending(env) != RISCV_EXCP_NONE;
}

bool interp_cpu_deliver_irq(CPUState* cpu) {
    return riscv_cpu_exec_interrupt(cpu);
}

bool interp_probe_read(CPUState* cpu, uint64_t address, uint64_t* physical) {
    hwaddr page = riscv_cpu_get_phys_page_debug(cpu, address);
    if (page == (hwaddr)-1) {
        return false;
    }
    *physical = page | (address & ~TARGET_PAGE_MASK);
    return true;
}
#endif
