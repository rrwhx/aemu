#include "qemu/osdep.h"
#include "hw/core/interp-machine.h"
#include "exec/target.h"
#include "internals.h"

void interp_cpu_init(CPUState* cpu) {
    cpu_reset(cpu);
#ifdef CONFIG_USER_ONLY
    cpu_env(cpu)->CSR_CRMD = FIELD_DP64(cpu_env(cpu)->CSR_CRMD, CSR_CRMD, PLV, 3);
#endif
    interp_tlb_flush(cpu);
}


/* Older host elf.h headers predate EM_LOONGARCH. */
#ifndef EM_LOONGARCH
#define EM_LOONGARCH 258
#endif

static void init_la464(CPUState* cpu) {
    loongarch_la464_initfn(cpu_env(cpu));
}

static void init_la664(CPUState* cpu) {
    loongarch_la664_initfn(cpu_env(cpu));
}

typedef struct LoongArchFeature {
    const char* name;
    unsigned word;
    uint32_t mask, hwcap;
    bool configurable;
} LoongArchFeature;

#define CPUCFG_FEATURE(name, word, field, hwcap) \
    {name, word, R_CPUCFG##word##_##field##_MASK, hwcap}
#define CPUCFG_OPTION(name, field, hwcap) \
    {name, 2, R_CPUCFG2_##field##_MASK, hwcap, true}

static const LoongArchFeature features[] = {
    {"cpucfg", 0, 0, 0},
    {"crc32", 0, 0, 1U << 6},
    CPUCFG_FEATURE("ual", 1, UAL, 1U << 2),
    CPUCFG_FEATURE("fp", 2, FP, 1U << 3),
    CPUCFG_FEATURE("lam", 2, LAM, 1U << 1),
    CPUCFG_FEATURE("llftp", 2, LLFTP, 0),
    CPUCFG_FEATURE("lspw", 2, LSPW, 0),
    CPUCFG_FEATURE("dbar_hints", 3, DBAR_HINTS, 0),
#ifndef CONFIG_USER_ONLY
    CPUCFG_FEATURE("pgmmu", 1, PGMMU, 0),
    CPUCFG_FEATURE("iocsr", 1, IOCSR, 0),
    CPUCFG_FEATURE("msg_int", 1, MSG_INT, 0),
#endif
    CPUCFG_OPTION("lsx", LSX, 1U << 4),
    CPUCFG_OPTION("lasx", LASX, 1U << 5),
    CPUCFG_OPTION("lbt_x86", LBT_X86, 0),
    CPUCFG_OPTION("lbt_arm", LBT_ARM, 0),
    CPUCFG_OPTION("lbt_mips", LBT_MIPS, 0),
    CPUCFG_OPTION("hptw", HPTW, 0),
    CPUCFG_OPTION("frecipe", FRECIPE, 0),
    CPUCFG_OPTION("div32", DIV32, 0),
    CPUCFG_OPTION("lam_bh", LAM_BH, 0),
    CPUCFG_OPTION("lamcas", LAMCAS, 0),
    CPUCFG_OPTION("llacq_screl", LLACQ_SCREL, 0),
    CPUCFG_OPTION("scq", SCQ, 0),
};

#undef CPUCFG_FEATURE
#undef CPUCFG_OPTION

static bool feature_enabled(const CPUArchState* env, const LoongArchFeature* feature) {
    return !feature->mask || (env->cpucfg[feature->word] & feature->mask);
}

uint32_t loongarch_cpucfg_mask(unsigned word) {
    uint32_t mask = 0;
    for (size_t i = 0; i < ARRAY_SIZE(features); i++) {
        if (features[i].configurable && features[i].word == word) {
            mask |= features[i].mask;
        }
    }
    return mask;
}

bool interp_cpu_config_valid(const CPUState* cpu) {
    uint32_t cfg = cpu_env(cpu)->cpucfg[2];
    return !(cfg & R_CPUCFG2_LASX_MASK) || (cfg & R_CPUCFG2_LSX_MASK);
}

static bool set_feature(CPUState* cpu, const char* name, bool enabled,
                        InterpCPUError* error) {
    for (size_t i = 0; i < ARRAY_SIZE(features); i++) {
        if (features[i].configurable && !strcmp(name, features[i].name)) {
            uint32_t mask = features[i].mask;
            if (enabled && mask == R_CPUCFG2_LASX_MASK) {
                mask |= R_CPUCFG2_LSX_MASK;
            } else if (!enabled && mask == R_CPUCFG2_LSX_MASK) {
                mask |= R_CPUCFG2_LASX_MASK;
            }
            cpu_env(cpu)->cpucfg[2] = (cpu_env(cpu)->cpucfg[2] & ~mask) | (enabled ? mask : 0);
            return true;
        }
    }
    return interp_cpu_error(error, "unknown LoongArch CPU feature '%s'", name);
}

static InterpHWCaps report_cpu(const CPUState* cpu, InterpCPUReport* report) {
    InterpHWCaps caps = {0};
    for (size_t i = 0; i < ARRAY_SIZE(features); i++) {
        const LoongArchFeature* feature = &features[i];
        bool enabled = feature_enabled(cpu_env(cpu), feature);
        interp_cpu_report_feature(report, feature->name, enabled, feature->configurable);
        if (enabled) {
            caps.hwcap |= feature->hwcap;
        }
    }
    return caps;
}

static const InterpCPUModel models[] = {
    {
        .name = "la464",
        .init = init_la464,
        .description = "LoongArch v1.0 Linux and programs built for LA464.",
        .system_limit = "LVZ virtualization is unavailable.",
    },
    {
        .name = "la664",
        .init = init_la664,
        .description = "LoongArch v1.1 Linux and programs built for LA664.",
        .system_limit = "LVZ virtualization is unavailable.",
    },
    {0},
};

static const char* const gpr_names[] = {
    "r0/zero",
    "r1/ra",
    "r2/tp",
    "r3/sp",
    "r4/a0",
    "r5/a1",
    "r6/a2",
    "r7/a3",
    "r8/a4",
    "r9/a5",
    "r10/a6",
    "r11/a7",
    "r12/t0",
    "r13/t1",
    "r14/t2",
    "r15/t3",
    "r16/t4",
    "r17/t5",
    "r18/t6",
    "r19/t7",
    "r20/t8",
    "r21",
    "r22/fp",
    "r23/s0",
    "r24/s1",
    "r25/s2",
    "r26/s3",
    "r27/s4",
    "r28/s5",
    "r29/s6",
    "r30/s7",
    "r31/s8",
};

#ifndef CONFIG_USER_ONLY
static void loongarch_timer_rearm(CPUState* cpu, uint64_t now) {
    CPULoongArchState* env = cpu_env(cpu);
    loongarch_timer_update(env, now);
    guest_timer_mod(&cpu->runtime.timer, env->timer_expire);
}

static uint64_t loongarch_timer_idle_deadline(CPUState* cpu, uint64_t now) {
    const CPULoongArchState* env = cpu_env(cpu);
    bool enabled = FIELD_EX64(env->CSR_ECFG, CSR_ECFG, LIE) & (1U << IRQ_TIMER);
    return enabled ? env->timer_expire : UINT64_MAX;
}
#endif

const InterpTarget interp_target = {
    .name = "loongarch64",
    .linux_machine = "loongarch64",
    .elf = {EM_LOONGARCH, ELFCLASS64},
    .word_bits = 64,
    .gpr_count = 32,
    .sp_reg = 3,
    .gpr_names = gpr_names,
    .zero_reg = true,
    .user_clock_hz = LOONGARCH_COUNTER_HZ,
    .options = TARGET_OPTION_PTW,
    .models = models,
    .default_model = "la664",
#ifndef CONFIG_USER_ONLY
    .privilege_names = {[0] = "kern", [3] = "user"},
    .dump_exceptions = loongarch_dump_exceptions,
    .timer = {.name = "tcfg",
              .rearm = loongarch_timer_rearm,
              .idle_deadline = loongarch_timer_idle_deadline},
#endif
    .report_cpu = report_cpu,
    .set_feature = set_feature,
};

static bool trap_has_address(int exception) {
    switch (exception) {
    case EXCCODE_PIL:
    case EXCCODE_PIS:
    case EXCCODE_PIF:
    case EXCCODE_PME:
    case EXCCODE_PNR:
    case EXCCODE_PNX:
    case EXCCODE_PPI:
    case EXCCODE_ADEF:
    case EXCCODE_ADEM:
    case EXCCODE_ALE:
        return true;
    default:
        return false;
    }
}

void interp_cpu_deliver_exception(CPUState* cpu) {
    if (interp_is_core(cpu)) {
        interp_core_trap(cpu, cpu->exception_index, trap_has_address(cpu->exception_index),
                         cpu_env(cpu)->CSR_BADV);
    }
    loongarch_cpu_do_interrupt(cpu);
}

#ifndef CONFIG_USER_ONLY
bool interp_cpu_can_wake(CPUState* cpu) {
    return loongarch_enabled_irqs(cpu_env(cpu)) != 0;
}

bool interp_cpu_deliver_irq(CPUState* cpu) {
    cpu->exception_index = EXCCODE_INT;
    loongarch_cpu_do_interrupt(cpu);
    return true;
}

bool interp_probe_read(CPUState* cpu, uint64_t address, uint64_t* physical) {
    int prot;
    return probe_get_physical_address(cpu_env(cpu), physical, &prot, address, MMU_DATA_LOAD) == 0;
}
#endif
