#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "exec/target.h"
#include "exec/interp-control.h"
#include "exec/interp-runtime.h"
#include "cpu.h"
#include "timer.h"

#ifndef CONFIG_USER_ONLY
static void arm_timer_rearm(CPUState* cpu, uint64_t now) {
    uint64_t deadline = UINT64_MAX;
    for (unsigned i = 0; i < ARRAY_SIZE(ARM_CPU(cpu)->timer_output); i++) {
        IRQState* line = &ARM_CPU(cpu)->timer_output[i];
        if (line->handler) {
            GuestTimerSample sample = arm_timer_output(cpu_env(cpu), i, now);
            qemu_set_irq(line, sample.asserted);
            if (sample.delay != UINT64_MAX) {
                deadline = MIN(deadline, exec_icount_after(now, sample.delay));
            }
        }
    }
    guest_timer_mod(&cpu->runtime.timer, deadline);
}

void aarch64_connect_timers(CPUState* cpu, IRQState physical, IRQState virtual) {
    ARM_CPU(cpu)->timer_output[0] = physical;
    ARM_CPU(cpu)->timer_output[1] = virtual;
    interp_cpu_timer_rearm(cpu);
}
#endif

void interp_cpu_init(CPUState* cpu) {
#ifndef CONFIG_USER_ONLY
    cpu_env(cpu)->pstate = 0x3c5; /* EL1h, interrupts masked. */
#endif
}

static const char* const gpr_names[32] = {[31] = "sp"};

/* Cache geometry uses the formats of the modeled CCSIDR_EL1 registers. */
#define CCSIDR(ways, sets, policies) \
    ((UINT32_C(policies) << 28) | (UINT32_C(sets) - 1) << 13 | (UINT32_C(ways) - 1) << 3 | 2)

#define CCIDX(ways, sets) (((uint64_t)(sets) - 1) << 32 | ((ways) - 1) << 3 | 2)

/* Implemented fields of ID_AA64ZFR0_EL1, including those visible when
 * streaming SVE is available on its own. */
#define ZFR0_STREAMING                                                 \
    ((UINT64_C(3) << A64_ZFR_AES) | (UINT64_C(1) << A64_ZFR_BITPERM) | \
     (UINT64_C(2) << A64_ZFR_BF16) | (UINT64_C(1) << A64_ZFR_SHA3) |   \
     (UINT64_C(1) << A64_ZFR_I8MM))

/* Model only the ID fields implemented by the interpreter. EL0 receives
 * a Linux-filtered view of these same registers in a64_read_id(). */
static void arm_v8(ARMISARegisters* id) {
    SET_IDREG(id, ID_AA64PFR0, 0x11);     /* AArch64 EL0 and EL1 */
    SET_IDREG(id, ID_AA64ISAR0, 0x11120); /* CRC32, SHA2, SHA1, AES, PMULL */
    SET_IDREG(id, ID_AA64MMFR0, 0x00100002);
}

static void arm_v82(ARMISARegisters* id) {
    arm_v8(id);
    FIELD_DP64_IDREG(id, ID_AA64ISAR0, ATOMIC, 2);
    FIELD_DP64_IDREG(id, ID_AA64ISAR0, RDM, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR0, DP, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, LRCPC, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, DPB, 1);
    FIELD_DP64_IDREG(id, ID_AA64PFR0, FP, 1);
    FIELD_DP64_IDREG(id, ID_AA64PFR0, ADVSIMD, 1);
    FIELD_DP64_IDREG(id, ID_AA64PFR1, SSBS, 1);
    FIELD_DP64_IDREG(id, ID_AA64MMFR1, PAN, 1);
    FIELD_DP64_IDREG(id, ID_AA64MMFR2, UAO, 1);
}

static void neoverse_n1(ARMISARegisters* id) {
    arm_v82(id);
    FIELD_DP64_IDREG(id, ID_AA64PFR1, SSBS, 2);
}

static void arm_sve_base(ARMISARegisters* id) {
    neoverse_n1(id);
    FIELD_DP64_IDREG(id, ID_AA64ISAR0, SHA2, 2);
    FIELD_DP64_IDREG(id, ID_AA64ISAR0, SHA3, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR0, SM3, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR0, SM4, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR0, FHM, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR0, TS, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, API, 3);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, GPI, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, JSCVT, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, FCMA, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, LRCPC, 2);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, I8MM, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, DPB, 2);
    FIELD_DP64_IDREG(id, ID_AA64PFR0, SVE, 1);
    FIELD_DP64_IDREG(id, ID_AA64PFR0, DIT, 1);
    FIELD_DP64_IDREG(id, ID_AA64MMFR2, AT, 1);
}

static void neoverse_v1(ARMISARegisters* id) {
    arm_sve_base(id);
    FIELD_DP64_IDREG(id, ID_AA64ISAR0, RNDR, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, DGH, 1);
    SET_IDREG(id, ID_AA64ZFR0, UINT64_C(0x0000100000100000));
}

static void arm_modern(ARMISARegisters* id) {
    arm_sve_base(id);
    FIELD_DP64_IDREG(id, ID_AA64ISAR0, TS, 2);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, API, 5);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, BF16, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, FRINTTS, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, SB, 1);
    FIELD_DP64_IDREG(id, ID_AA64PFR1, BT, 1);
    FIELD_DP64_IDREG(id, ID_AA64PFR1, MTE, 1); /* Instructions only */
}

static void cortex_a710(ARMISARegisters* id) {
    arm_modern(id);
    SET_IDREG(id, ID_AA64ZFR0, UINT64_C(0x0000110100110021));
}

static void neoverse_n2(ARMISARegisters* id) {
    cortex_a710(id);
    FIELD_DP64_IDREG(id, ID_AA64ISAR0, RNDR, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, DGH, 1);
}

static void max_v8(ARMISARegisters* id) {
    arm_modern(id);
    FIELD_DP64_IDREG(id, ID_AA64ISAR0, RNDR, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, DGH, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, API, 0);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, GPI, 0);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, APA, 5);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, GPA, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, BF16, 2);
    FIELD_DP64_IDREG(id, ID_AA64ISAR2, MOPS, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR2, BC, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR2, CSSC, 1);
    FIELD_DP64_IDREG(id, ID_AA64MMFR1, LO, 1);
#ifdef CONFIG_USER_ONLY
    FIELD_DP64_IDREG(id, ID_AA64ISAR1, XS, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR2, WFXT, 2);
#endif
    SET_IDREG(id, ID_AA64ZFR0, UINT64_C(0x0110100000200000)); /* SVE, EBF16, I8MM, F32/64MM */
}

static void max_v9(ARMISARegisters* id) {
    max_v8(id);
#ifdef CONFIG_USER_ONLY
    FIELD_DP64_IDREG(id, ID_AA64ISAR0, ATOMIC, 3);
    FIELD_DP64_IDREG(id, ID_AA64PFR1, GCS, 1);
#endif
    FIELD_DP64_IDREG(id, ID_AA64ISAR2, CSSC, 2);
    FIELD_DP64_IDREG(id, ID_AA64ISAR2, LUT, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR3, FAMINMAX, 1);
    FIELD_DP64_IDREG(id, ID_AA64ISAR3, FPRCVT, 1);
    FIELD_DP64_IDREG(id, ID_AA64PFR1, SME, 2);
    FIELD_DP64_IDREG(id, ID_AA64PFR2, FPMR, 1);
    SET_IDREG(id, ID_AA64FPFR0, 0xfc000003);
    SET_IDREG(id, ID_AA64ZFR0, UINT64_C(0x0110110102210033));
}

typedef struct A64ScalarExtension {
    const char* name;
    bool (*present)(const ARMISARegisters*);
    uint64_t hwcap, hwcap2;
    bool configurable;
} A64ScalarExtension;

static const A64ScalarExtension scalar_extensions[] = {
    {"gcs", isar_feature_aa64_gcs, BIT_ULL(32), 0},
    {"mte-insn", isar_feature_aa64_mte_insns, 0, 0},
    {"bti", isar_feature_aa64_bti, 0, BIT_ULL(17), true},
    {"pauth", isar_feature_aa64_pauth, 0, 0, true},
    {"paca", isar_feature_aa64_pauth, BIT_ULL(30), 0},
    {"pacg", isar_feature_aa64_pauth, BIT_ULL(31), 0},
    {"crc32", isar_feature_aa64_crc32, BIT_ULL(7), 0},
    {"aes", isar_feature_aa64_aes, BIT_ULL(3), 0},
    {"pmull", isar_feature_aa64_pmull, BIT_ULL(4), 0},
    {"sha1", isar_feature_aa64_sha1, BIT_ULL(5), 0},
    {"sha2", isar_feature_aa64_sha256, BIT_ULL(6), 0},
    {"lse", isar_feature_aa64_lse, BIT_ULL(8), 0},
    {"fp16", isar_feature_aa64_fp16, BIT_ULL(9) | BIT_ULL(10), 0},
    {"rdm", isar_feature_aa64_rdm, BIT_ULL(12), 0},
    {"dotprod", isar_feature_aa64_dotprod, BIT_ULL(20), 0},
    {"lrcpc", isar_feature_aa64_rcpc, BIT_ULL(15), 0},
    {"cssc", isar_feature_aa64_cssc, 0, BIT_ULL(34)},
    {"flagm", isar_feature_aa64_flagm, BIT_ULL(27), 0},
    {"flagm2", isar_feature_aa64_flagm2, 0, BIT_ULL(7)},
    {"sb", isar_feature_aa64_sb, BIT_ULL(29), 0},
    {"hbc", isar_feature_aa64_hbc, 0, BIT_ULL(44)},
    {"dit", isar_feature_aa64_dit, BIT_ULL(24), 0},
    {"cmpbr", isar_feature_aa64_cmpbr, BIT_ULL(33), 0},
    {"xs", isar_feature_aa64_xs, 0, 0},
    {"wfxt", isar_feature_aa64_wfxt, 0, BIT_ULL(31)},
    {"sha512", isar_feature_aa64_sha512, BIT_ULL(21), 0},
    {"sha3", isar_feature_aa64_sha3, BIT_ULL(17), 0},
    {"sm3", isar_feature_aa64_sm3, BIT_ULL(18), 0},
    {"sm4", isar_feature_aa64_sm4, BIT_ULL(19), 0},
    {"lse2", isar_feature_aa64_lse2, BIT_ULL(25), 0},
    {"lse128", isar_feature_aa64_lse128, 0, BIT_ULL(47)},
    {"lrcpc2", isar_feature_aa64_rcpc2, BIT_ULL(26), 0},
    {"lor", isar_feature_aa64_lor, 0, 0},
    {"i8mm", isar_feature_aa64_i8mm, 0, BIT_ULL(13)},
    {"jscvt", isar_feature_aa64_jscvt, BIT_ULL(13), 0},
    {"frintts", isar_feature_aa64_frintts, 0, BIT_ULL(8)},
    {"fcma", isar_feature_aa64_fcma, BIT_ULL(14), 0},
    {"fhm", isar_feature_aa64_fhm, BIT_ULL(23), 0},
    {"bf16", isar_feature_aa64_bf16, 0, BIT_ULL(14)},
    {"ebf16", isar_feature_aa64_ebf16, 0, BIT_ULL(32)},
    {"mops", isar_feature_aa64_mops, 0, BIT_ULL(43)},
    {"rng", isar_feature_aa64_rng, 0, BIT_ULL(16)},
    {"ssbs", isar_feature_aa64_ssbs, 0, 0},
    {"ssbs2", isar_feature_aa64_ssbs2, 0, 0},
    {"dgh", isar_feature_aa64_dgh, 0, BIT_ULL(15)},
    {"dcpop", isar_feature_aa64_dcpop, BIT_ULL(16), 0},
    {"dcpodp", isar_feature_aa64_dcpodp, 0, BIT_ULL(0)},
    {"lut", isar_feature_aa64_lut, 0, BIT_ULL(49)},
    {"faminmax", isar_feature_aa64_faminmax, 0, BIT_ULL(50)},
    {"fprcvt", isar_feature_aa64_fprcvt, BIT_ULL(34), 0},
    {"fpmr", isar_feature_aa64_fpmr, 0, BIT_ULL(48)},
    {"f8cvt", isar_feature_aa64_f8cvt, 0, BIT_ULL(51)},
    {"f8fma", isar_feature_aa64_f8fma, 0, BIT_ULL(52)},
    {"f8dp2", isar_feature_aa64_f8dp, 0, BIT_ULL(53)},
    {"f8dp4", isar_feature_aa64_f8dp4, 0, BIT_ULL(54)},
    {"f8mm4", isar_feature_aa64_f8mm, BIT_ULL(35), 0},
    {"f8mm8", isar_feature_aa64_f8mm8, BIT_ULL(36), 0},
    {"f8e4m3", isar_feature_aa64_f8e4m3, 0, BIT_ULL(55)},
    {"f8e5m2", isar_feature_aa64_f8e5m2, 0, BIT_ULL(56)},
};

/* Each extension is described by its minimum ZFR0 field and Linux HWCAP bit. */
static const struct {
    const char* name;
    A64ZFRField field;
    unsigned level;
    uint64_t hwcap, hwcap2;
} sve_extensions[] = {
    {"sve2", A64_ZFR_SVEVER, 1, 0, BIT_ULL(1)},
    {"sve2p1", A64_ZFR_SVEVER, 2, 0, BIT_ULL(36)},
    {"sve2p2", A64_ZFR_SVEVER, 3, BIT_ULL(41), 0},
    {"sve_aes", A64_ZFR_AES, 1, 0, BIT_ULL(2)},
    {"sve_pmull", A64_ZFR_AES, 2, 0, BIT_ULL(3)},
    {"sve_aes2", A64_ZFR_AES, 3, BIT_ULL(39), 0},
    {"sve_bitperm", A64_ZFR_BITPERM, 1, 0, BIT_ULL(4)},
    {"sve_bf16", A64_ZFR_BF16, 1, 0, BIT_ULL(12)},
    {"sve_ebf16", A64_ZFR_BF16, 2, 0, 0},
    {"sve_b16b16", A64_ZFR_B16B16, 1, 0, BIT_ULL(45)},
    {"sve_bfscale", A64_ZFR_B16B16, 2, BIT_ULL(40), 0},
    {"sve_sha3", A64_ZFR_SHA3, 1, 0, BIT_ULL(5)},
    {"sve_sm4", A64_ZFR_SM4, 1, 0, BIT_ULL(6)},
    {"sve_i8mm", A64_ZFR_I8MM, 1, 0, BIT_ULL(9)},
    {"sve_f32mm", A64_ZFR_F32MM, 1, 0, BIT_ULL(10)},
    {"sve_f64mm", A64_ZFR_F64MM, 1, 0, BIT_ULL(11)},
};

static bool sve_extension_enabled(const CPUArchState* a, unsigned i) {
    /* Linux exposes the vector BF16 and matrix HWCAPs only with ordinary SVE. */
    A64ZFRField field = sve_extensions[i].field;
    if (!cpu_isar_feature(aa64_sve, a) && (field == A64_ZFR_BF16 || field == A64_ZFR_I8MM)) {
        return false;
    }
    return extract64(GET_IDREG(&a->cfg.isar, ID_AA64ZFR0), field, 4) >= sve_extensions[i].level;
}

/* One row per advertised extension. Linux HWCAP bits and the filtered
 * EL0 SMFR0 view have different coverage. FA64 also requires ordinary SVE. */
typedef struct A64SMEExtension {
    const char* name;
    uint64_t smfr0, hwcap, hwcap2;
    bool needs_sve;
} A64SMEExtension;

static const A64SMEExtension sme_extensions[] = {
    {"sme2", BIT_ULL(56), 0, BIT_ULL(37)},
    {"sme2p1", UINT64_C(2) << 56, 0, BIT_ULL(38)},
    {"sme2p2", UINT64_C(3) << 56, BIT_ULL(42), 0},
    {"sme_i16i64", UINT64_C(15) << 52, 0, BIT_ULL(24)},
    {"sme_i16i32", UINT64_C(5) << 44, 0, BIT_ULL(39)},
    {"sme_i8i32", UINT64_C(15) << 36, 0, BIT_ULL(26)},
    {"sme_bi32i32", BIT_ULL(33), 0, BIT_ULL(40)},
    {"sme_f64f64", BIT_ULL(48), 0, BIT_ULL(25)},
    {"sme_f32f32", BIT_ULL(32), 0, BIT_ULL(29)},
    {"sme_f16f32", BIT_ULL(35), 0, BIT_ULL(27)},
    {"sme_b16f32", BIT_ULL(34), 0, BIT_ULL(28)},
    {"sme_f16f16", BIT_ULL(42), 0, BIT_ULL(42)},
    {"sme_b16b16", BIT_ULL(43), 0, BIT_ULL(41)},
    {"sme_lutv2", 0, 0, BIT_ULL(57)},
    {"sme_f8f16", 0, 0, BIT_ULL(58)},
    {"sme_f8f32", 0, 0, BIT_ULL(59)},
    {"sme_sf8fma", 0, 0, BIT_ULL(60)},
    {"sme_sf8dp4", 0, 0, BIT_ULL(61)},
    {"sme_sf8dp2", 0, 0, BIT_ULL(62)},
    {"sme_sbitperm", 0, BIT_ULL(43), 0},
    {"sme_aes", 0, BIT_ULL(44), 0},
    {"sme_sfexpa", 0, BIT_ULL(45), 0},
    {"sme_stmop", 0, BIT_ULL(46), 0},
    {"sme_smop4", 0, BIT_ULL(47), 0},
    {"sme_fa64", BIT_ULL(63), 0, BIT_ULL(30), true},
};

#define VQ(n) (1U << ((n) - 1))

/* Build effective ID registers from a preset and the four supported switches.
 * This also validates untrusted options before restoring any vector state. */
bool a64_configure_isa(ARMCPUConfig* cfg, const ARMISAOptions* options) {
    ARMISARegisters id = {0};
    cfg->model->init_isar(&id);
    ARMISAOptions supported = a64_isa_options(&id);
    if (!options) {
        options = &supported;
    } else if ((options->sve && !supported.sve) || (options->sme && !supported.sme) ||
               (options->pauth && !supported.pauth) || (options->bti && !supported.bti)) {
        return false;
    }
    if (!options->sve) {
        FIELD_DP64_IDREG(&id, ID_AA64PFR0, SVE, 0);
        SET_IDREG(&id, ID_AA64ZFR0, options->sme ? ZFR0_STREAMING : 0);
    } else if (!(cfg->sve_vq & VQ(2))) {
        /* F64MM requires support for 256-bit vectors, regardless of ZCR. */
        FIELD_DP64_IDREG(&id, ID_AA64ZFR0, F64MM, 0);
    }
    if (!options->sme) {
        FIELD_DP64_IDREG(&id, ID_AA64PFR1, SME, 0);
    } else {
        uint64_t smfr0 = 0;
        for (size_t i = 0; i < ARRAY_SIZE(sme_extensions); i++) {
            if (!sme_extensions[i].needs_sve || options->sve) {
                smfr0 |= sme_extensions[i].smfr0;
            }
        }
        SET_IDREG(&id, ID_AA64SMFR0, smfr0);
    }
    if (!options->pauth) {
        FIELD_DP64_IDREG(&id, ID_AA64ISAR1, APA, 0);
        FIELD_DP64_IDREG(&id, ID_AA64ISAR1, API, 0);
        FIELD_DP64_IDREG(&id, ID_AA64ISAR1, GPA, 0);
        FIELD_DP64_IDREG(&id, ID_AA64ISAR1, GPI, 0);
    }
    if (!options->bti) {
        FIELD_DP64_IDREG(&id, ID_AA64PFR1, BT, 0);
    }
#ifndef CONFIG_USER_ONLY
    FIELD_DP64_IDREG(&id, ID_AA64MMFR2, CCIDX, cfg->model->ccidx);
#endif
    cfg->isar = id;
    return true;
}

static void reset_vector_lengths(CPUArchState* a) {
#ifdef CONFIG_USER_ONLY
    unsigned initial = A64_SVE_DEFAULT_VL;
#else
    unsigned initial = 16; /* ZCR_EL1.LEN resets to zero. */
    a->zcr_el1 = 0;
#endif
    a->sve_vl = cpu_isar_feature(aa64_sve, a) ? a64_select_vl(a->cfg.sve_vq, initial) : 0;
    a->sme_vl = cpu_isar_feature(aa64_sme, a)
                    ? a64_select_vl(a->cfg.sme_vq, A64_SME_DEFAULT_VL)
                    : 0;
    a->smcr = a->sme_vl ? a->sme_vl / 16 - 1 : 0;
#ifdef CONFIG_USER_ONLY
    a->smcr |= (a->sve_vl && a->sme_vl ? 1U << 31 : 0) | (1U << 30);
#endif
}

static void init_model(CPUArchState* a, const A64CPUInfo* model) {
    ARMCPUConfig* cfg = &a->cfg;
    cfg->model = model;
    cfg->sve_vq = model->sve_vq;
    cfg->sme_vq = model->sme_vq;
    a64_configure_isa(cfg, NULL);
    reset_vector_lengths(a);
}

#define SME_VQ_MAP (VQ(1) | VQ(2) | VQ(4) | VQ(8) | VQ(16))
#ifdef CONFIG_USER_ONLY
#define CACHE(...)
#define CACHE_CCIDX(...)
#define COMPATIBLE(name)
#else
#define CACHE(levels, ...) .clidr = levels, .ccsidr = {__VA_ARGS__}
#define CACHE_CCIDX(...) .ccidx = true, CACHE(__VA_ARGS__)
#define COMPATIBLE(name) .dt_compatible = "arm," name,
#endif
#define MAX_CPU(profile, streaming)                              \
    .init_isar = profile, .midr = 0x000f0510, .ctr = 0x84448004, \
    .sve_vq = UINT16_MAX, .sme_vq = streaming,                   \
    CACHE(0x0a200023, CCSIDR(4, 128, 7), CCSIDR(1, 512, 2), CCSIDR(16, 1024, 7))

#define ARM_MODEL(id, name, compatible, limits, description, ...)             \
    static void init_##id(CPUState* cpu) {                                    \
        static const A64CPUInfo model = {COMPATIBLE(compatible) __VA_ARGS__}; \
        init_model(cpu_env(cpu), &model);                                     \
    }
#include "cpu-models.inc"
#undef ARM_MODEL

#define MTE_LIMIT "MTE instructions only. No allocation tag storage or checks."
#ifdef CONFIG_USER_ONLY
#define ARM_SYSTEM_LIMIT "EL2 virtualization and TrustZone are unavailable."
#else
#define ARM_SYSTEM_LIMIT "EL2 virtualization, TrustZone and GCS are unavailable."
#endif

static const InterpCPUModel models[] = {
#define ARM_MODEL(id, cpu_name, compatible, limits, purpose, ...) \
    {.name = cpu_name, .init = init_##id, .description = purpose, .system_limit = ARM_SYSTEM_LIMIT, .security_limit = limits},
#include "cpu-models.inc"
#undef ARM_MODEL
    {0},
};

static bool valid_vq_map(uint16_t map, uint16_t supported) {
    /* A max-vq override can only remove lengths above the selected maximum. */
    if (!map) {
        return !supported;
    }
    unsigned max_vq = 32 - clz32(map);
    return map == (supported & ((1U << max_vq) - 1));
}

bool interp_cpu_config_valid(const CPUState* cpu) {
    const CPUArchState* a = cpu_env(cpu);
    const ARMCPUConfig* cfg = &a->cfg;
    return valid_vq_map(cfg->sve_vq, cfg->model->sve_vq) &&
           valid_vq_map(cfg->sme_vq, cfg->model->sme_vq) &&
           (a->sve_vl || cfg->sve_vq == cfg->model->sve_vq) &&
           (a->sme_vl || cfg->sme_vq == cfg->model->sme_vq) &&
           !!a->sve_vl == cpu_isar_feature(aa64_sve, a) &&
           !!a->sme_vl == cpu_isar_feature(aa64_sme, a) &&
           (!a->sve_vl || a->sve_vl == a64_select_vl(cfg->sve_vq, a->sve_vl)) &&
           (!a->sme_vl || a->sme_vl == a64_select_vl(cfg->sme_vq, a->sme_vl));
}

static bool a64_set_feature(CPUState* cpu, const char* name, bool enabled,
                            InterpCPUError* error) {
    CPUArchState* a = cpu_env(cpu);
    ARMISAOptions options = a64_isa_options(&a->cfg.isar);
    if (!strcmp(name, "sve")) {
        options.sve = enabled;
    } else if (!strcmp(name, "sme")) {
        options.sme = enabled;
    } else if (!strcmp(name, "pauth")) {
        options.pauth = enabled;
    } else if (!strcmp(name, "bti")) {
        options.bti = enabled;
    } else {
        return interp_cpu_error(error, "unknown AArch64 CPU feature '%s'", name);
    }
    if (!a64_configure_isa(&a->cfg, &options)) {
        return interp_cpu_error(error, "selected AArch64 CPU does not support %s", name);
    }
    reset_vector_lengths(a);
    return true;
}

static bool a64_set_property(CPUState* cpu, const char* name, const char* value,
                             InterpCPUError* error) {
    CPUArchState* a = cpu_env(cpu);
    ARMCPUConfig* cfg = &a->cfg;
    bool sve = !strcmp(name, "sve-max-vq");
    if (!sve && strcmp(name, "sme-max-vq")) {
        return interp_cpu_error(error, "unknown AArch64 CPU property '%s'", name);
    }
    uint16_t supported = sve ? cfg->model->sve_vq : cfg->model->sme_vq;
    char* end;
    unsigned long vq = strtoul(value, &end, 10);
    if (*value < '0' || *value > '9' || *end || !vq || vq > A64_SVE_MAX_VL / 16 || !(supported & VQ(vq))) {
        return interp_cpu_error(error, "unsupported %s=%s for %s", name, value, cpu->model_name);
    }
    uint16_t* map = sve ? &cfg->sve_vq : &cfg->sme_vq;
    *map = supported & ((1U << vq) - 1);
    ARMISAOptions options = a64_isa_options(&cfg->isar);
    if (!a64_configure_isa(cfg, &options)) {
        return interp_cpu_error(error, "inconsistent vector configuration");
    }
    reset_vector_lengths(a);
    return true;
}

static bool sme_enabled(const CPUArchState* a, const A64SMEExtension* ext) {
    return cpu_isar_feature(aa64_sme, a) && (!ext->needs_sve || cpu_isar_feature(aa64_sve, a));
}

static InterpHWCaps a64_report_cpu(const CPUState* cpu, InterpCPUReport* report) {
    const CPUArchState* a = cpu_env(cpu);
    const ARMISARegisters* id = &a->cfg.isar;
    interp_cpu_report_property(report, "sve-max-vq");
    interp_cpu_report_property(report, "sme-max-vq");
#ifndef CONFIG_USER_ONLY
    interp_cpu_report_feature(report, "pan", isar_feature_aa64_pan(id), false);
    interp_cpu_report_feature(report, "uao", isar_feature_aa64_uao(id), false);
#endif
    InterpHWCaps caps = {.hwcap = BIT_ULL(11)}; /* Linux emulates ID register reads. */
    bool fp = FIELD_EX64_IDREG(id, ID_AA64PFR0, FP) != 15;
    bool asimd = FIELD_EX64_IDREG(id, ID_AA64PFR0, ADVSIMD) != 15;
    interp_cpu_report_feature(report, "fp", fp, false);
    interp_cpu_report_feature(report, "asimd", asimd, false);
    caps.hwcap |= fp | (asimd << 1);
    for (size_t i = 0; i < ARRAY_SIZE(scalar_extensions); i++) {
        const A64ScalarExtension* ext = &scalar_extensions[i];
        bool enabled = ext->present(id);
        interp_cpu_report_feature(report, ext->name, enabled, ext->configurable);
        if (enabled) {
            caps.hwcap |= ext->hwcap;
            caps.hwcap2 |= ext->hwcap2;
        }
    }

    bool sve = isar_feature_aa64_sve(id);
    bool sme = isar_feature_aa64_sme(id);
    interp_cpu_report_feature(report, "sve", sve, a->cfg.model->sve_vq != 0);
    for (size_t i = 0; i < ARRAY_SIZE(sve_extensions); i++) {
        bool enabled = sve_extension_enabled(a, i);
        interp_cpu_report_feature(report, sve_extensions[i].name, enabled, false);
        if (enabled) {
            caps.hwcap |= sve_extensions[i].hwcap;
            caps.hwcap2 |= sve_extensions[i].hwcap2;
        }
    }
    interp_cpu_report_feature(report, "sme", sme, a->cfg.model->sme_vq != 0);
    for (size_t i = 0; i < ARRAY_SIZE(sme_extensions); i++) {
        const A64SMEExtension* ext = &sme_extensions[i];
        bool enabled = sme_enabled(a, ext);
        interp_cpu_report_feature(report, ext->name, enabled, false);
        if (enabled) {
            caps.hwcap |= ext->hwcap;
            caps.hwcap2 |= ext->hwcap2;
        }
    }
    if (sve) {
        caps.hwcap |= BIT_ULL(22);
    }
    if (sme) {
        caps.hwcap2 |= BIT_ULL(23);
    }
    return caps;
}

/* Linux exposes a filtered ID register view to EL0. Its sanitization must
 * not change what the interpreter and EL1 see in the CPU configuration. */
bool a64_read_id(const CPUArchState* a, unsigned id, A64IDView view, uint64_t* value) {
    if ((id & ~127U) != 0xc000) {
        return false;
    }
    unsigned reg = id & 127;
    switch (reg) {
    case 0:
        *value = a->cfg.model->midr;
        return true;
    case 5:
        *value = 0x80000000;
        return true; /* MPIDR_EL1 */
    case 6:
        *value = 0;
        return true; /* REVIDR_EL1 */
    }
    if (reg < 32 || reg >= 32 + NUM_ID_IDX) {
        *value = 0;
        return view == A64_ID_SYSTEM;
    }
    reg -= 32;
    *value = GET_IDREG(&a->cfg.isar, reg);
    if (view == A64_ID_LINUX) {
        switch (reg) {
        case ID_AA64DFR0:
            *value = 6;
            break;
        case ID_AA64MMFR0:
            *value = UINT64_C(0x111ff000000);
            break;
        case ID_AA64MMFR1:
            *value = 0;
            break;
        case ID_AA64MMFR2:
            *value &= R_ID_AA64MMFR2_AT_MASK;
            break;
        }
    }
    return true;
}

const InterpTarget interp_target = {
    .privilege_names = {"EL0", "EL1"},
    .name = "aarch64",
    .linux_machine = "aarch64",
    .elf = {EM_AARCH64, ELFCLASS64},
    .word_bits = 64,
    .gpr_count = 32,
    .sp_reg = 31,
    .gpr_names = gpr_names,
    .gpr_prefix = 'x',
    .user_clock_hz = AARCH64_COUNTER_HZ,
    .models = models,
    .report_cpu = a64_report_cpu,
    .set_feature = a64_set_feature,
    .set_property = a64_set_property,
#ifdef CONFIG_USER_ONLY
    .default_model = "max",
#else
    .default_model = "neoverse-n2",
    .timer = {.name = "cntp/cntv", .rearm = arm_timer_rearm},
#endif
};
