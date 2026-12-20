#ifndef AEMU_AARCH64_CPU_H
#define AEMU_AARCH64_CPU_H

#include <stdint.h>
#include "exec/interp-cpu.h"
#include "cpu-features.h"
#include "hw/core/irq.h"

#define AARCH64_COUNTER_HZ 1000000

#define A64_PSTATE_BTYPE (3U << 10)
#define A64_PSTATE_PAN (UINT64_C(1) << 22)
#define A64_PSTATE_UAO (UINT64_C(1) << 23)
#define A64_PSTATE_DIT (UINT64_C(1) << 24)
#define A64_PSTATE_SSBS (UINT64_C(1) << 12)

enum { TARGET_INSN_ALIGNMENT = 4 };
enum { A64_SVE_MAX_VL = 256,
       A64_SVE_DEFAULT_VL = 64,
       A64_FFR = 16 };
enum { A64_SME_DEFAULT_VL = 32,
       A64_SVCR_SM = 1,
       A64_SVCR_ZA = 2 };
#define DECODE_CACHE_OPERAND_BYTES (9 * sizeof(int))
#include "exec/decode-cache.h"

/* ID_AA64ZFR0_EL1 field positions. */
typedef enum A64ZFRField {
    A64_ZFR_SVEVER = 0,
    A64_ZFR_AES = 4,
    A64_ZFR_BITPERM = 16,
    A64_ZFR_BF16 = 20,
    A64_ZFR_B16B16 = 24,
    A64_ZFR_SHA3 = 32,
    A64_ZFR_SM4 = 40,
    A64_ZFR_I8MM = 44,
    A64_ZFR_F32MM = 52,
    A64_ZFR_F64MM = R_ID_AA64ZFR0_F64MM_SHIFT,
} A64ZFRField;

typedef struct A64CPUInfo {
    uint32_t midr;
    uint64_t ctr;
    void (*init_isar)(ARMISARegisters*);
    uint16_t sve_vq, sme_vq; /* Bit n enables (n + 1) 128-bit quads. */
#ifndef CONFIG_USER_ONLY
    uint64_t clidr, ccsidr[3];
    bool ccidx;
    const char* dt_compatible;
#endif
} A64CPUInfo;

typedef struct ARMPACKey {
    uint64_t lo, hi;
} ARMPACKey;

enum { A64_APIA,
       A64_APIB,
       A64_APDA,
       A64_APDB,
       A64_APGA,
       A64_PAC_KEYS };
static inline uint64_t a64_pac_enable_bit(unsigned key) {
    static const uint8_t shifts[] = {31, 30, 27, 13};
    return UINT64_C(1) << shifts[key];
}

typedef struct ARMCPUConfig {
    const A64CPUInfo* model;
    ARMISARegisters isar;
    uint16_t sve_vq, sme_vq; /* Model maps restricted by -cpu. */
} ARMCPUConfig;

/* VL requests round down to an implemented length. VQ 1 is mandatory. */
static inline unsigned a64_select_vl(uint16_t map, unsigned bytes) {
    unsigned vq = MIN(MAX(bytes / 16, 1u), A64_SVE_MAX_VL / 16);
    uint32_t available = map & ((1U << vq) - 1);
    return available ? (32 - clz32(available)) * 16 : 0;
}

/* Only these switches may override a preset's ID fields. */
typedef struct ARMISAOptions {
    bool sve, sme, pauth, bti;
} ARMISAOptions;

static inline ARMISAOptions a64_isa_options(const ARMISARegisters* id) {
    return (ARMISAOptions){
        .sve = isar_feature_aa64_sve(id),
        .sme = isar_feature_aa64_sme(id),
        .pauth = isar_feature_aa64_pauth(id),
        .bti = isar_feature_aa64_bti(id),
    };
}

bool a64_configure_isa(ARMCPUConfig* cfg, const ARMISAOptions* options);

struct CPUArchState {
    uint64_t pc;
    ARMPACKey pac_keys[A64_PAC_KEYS];
    uint64_t x[32];
    /* Z registers alias V registers in their low 128 bits. Each predicate
     * bit governs the corresponding byte address within a Z register. */
    uint64_t v[32][A64_SVE_MAX_VL / 8];
    uint64_t sve_p[A64_FFR + 1][A64_SVE_MAX_VL / 64];
    unsigned sve_vl, sme_vl, svcr;
    uint64_t tpidr2_el0;
    uint32_t smcr;
#ifdef CONFIG_USER_ONLY
    uint64_t gcspr;
    unsigned gcs_mode;
#endif
#ifndef CONFIG_USER_ONLY
    uint8_t csselr, zcr_el1;
    bool unpriv_access;
#endif
    uint64_t pstate, sp_el0, sp_el1;
    uint64_t sctlr, tcr, ttbr0, ttbr1, mair, vbar, elr, spsr, esr, far;
    uint64_t tpidr_el0, tpidrro_el0, tpidr_el1, cpacr, contextidr;
    uint64_t cntkctl, cval[2], ctl[2];
    uint64_t exclusive, exclusive_data[2];
    uint64_t fpmr;
    unsigned fpcr, fpsr;
    int exclusive_size;
    ARMCPUConfig cfg;
    /* ZA rows are packed at the configured streaming vector length. */
    uint64_t za[A64_SVE_MAX_VL * A64_SVE_MAX_VL / 8];
    uint64_t zt0[8];
};

typedef struct ARMCPU {
    CPUState parent_obj;
    CPUArchState env;
#ifndef CONFIG_USER_ONLY
    IRQState timer_output[2];
#endif
    DecodedInsn decode_cache[DECODE_CACHE_SLOTS];
} ARMCPU;

typedef ARMCPU ArchCPU;
#define ARM_CPU(obj) ((ARMCPU*)(obj))

#include "exec/cpu-container.h"

#ifndef CONFIG_USER_ONLY
static inline bool interp_cpu_irq_pending(const CPUState* cpu) {
    return cpu->runtime.external_irq;
}

static inline unsigned interp_privilege(const CPUArchState* env) {
    return (env->pstate >> 2) & 3;
}

static inline unsigned interp_mmu_context(const CPUState* cpu, MMUAccessType access) {
    const CPUArchState* env = cpu_env(cpu);
    bool user = !(env->pstate & 12) || env->unpriv_access;
    bool paging = env->sctlr & 1;

    return (user ? INTERP_MMU_USER : 0) | (paging ? INTERP_MMU_PAGING : 0) |
           (!user && (env->pstate & A64_PSTATE_PAN) ? INTERP_MMU_PROTECTED : 0);
}
#endif

static inline unsigned a64_fpcr_mask(const CPUArchState* a) {
    /* AHP, DN, FZ, RMode and saved Len/Stride. Exception enables read as zero. */
    return 0x07f70000 | (cpu_isar_feature(aa64_fp16, a) ? 1U << 19 : 0) |
           (cpu_isar_feature(aa64_ebf16, a) ? 1U << 13 : 0);
}

#define A64_FPSR_WRITABLE 0xf800009fU

/* Linux enables top byte ignore for the lower VA range (TCR_EL1.TBI0). */
static inline uint64_t aarch64_untag_user(uint64_t addr) {
    return addr & (UINT64_C(1) << 55) ? addr : addr & UINT64_C(0x00ffffffffffffff);
}

struct CPUState;
static inline unsigned a64_vector_length(const CPUArchState* a) {
    return a->svcr & A64_SVCR_SM ? a->sme_vl : a->sve_vl;
}

static inline bool a64_streaming_without_fa64(const CPUArchState* a) {
    return (a->svcr & A64_SVCR_SM) && !(a->smcr & (1U << 31));
}

typedef enum A64IDView {
    A64_ID_SYSTEM,
    A64_ID_LINUX,
} A64IDView;

bool a64_read_id(const CPUArchState* a, unsigned id, A64IDView view, uint64_t* value);
int a64_sve_set_vl(CPUArchState* a, uint64_t request);
int a64_sme_set_vl(CPUArchState* a, uint64_t request);
void a64_set_svcr(CPUArchState* a, unsigned value, unsigned mask);
_Noreturn void aarch64_exception(struct CPUState* cpu, unsigned ec, uint32_t iss, uint64_t far);

#endif
