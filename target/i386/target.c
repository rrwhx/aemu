#include "qemu/osdep.h"
#include "exec/interp-runtime.h"
#include "exec/target.h"
#include "exec/interp-control.h"
#include "cpu.h"
#include "qemu/bswap.h"
#include "interp/xstate.h"
#ifndef CONFIG_USER_ONLY
#include "hw/intc/apic.h"
#endif

enum { X86_GENERIC_SIGNATURE = 0x663 };

void interp_cpu_init(CPUState* cpu) {
    cpu_env(cpu)->flags = 2;
    cpu_env(cpu)->fcw = 0x37f;
    cpu_env(cpu)->mxcsr = 0x1f80;
    cpu_env(cpu)->xcr0 = X86_XSTATE_X87;
    X86CPUConfig* cfg = &cpu_env(cpu)->cfg;
    cfg->cpuid_version = X86_GENERIC_SIGNATURE;
    cfg->features[FEAT_1_EDX] = X86_CPUID_1_EDX;
#ifndef CONFIG_USER_ONLY
    cfg->features[FEAT_1_EDX] |= (1U << 11) | (1U << 16); /* SEP, PAT */
    cpu_env(cpu)->pat = UINT64_C(0x0007040600070406);     /* WB, WT, UC-, UC twice */
#endif
#ifdef TARGET_X86_64
    x86_set_feature(cpu_env(cpu), X86_FEAT_SYSCALL, true);
    x86_set_feature(cpu_env(cpu), X86_FEAT_LM, true);
    x86_set_feature(cpu_env(cpu), X86_FEAT_NX, true);
    memset(cpu_env(cpu)->scaledata, X86_ACE_SCALE_INIT, sizeof(cpu_env(cpu)->scaledata));
#endif
}

#ifndef CONFIG_USER_ONLY
void x86_init_flat_segments(CPUArchState* a, uint16_t cs, uint16_t data) {
#ifdef TARGET_X86_64
    a->long_mode = true;
    a->efer = (1U << 10) | (1U << 8); /* LMA | LME */
#endif
    for (unsigned i = 0; i < 6; i++) {
        a->seg[i].limit = UINT32_MAX;
        a->seg[i].selector = i == S_CS ? cs : data;
        a->seg[i].attr = i == S_CS ? (a->long_mode ? 0xa09b : 0xc09b) : 0xc093;
    }
}

static void x86_init_flat(CPUState* cpu) {
    cpu_env(cpu)->cr[0] = 1; /* Protected mode without paging. */
    x86_init_flat_segments(cpu_env(cpu), 0, 0);
}
#endif

#ifdef TARGET_I386
static const char* const gpr_names[] = {
    "eax",
    "ecx",
    "edx",
    "ebx",
    "esp",
    "ebp",
    "esi",
    "edi",
};
#else
static const char* const gpr_names[] = {
    "rax",
    "rcx",
    "rdx",
    "rbx",
    "rsp",
    "rbp",
    "rsi",
    "rdi",
    "r8",
    "r9",
    "r10",
    "r11",
    "r12",
    "r13",
    "r14",
    "r15",
#ifdef X86_HAVE_APX
    "r16",
    "r17",
    "r18",
    "r19",
    "r20",
    "r21",
    "r22",
    "r23",
    "r24",
    "r25",
    "r26",
    "r27",
    "r28",
    "r29",
    "r30",
    "r31",
#endif
};
#endif

/* Level zero marks fixed features outside the psABI level requirements. */
typedef struct X86ISAFeature {
    const char* name;
    X86Feature feature;
    unsigned level;
} X86ISAFeature;

typedef struct X86Extension {
    const char* name;
    X86Feature feature;
    X86Feature requires;
} X86Extension;

static const X86ISAFeature isa_features[] = {
    {"smep", X86_FEAT_SMEP, 0},
    {"smap", X86_FEAT_SMAP, 0},
#ifdef TARGET_X86_64
    {"la57", X86_FEAT_LA57, 0},
    {"syscall", X86_FEAT_SYSCALL, 0},
    {"lm", X86_FEAT_LM, 0},
#endif
#ifdef CONFIG_USER_ONLY
    {"sse4a", X86_FEAT_SSE4A, 0},
    {"prefetchw", X86_FEAT_PREFETCHW, 0},
    {"3dnowext", X86_FEAT_3DNOWEXT, 0},
    {"3dnow", X86_FEAT_3DNOW, 0},
#endif
    {"nx", X86_FEAT_NX, 0},
    {"sse3", X86_FEAT_SSE3, 2},
    {"ssse3", X86_FEAT_SSSE3, 2},
    {"sse4.1", X86_FEAT_SSE41, 2},
    {"sse4.2", X86_FEAT_SSE42, 2},
    {"popcnt", X86_FEAT_POPCNT, 2},
#ifdef TARGET_X86_64
    {"cx16", X86_FEAT_CX16, 2},
    {"lahf_lm", X86_FEAT_LAHF_LM, 2},
#endif
    {"xsave", X86_FEAT_XSAVE, 3},
    {"avx", X86_FEAT_AVX, 3},
    {"f16c", X86_FEAT_F16C, 3},
    {"fma", X86_FEAT_FMA, 3},
    {"movbe", X86_FEAT_MOVBE, 3},
    {"bmi1", X86_FEAT_BMI1, 3},
    {"avx2", X86_FEAT_AVX2, 3},
    {"bmi2", X86_FEAT_BMI2, 3},
    {"lzcnt", X86_FEAT_LZCNT, 3},
    {"avx512f", X86_FEAT_AVX512F, 4},
    {"avx512dq", X86_FEAT_AVX512DQ, 4},
    {"avx512cd", X86_FEAT_AVX512CD, 4},
    {"avx512bw", X86_FEAT_AVX512BW, 4},
    {"avx512vl", X86_FEAT_AVX512VL, 4},
};

static const X86Extension extensions[] = {
    {"xsaveopt", X86_FEAT_XSAVEOPT, X86_FEAT_XSAVE},
#ifdef X86_HAVE_APX
    {"apx", X86_FEAT_APX, X86_FEAT_AVX2},
#endif
    {"aes", X86_FEAT_AES, 0},
    {"pclmulqdq", X86_FEAT_PCLMULQDQ, 0},
    {"rdrand", X86_FEAT_RDRAND, 0},
    {"rdtscp", X86_FEAT_RDTSCP, 0},
    {"avx-vnni", X86_FEAT_AVX_VNNI, X86_FEAT_AVX2},
    {"avx-vnni-int8", X86_FEAT_AVX_VNNI_INT8, X86_FEAT_AVX2},
    {"avx-vnni-int16", X86_FEAT_AVX_VNNI_INT16, X86_FEAT_AVX2},
    {"avx-ifma", X86_FEAT_AVX_IFMA, X86_FEAT_AVX2},
    {"avx-ne-convert", X86_FEAT_AVX_NE_CONVERT, X86_FEAT_AVX2},
    {"sha512", X86_FEAT_SHA512, X86_FEAT_AVX2},
    {"sm3", X86_FEAT_SM3, X86_FEAT_AVX2},
    {"sm4", X86_FEAT_SM4, X86_FEAT_AVX2},
    {"gfni", X86_FEAT_GFNI, X86_FEAT_SSE41},
    {"vaes", X86_FEAT_VAES, X86_FEAT_AVX2},
    {"vpclmulqdq", X86_FEAT_VPCLMULQDQ, X86_FEAT_AVX2},
    {"movdiri", X86_FEAT_MOVDIRI, 0},
    {"movdir64b", X86_FEAT_MOVDIR64B, 0},
    {"cldemote", X86_FEAT_CLDEMOTE, 0},
    {"serialize", X86_FEAT_SERIALIZE, 0},
    {"rao-int", X86_FEAT_RAO_INT, 0},
    {"waitpkg", X86_FEAT_WAITPKG, 0},
    {"rdpid", X86_FEAT_RDPID, 0},
    {"mpx", X86_FEAT_MPX, X86_FEAT_AVX2},
    {"rdseed", X86_FEAT_RDSEED, 0},
    {"adx", X86_FEAT_ADX, 0},
    {"clflushopt", X86_FEAT_CLFLUSHOPT, 0},
    {"clwb", X86_FEAT_CLWB, 0},
    {"sha-ni", X86_FEAT_SHA, 0},
#ifdef TARGET_X86_64
    {"cmpccxadd", X86_FEAT_CMPCCXADD, 0},
    {"fsgsbase", X86_FEAT_FSGSBASE, 0},
    {"pku", X86_FEAT_PKU, X86_FEAT_AVX2},
    {"user-msr", X86_FEAT_USER_MSR, 0},
    {"uintr", X86_FEAT_UINTR, X86_FEAT_AVX2},
    {"ibt", X86_FEAT_CET_IBT, X86_FEAT_AVX2},
    {"shstk", X86_FEAT_CET_SHSTK, X86_FEAT_AVX2},
    {"movrs", X86_FEAT_MOVRS, 0},
#endif
    {"avx512ifma", X86_FEAT_AVX512IFMA, X86_FEAT_AVX512F},
    {"avx512vbmi", X86_FEAT_AVX512VBMI, X86_FEAT_AVX512F},
    {"avx512vbmi2", X86_FEAT_AVX512VBMI2, X86_FEAT_AVX512F},
    {"avx512vnni", X86_FEAT_AVX512VNNI, X86_FEAT_AVX512F},
    {"avx512bitalg", X86_FEAT_AVX512BITALG, X86_FEAT_AVX512F},
    {"avx512vpopcntdq", X86_FEAT_AVX512VPOPCNTDQ, X86_FEAT_AVX512F},
    {"avx512vp2intersect", X86_FEAT_AVX512VP2INTERSECT, X86_FEAT_AVX512F},
    {"avx512bf16", X86_FEAT_AVX512BF16, X86_FEAT_AVX512F},
    {"avx512fp16", X86_FEAT_AVX512FP16, X86_FEAT_AVX512F},
#ifdef TARGET_X86_64
    {"amx-tile", X86_FEAT_AMX_TILE, X86_FEAT_AVX2},
    {"amx-int8", X86_FEAT_AMX_INT8, X86_FEAT_AVX2},
    {"amx-bf16", X86_FEAT_AMX_BF16, X86_FEAT_AVX2},
    {"amx-fp16", X86_FEAT_AMX_FP16, X86_FEAT_AVX2},
    {"amx-complex", X86_FEAT_AMX_COMPLEX, X86_FEAT_AVX2},
    {"amx-fp8", X86_FEAT_AMX_FP8, X86_FEAT_AVX2},
    {"amx-avx512", X86_FEAT_AMX_AVX512, X86_FEAT_AVX512F},
    {"amx-movrs", X86_FEAT_AMX_MOVRS, X86_FEAT_AVX2},
    {"ace", X86_FEAT_ACE, X86_FEAT_AVX10_2},
#endif
    {"xgetbv1", X86_FEAT_XGETBV1, X86_FEAT_XSAVE},
    {"xsavec", X86_FEAT_XSAVEC, X86_FEAT_XSAVE},
    {"avx10.1", X86_FEAT_AVX10_1, X86_FEAT_AVX512F},
    {"avx10.2", X86_FEAT_AVX10_2, X86_FEAT_AVX512F},
    {"avx10-bmm", X86_FEAT_AVX10_BMM, X86_FEAT_AVX10_1},
    {"avx10-v2-aux", X86_FEAT_AVX10_V2_AUX, X86_FEAT_AVX10_1},
};

static const X86Feature avx10_required[] = {
    X86_FEAT_AVX512IFMA,
    X86_FEAT_AVX512VBMI,
    X86_FEAT_AVX512VBMI2,
    X86_FEAT_AVX512VNNI,
    X86_FEAT_AVX512BITALG,
    X86_FEAT_AVX512VPOPCNTDQ,
    X86_FEAT_AVX512BF16,
    X86_FEAT_AVX512FP16,
};

static const X86Feature amx_extensions[] = {
    X86_FEAT_AMX_INT8,
    X86_FEAT_AMX_BF16,
    X86_FEAT_AMX_FP16,
    X86_FEAT_AMX_COMPLEX,
    X86_FEAT_AMX_FP8,
    X86_FEAT_AMX_MOVRS,
    X86_FEAT_AMX_AVX512,
};

static void set_features(CPUArchState* a, const X86Feature* features, size_t count, bool on) {
    for (size_t i = 0; i < count; i++) {
        x86_set_feature(a, features[i], on);
    }
}

static bool has_amx_extensions(const CPUArchState* a) {
    for (size_t i = 0; i < ARRAY_SIZE(amx_extensions); i++) {
        if (x86_has(a, amx_extensions[i])) {
            return true;
        }
    }
    return false;
}

static unsigned x86_isa_level(const CPUArchState* a) {
    unsigned level = 4;
    for (size_t i = 0; i < ARRAY_SIZE(isa_features); i++) {
        const X86ISAFeature* f = &isa_features[i];
        if (f->level && !x86_has(a, f->feature)) {
            level = MIN(level, f->level - 1);
        }
    }
    return level;
}

static void apply_level(CPUState* cpu, unsigned level) {
    for (size_t i = 0; i < ARRAY_SIZE(isa_features); i++) {
        const X86ISAFeature* f = &isa_features[i];
        if (f->level && f->level <= level) {
            x86_set_feature(cpu_env(cpu), f->feature, true);
        }
    }
}

static void init_generic(CPUState* cpu) {
    X86CPUConfig* cfg = &cpu_env(cpu)->cfg;
    snprintf(cfg->cpuid_model, sizeof(cfg->cpuid_model), "AEMU Virtual CPU (%s)", cpu->model_name);
}

#ifdef TARGET_X86_64
static void init_v2(CPUState* cpu) {
    init_generic(cpu);
    apply_level(cpu, 2);
}

static void init_v3(CPUState* cpu) {
    init_generic(cpu);
    apply_level(cpu, 3);
}

static void init_v4(CPUState* cpu) {
    init_generic(cpu);
    apply_level(cpu, 4);
}
#endif

/* Set both parts of the identity when inheriting another preset's features. */
static void intel_identity(CPUState* cpu, unsigned family, unsigned model, unsigned stepping,
                           const char* brand) {
    X86CPUConfig* cfg = &cpu_env(cpu)->cfg;
    unsigned base = MIN(family, 15);
    cfg->cpuid_version = ((family - base) << 20) | ((model & 0xf0) << 12) |
                         (base << 8) | ((model & 15) << 4) | stepping;
    /* A shorter brand must also replace the tail of the parent string. */
    memset(cfg->cpuid_model, 0, sizeof(cfg->cpuid_model));
    memcpy(cfg->cpuid_model, brand, MIN(strlen(brand), sizeof(cfg->cpuid_model)));
}

static void init_nocona(CPUState* cpu) {
    CPUArchState* a = cpu_env(cpu);
    intel_identity(cpu, 15, 4, 1, "Intel Xeon Processor (Nocona)"); /* E0 */
    x86_set_feature(a, X86_FEAT_NX, true);
    x86_set_feature(a, X86_FEAT_SSE3, true);
#ifdef TARGET_X86_64
    x86_set_feature(a, X86_FEAT_CX16, true);
#endif
}

static void init_penryn(CPUState* cpu) {
    init_nocona(cpu);
    CPUArchState* a = cpu_env(cpu);
    intel_identity(cpu, 6, 23, 3, "Intel Core 2 Duo P9xxx (Penryn Class Core 2)");
    x86_set_feature(a, X86_FEAT_SSSE3, true);
    x86_set_feature(a, X86_FEAT_SSE41, true);
#ifdef TARGET_X86_64
    x86_set_feature(a, X86_FEAT_LAHF_LM, true);
#endif
}

static void init_nehalem(CPUState* cpu) {
    intel_identity(cpu, 6, 26, 3, "Intel Core i7 9xx (Nehalem Class Core i7)");
    x86_set_feature(cpu_env(cpu), X86_FEAT_NX, true);
    apply_level(cpu, 2);
}

static void init_ivybridge(CPUState* cpu) {
    static const X86Feature extra[] = {
        X86_FEAT_XSAVE,
        X86_FEAT_XSAVEOPT,
        X86_FEAT_AVX,
        X86_FEAT_F16C,
        X86_FEAT_SMEP,
        X86_FEAT_AES,
        X86_FEAT_PCLMULQDQ,
        X86_FEAT_RDRAND,
        X86_FEAT_RDTSCP,
#ifdef TARGET_X86_64
        X86_FEAT_FSGSBASE,
#endif
    };
    init_nehalem(cpu);
    intel_identity(cpu, 6, 58, 9, "Intel Xeon E3-12xx v2 (Ivy Bridge)");
    set_features(cpu_env(cpu), extra, ARRAY_SIZE(extra), true);
}

static void init_haswell(CPUState* cpu) {
    init_ivybridge(cpu);
    intel_identity(cpu, 6, 60, 4, "Intel Core Processor (Haswell)");
    apply_level(cpu, 3);
}

static void init_skylake_client(CPUState* cpu) {
    static const X86Feature extra[] = {
        X86_FEAT_SMAP,
        X86_FEAT_XGETBV1,
        X86_FEAT_ADX,
        X86_FEAT_RDSEED,
        X86_FEAT_CLFLUSHOPT,
        X86_FEAT_XSAVEC,
    };
    init_haswell(cpu);
    intel_identity(cpu, 6, 94, 3, "Intel Core Processor (Skylake)");
    set_features(cpu_env(cpu), extra, ARRAY_SIZE(extra), true);
}

static void init_skylake_server(CPUState* cpu) {
    init_skylake_client(cpu);
    intel_identity(cpu, 6, 85, 4, "Intel Xeon Processor (Skylake)");
    apply_level(cpu, 4);
    x86_set_feature(cpu_env(cpu), X86_FEAT_CLWB, true);
#ifdef TARGET_X86_64
    x86_set_feature(cpu_env(cpu), X86_FEAT_PKU, true);
#endif
}

static void init_diamond_rapids(CPUState* cpu) {
    static const X86Feature extra[] = {
        X86_FEAT_AVX10_1,
        X86_FEAT_AVX10_2,
        X86_FEAT_AVX_VNNI,
        X86_FEAT_AVX_VNNI_INT8,
        X86_FEAT_AVX_IFMA,
        X86_FEAT_AVX_NE_CONVERT,
        X86_FEAT_SHA,
        X86_FEAT_GFNI,
        X86_FEAT_VAES,
        X86_FEAT_VPCLMULQDQ,
        X86_FEAT_RDPID,
        X86_FEAT_MOVDIRI,
        X86_FEAT_MOVDIR64B,
        X86_FEAT_CLDEMOTE,
        X86_FEAT_SERIALIZE,
#ifdef TARGET_X86_64
        X86_FEAT_LA57,
        X86_FEAT_AMX_TILE,
        X86_FEAT_CMPCCXADD,
        X86_FEAT_MOVRS,
        X86_FEAT_CET_IBT,
        X86_FEAT_CET_SHSTK,
        X86_FEAT_APX,
#endif
    };
    init_skylake_server(cpu);
    CPUArchState* a = cpu_env(cpu);
    intel_identity(cpu, 0x13, 1, 0, "Intel Xeon Processor (DiamondRapids)");
    set_features(a, extra, ARRAY_SIZE(extra), true);
    set_features(a, avx10_required, ARRAY_SIZE(avx10_required), true);
#ifdef TARGET_X86_64
    set_features(a, amx_extensions, ARRAY_SIZE(amx_extensions), true);
#endif
}

static void init_max(CPUState* cpu) {
    init_generic(cpu);
    static const X86Feature fixed[] = {
        X86_FEAT_NX,
        X86_FEAT_SMEP,
        X86_FEAT_SMAP,
#ifdef TARGET_X86_64
        X86_FEAT_LA57,
#endif
#ifdef CONFIG_USER_ONLY
        X86_FEAT_SSE4A,
        X86_FEAT_PREFETCHW,
        X86_FEAT_3DNOWEXT,
        X86_FEAT_3DNOW,
#endif
    };
    apply_level(cpu, 4);
    set_features(cpu_env(cpu), fixed, ARRAY_SIZE(fixed), true);
    for (size_t i = 0; i < ARRAY_SIZE(extensions); i++) {
        X86Feature feature = extensions[i].feature;
        /* MPX conflicts with APX. Supervisor-managed state remains opt-in. */
        if (feature != X86_FEAT_MPX && feature != X86_FEAT_USER_MSR &&
            feature != X86_FEAT_UINTR && feature != X86_FEAT_CET_IBT &&
            feature != X86_FEAT_CET_SHSTK) {
            x86_set_feature(cpu_env(cpu), feature, true);
        }
    }
}

static const InterpCPUModel models[] = {
#ifdef TARGET_X86_64
    {.name = "x86-64-v1", .init = init_generic, .description = "Baseline 64-bit x86 software and Linux kernels."},
    {.name = "x86-64-v2", .init = init_v2, .description = "64-bit distributions and programs targeting the x86-64-v2 psABI."},
    {.name = "x86-64-v3", .init = init_v3, .description = "64-bit distributions and programs targeting the x86-64-v3 psABI."},
    {.name = "x86-64-v4", .init = init_v4, .description = "64-bit distributions and programs targeting the x86-64-v4 psABI with AVX-512."},
#else
    {.name = "i686", .init = init_generic, .description = "Baseline 32-bit x86 software and Linux kernels."},
#endif
#define INTEL_MODEL(name_, init_, description_) {                                  \
    .name = name_,                                                                 \
    .init = init_,                                                                 \
    .description = description_,                                                   \
    .system_limit = "VMX is unavailable. Model-specific MSR coverage is partial.", \
}
    INTEL_MODEL("Nocona", init_nocona, "First Intel 64 Xeon generation (E0 stepping)."),
    INTEL_MODEL("Penryn", init_penryn, "Core 2 with SSE4.1, before SSE4.2 and POPCNT."),
    INTEL_MODEL("Nehalem", init_nehalem, "Core i7 with SSE4.2 and POPCNT."),
    INTEL_MODEL("IvyBridge", init_ivybridge, "AVX and F16C before AVX2 and FMA."),
    INTEL_MODEL("Haswell", init_haswell, "AVX2, FMA and BMI1/2."),
    INTEL_MODEL("Skylake-Client", init_skylake_client, "Client AVX2 with compacted XSAVE."),
    INTEL_MODEL("Skylake-Server", init_skylake_server, "Xeon with the five base AVX-512 extensions."),
#ifdef TARGET_X86_64
    INTEL_MODEL("DiamondRapids", init_diamond_rapids, "Xeon with AVX10.2, APX and AMX."),
#else
    INTEL_MODEL("DiamondRapids", init_diamond_rapids, "Xeon 32-bit subset with AVX10.2."),
#endif
#undef INTEL_MODEL
    {.name = "max", .init = init_max, .description = "All supported instructions for this execution mode."},
    {0},
};

static bool available(const CPUArchState* a, const X86Extension* ext) {
    return !ext->requires || x86_has(a, ext->requires);
}

void x86_configurable_features(FeatureWordArray mask) {
    memset(mask, 0, sizeof(FeatureWordArray));
    for (size_t i = 0; i < ARRAY_SIZE(extensions); i++) {
        X86Feature f = extensions[i].feature;
        mask[x86_feature_word(f)] |= x86_feature_mask(f);
    }
}

bool interp_cpu_config_valid(const CPUState* cpu) {
    const CPUArchState* a = cpu_env(cpu);
    for (size_t i = 0; i < ARRAY_SIZE(extensions); i++) {
        const X86Extension* ext = &extensions[i];
        if (x86_has(a, ext->feature) && !available(a, ext)) {
            return false;
        }
    }
    if ((x86_has(a, X86_FEAT_APX) && x86_has(a, X86_FEAT_MPX)) ||
        (!x86_has(a, X86_FEAT_AMX_TILE) && (has_amx_extensions(a) || x86_has(a, X86_FEAT_ACE)))) {
        return false;
    }
    if (x86_has(a, X86_FEAT_AVX10_1)) {
        for (size_t i = 0; i < ARRAY_SIZE(avx10_required); i++) {
            if (!x86_has(a, avx10_required[i])) {
                return false;
            }
        }
    } else if (x86_has(a, X86_FEAT_AVX10_2)) {
        return false;
    }
    return true;
}

static unsigned x86_avx10_version(const CPUArchState* a) {
    return x86_has(a, X86_FEAT_AVX10_2) ? 2 : x86_has(a, X86_FEAT_AVX10_1);
}

void x86_cpuid(const CPUArchState* a, unsigned fn, unsigned subleaf, uint32_t regs[4]) {
    const uint32_t* features = a->cfg.features;
    bool xsave = x86_has(a, X86_FEAT_XSAVE);
    unsigned avx10 = x86_avx10_version(a);
    bool leaf7_1 = features[FEAT_7_1_EAX] || features[FEAT_7_1_ECX] ||
                   features[FEAT_7_1_EDX] || x86_has(a, X86_FEAT_UINTR);
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    switch (fn) {
    case 0:
    case 0x80000000:
        if (fn) {
            eax = 0x80000008U;
        } else if (x86_has(a, X86_FEAT_APX)) {
            eax = 0x29;
        } else if (avx10) {
            eax = 0x24;
        } else if (x86_has(a, X86_FEAT_AMX_TILE)) {
            eax = 0x1e;
        } else if (xsave) {
            eax = 0xd;
        } else {
            eax = (leaf7_1 || features[FEAT_7_0_EBX] || features[FEAT_7_0_ECX] ||
                   features[FEAT_7_0_EDX])
                      ? 7
                      : 2;
        }
        ebx = 0x756e6547;
        edx = 0x49656e69;
        ecx = 0x6c65746e;
        break;
    case 1:
        eax = a->cfg.cpuid_version;
        ebx = 8 << 8;
        ecx = features[FEAT_1_ECX];
        edx = features[FEAT_1_EDX];
#ifndef CONFIG_USER_ONLY
        if (a->apic && (a->apic_base & APIC_MSR_ENABLE)) {
            edx |= 1U << 9;
        }
#endif
        if (xsave && (a->cr[4] & X86_CR4_OSXSAVE)) {
            ecx |= 1U << 27;
        }
        break;
    case 2:
        /* One descriptor read: 32 KiB L1D, 32 KiB L1I, and 2 MiB L2. */
        eax = 1;
        edx = 0x007d302c;
        break;
    case 7:
        if (!subleaf) {
            eax = leaf7_1;
            ebx = features[FEAT_7_0_EBX];
            ecx = features[FEAT_7_0_ECX];
            edx = features[FEAT_7_0_EDX];
            if (x86_has(a, X86_FEAT_PKU) && (a->cr[4] & X86_CR4_PKE)) {
                ecx |= 1U << 4; /* OSPKE */
            }
            if (x86_has(a, X86_FEAT_USER_MSR)) {
                edx |= 1U << 29; /* IA32_ARCH_CAPABILITIES */
            }
        } else if (subleaf == 1) {
            eax = features[FEAT_7_1_EAX];
            ecx = features[FEAT_7_1_ECX];
            edx = features[FEAT_7_1_EDX];
            if (x86_has(a, X86_FEAT_UINTR)) {
                edx |= 1U << 17; /* UIRET_UIF */
            }
        }
        break;
    case 0xd:
        if (xsave && !subleaf) {
            eax = x86_supported_xcr0(a);
            ebx = x86_xsave_size(a->xcr0);
            ecx = x86_xsave_size(eax);
        } else if (xsave && subleaf == 1) {
            eax = features[FEAT_XSAVE];
            if (x86_has_xsavec(a)) {
                eax |= 1U << 1;
#ifdef TARGET_X86_64
                ebx = x86_xsave_compact_size(a->xcr0 | a->xss);
#else
                ebx = x86_xsave_compact_size(a->xcr0);
#endif
            }
            if (x86_has_xsaves(a)) {
                eax |= 1U << 3;
                ecx = x86_supported_xss(a);
            }
#ifdef TARGET_X86_64
            if (x86_xfd_supported(a)) {
                eax |= 1U << 4;
            }
#endif
        } else if (xsave && subleaf < 32 && ((x86_supported_xcr0(a) | x86_supported_xss(a)) & (1U << subleaf))) {
            X86XSaveComponent layout = x86_xsave_component(subleaf);
            eax = layout.size;
            ebx = layout.offset;
            ecx = layout.align64 ? 1U << 1 : 0;
            ecx |= (x86_supported_xss(a) >> subleaf) & 1;
#ifdef TARGET_X86_64
            if ((1U << subleaf) & x86_xfd_supported(a)) {
                ecx |= 1U << 2;
            }
#endif
        }
        break;
#ifdef TARGET_X86_64
    case 0x1d:
        if (x86_has(a, X86_FEAT_AMX_TILE)) {
            if (subleaf == 0) {
                eax = x86_has(a, X86_FEAT_ACE) ? 2 : 1;
            } else if (subleaf == 1) {
                eax = sizeof(a->tile) | (sizeof(a->tile[0]) << 16);
                ebx = X86_AMX_ROW_BYTES | (X86_AMX_TILES << 16);
                ecx = X86_AMX_ROWS;
            } else if (subleaf == 2 && x86_has(a, X86_FEAT_ACE)) {
                eax = 1; /* ACE_VSN */
            }
        }
        break;
    case 0x1e:
        if (x86_has(a, X86_FEAT_AMX_TILE)) {
            if (!subleaf) {
                eax = has_amx_extensions(a);
                ebx = X86_AMX_ROWS | (X86_AMX_ROW_BYTES << 8);
            } else if (subleaf == 1) {
                eax = features[FEAT_1E_1_EAX] |
                      (x86_has(a, X86_FEAT_AMX_INT8) ? 1U << 0 : 0) |
                      (x86_has(a, X86_FEAT_AMX_BF16) ? 1U << 1 : 0) |
                      (x86_has(a, X86_FEAT_AMX_COMPLEX) ? 1U << 2 : 0) |
                      (x86_has(a, X86_FEAT_AMX_FP16) ? 1U << 3 : 0);
            }
        }
        break;
#endif
#ifdef X86_HAVE_APX
    case 0x29:
        if (x86_has(a, X86_FEAT_APX) && !subleaf) {
            ebx = 1; /* APX new instructions, new destinations and no-flags forms. */
        }
        break;
#endif
    case 0x80000001:
        ecx = features[FEAT_8000_0001_ECX];
        edx = features[FEAT_8000_0001_EDX];
        break;
    case 0x24:
        if (avx10 && !subleaf) {
            eax = features[FEAT_24_1_ECX] != 0;
            ebx = avx10 | (7U << 16);
        } else if (avx10 && subleaf == 1) {
            ecx = features[FEAT_24_1_ECX];
        }
        break;
    case 0x80000002:
    case 0x80000003:
    case 0x80000004: {
        /* Brand words use EAX, EBX, ECX, EDX order, independent of ECX input. */
        const char* p = a->cfg.cpuid_model + (fn - 0x80000002) * 16;
        eax = ldl_le_p(p);
        ebx = ldl_le_p(p + 4);
        ecx = ldl_le_p(p + 8);
        edx = ldl_le_p(p + 12);
        break;
    }
    case 0x80000008:
#ifdef TARGET_X86_64
        eax = X86_PHYS_ADDR_BITS | ((x86_has(a, X86_FEAT_LA57) ? 57 : 48) << 8);
#else
        eax = X86_PHYS_ADDR_BITS | (32 << 8);
#endif
        break;
    }
    regs[R_AX] = eax;
    regs[R_BX] = ebx;
    regs[R_CX] = ecx;
    regs[R_DX] = edx;
}

static InterpHWCaps x86_report_cpu(const CPUState* cpu, InterpCPUReport* report) {
    static const struct {
        const char* name;
        unsigned bit;
    } leaf1_edx[] = {
        {"x87", 0},
        {"pse", 3},
        {"tsc", 4},
        {"msr", 5},
        {"pae", 6},
        {"cx8", 8},
        {"pge", 13},
        {"cmov", 15},
#ifndef CONFIG_USER_ONLY
        {"apic", 9},
        {"sep", 11},
#endif
        {"clflush", 19},
        {"mmx", 23},
        {"fxsr", 24},
        {"sse", 25},
        {"sse2", 26},
    };
    const CPUArchState* arch = cpu_env(cpu);
    uint32_t version[4];
    x86_cpuid(arch, 1, 0, version);
    InterpHWCaps caps = {.hwcap = version[R_DX]};
    if (!report) {
        return caps;
    }
    for (size_t i = 0; i < ARRAY_SIZE(leaf1_edx); i++) {
        bool enabled = version[R_DX] & (1U << leaf1_edx[i].bit);
        interp_cpu_report_feature(report, leaf1_edx[i].name, enabled, false);
    }
    unsigned level = x86_isa_level(arch);
    if (arch->cfg.cpuid_version != X86_GENERIC_SIGNATURE) {
#ifdef TARGET_X86_64
#define LEVEL_NAME(n) "x86-64-v" #n
#else
#define LEVEL_NAME(n) "x86-64-v" #n " (32-bit subset)"
#endif
        static const char* const levels[] = {
            LEVEL_NAME(1),
            LEVEL_NAME(2),
            LEVEL_NAME(3),
            LEVEL_NAME(4),
        };
#undef LEVEL_NAME
        interp_cpu_report_level(report, levels[level - 1]);
    }
    for (size_t i = 0; i < ARRAY_SIZE(isa_features); i++) {
        const X86ISAFeature* f = &isa_features[i];
        interp_cpu_report_isa_feature(report, f->name, x86_has(arch, f->feature),
                                      f->level && f->level <= level);
    }
    for (size_t i = 0; i < ARRAY_SIZE(extensions); i++) {
        const X86Extension* ext = &extensions[i];
        bool configurable = available(arch, ext);
        if (ext->feature == X86_FEAT_XSAVEC) {
            /* Supervisor state implies both compact and supervisor saves. */
            interp_cpu_report_feature(report, ext->name, x86_has_xsavec(arch), configurable);
            interp_cpu_report_feature(report, "xsaves", x86_has_xsaves(arch), false);
        } else {
            interp_cpu_report_feature(report, ext->name, x86_has(arch, ext->feature), configurable);
        }
    }
    return caps;
}

static bool feature_in(const X86Feature* features, size_t count, X86Feature feature) {
    for (size_t i = 0; i < count; i++) {
        if (features[i] == feature) {
            return true;
        }
    }
    return false;
}

static bool x86_set_feature_option(CPUState* cpu, const char* name, bool enabled,
                                   InterpCPUError* error) {
    CPUArchState* a = cpu_env(cpu);
    const X86Extension* ext = NULL;
    for (size_t i = 0; i < ARRAY_SIZE(extensions); i++) {
        if (!strcmp(name, extensions[i].name)) {
            ext = &extensions[i];
            break;
        }
    }
    if (!ext) {
        return interp_cpu_error(error, "unknown %s CPU feature '%s'", interp_target.name, name);
    }
    if (enabled && !available(a, ext)) {
        const char* requirement;
        switch (ext->requires) {
        case X86_FEAT_SSE41:
            requirement = "SSE4.1";
            break;
        case X86_FEAT_XSAVE:
            requirement = "XSAVE";
            break;
        case X86_FEAT_AVX512F:
            requirement = "an AVX-512 CPU model";
            break;
        case X86_FEAT_AVX10_1:
            requirement = "an enabled AVX10 profile";
            break;
        case X86_FEAT_AVX10_2:
            requirement = "an enabled AVX10.2 profile";
            break;
        default:
            requirement = "AVX2";
            break;
        }
        return interp_cpu_error(error, "%s requires %s", name, requirement);
    }
    X86Feature f = ext->feature;
    if (enabled && f == X86_FEAT_APX && x86_has(a, X86_FEAT_MPX)) {
        return interp_cpu_error(error, "APX and MPX share XSAVE offsets and cannot be combined");
    }
    if (enabled && f == X86_FEAT_MPX && x86_has(a, X86_FEAT_APX)) {
        return interp_cpu_error(error, "MPX requires disabling APX first with -apx");
    }
    if (enabled && (f == X86_FEAT_ACE || feature_in(amx_extensions, ARRAY_SIZE(amx_extensions), f))) {
        x86_set_feature(a, X86_FEAT_AMX_TILE, true);
    } else if (!enabled && f == X86_FEAT_AMX_TILE) {
        set_features(a, amx_extensions, ARRAY_SIZE(amx_extensions), false);
        x86_set_feature(a, X86_FEAT_ACE, false);
    }
    if (enabled && (f == X86_FEAT_AVX10_1 || f == X86_FEAT_AVX10_2)) {
        set_features(a, avx10_required, ARRAY_SIZE(avx10_required), true);
        x86_set_feature(a, X86_FEAT_AVX10_1, true);
    } else if (!enabled && (f == X86_FEAT_AVX10_1 ||
                            feature_in(avx10_required, ARRAY_SIZE(avx10_required), f))) {
        x86_set_feature(a, X86_FEAT_AVX10_1, false);
        x86_set_feature(a, X86_FEAT_AVX10_2, false);
        x86_set_feature(a, X86_FEAT_AVX10_BMM, false);
        x86_set_feature(a, X86_FEAT_AVX10_V2_AUX, false);
        x86_set_feature(a, X86_FEAT_ACE, false);
    } else if (!enabled && f == X86_FEAT_AVX10_2) {
        x86_set_feature(a, X86_FEAT_ACE, false);
    }
    x86_set_feature(a, f, enabled);
    return true;
}

const InterpTarget interp_target = {
#ifndef CONFIG_USER_ONLY
    .init_flat = x86_init_flat,
#endif
    .privilege_names = {"ring0", "ring1", "ring2", "ring3"},
#ifdef TARGET_I386
    .name = "i386",
    .linux_machine = "i686",
    .elf = {EM_386, ELFCLASS32},
    .word_bits = 32,
    .user_stack_top = UINT64_C(0xc0000000),
#else
    .name = "x86_64",
    .linux_machine = "x86_64",
    .elf = {EM_X86_64, ELFCLASS64},
    .word_bits = 64,
#endif
    .models = models,
    .default_model = "Haswell",
    .report_cpu = x86_report_cpu,
    .set_feature = x86_set_feature_option,
    .gpr_count = sizeof(gpr_names) / sizeof(gpr_names[0]),
    .gpr_names = gpr_names,
    .sp_reg = R_SP,
    .user_clock_hz = 1000000000,
};
