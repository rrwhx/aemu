#ifndef AEMU_X86_CPU_H
#define AEMU_X86_CPU_H

#include <stdbool.h>
#include <stdint.h>
#include "exec/interp-cpu.h"
#include "cpu-features.h"
#include "qemu/osdep.h"
#include "fpu/softfloat-types.h"

enum { R_AX,
       R_CX,
       R_DX,
       R_BX,
       R_SP,
       R_BP,
       R_SI,
       R_DI };
enum { S_ES,
       S_CS,
       S_SS,
       S_DS,
       S_FS,
       S_GS };

#define X86_PHYS_ADDR_BITS 40

#ifdef TARGET_X86_64
#define X86_HAVE_APX 1
#endif

enum { X86_APX_FIRST_GPR = 16 };
enum { X86_LDT_ENTRIES = 8192 };

enum {
    X86_CR4_PCE = 1U << 8,
    X86_CR4_LA57 = 1U << 12,
    X86_CR4_SMEP = 1U << 20,
    X86_CR4_SMAP = 1U << 21,
    X86_CR4_UMIP = 1U << 11,
    X86_CR4_FSGSBASE = 1U << 16,
    X86_CR4_OSXSAVE = 1U << 18,
    X86_CR4_PKE = 1U << 22,
    X86_CR4_CET = 1U << 23,
    X86_CR4_UINTR = 1U << 25,
    X86_PKEY_COUNT = 16,
    X86_PKRU_AD = 1,
    X86_PKRU_WD = 2,
    X86_PKRU_LINUX_DEFAULT = 0x55555554,
    X86_XSTATE_X87 = 1U << 0,
    X86_XSTATE_SSE = 1U << 1,
    X86_XSTATE_YMM = 1U << 2,
    X86_XSTATE_BNDREGS = 1U << 3,
    X86_XSTATE_BNDCSR = 1U << 4,
    X86_XSTATE_MPX = X86_XSTATE_BNDREGS | X86_XSTATE_BNDCSR,
    X86_XSTATE_OPMASK = 1U << 5,
    X86_XSTATE_ZMM_HI256 = 1U << 6,
    X86_XSTATE_HI16_ZMM = 1U << 7,
    X86_XSTATE_PKRU = 1U << 9,
    X86_XSTATE_CET_U = 1U << 11,
    X86_XSTATE_CET_S = 1U << 12,
    X86_XSTATE_UINTR = 1U << 14,
    X86_XSTATE_TILECFG = 1U << 17,
    X86_XSTATE_TILEDATA = 1U << 18,
    X86_XSTATE_AMX = X86_XSTATE_TILECFG | X86_XSTATE_TILEDATA,
    X86_MSR_XFD = 0x1c4,
    X86_MSR_XFD_ERR = 0x1c5,
    X86_MSR_PAT = 0x277,
    X86_MSR_TSC_AUX = 0xc0000103,
    X86_MSR_USER_MSR_CTL = 0x1c,
    X86_MSR_ARCH_CAPABILITIES = 0x10a,
    X86_MSR_UARCH_MISC_CTL = 0x1b01,
    X86_MSR_BNDCFGS = 0xd90,
    X86_MSR_XSS = 0xda0,
    X86_MSR_U_CET = 0x6a0,
    X86_MSR_S_CET = 0x6a2,
    X86_MSR_PL0_SSP = 0x6a4,
    X86_MSR_PL3_SSP = 0x6a7,
    X86_MSR_INTERRUPT_SSP_TABLE = 0x6a8,
    X86_MSR_UINTR_RR = 0x985,
    X86_MSR_UINTR_HANDLER = 0x986,
    X86_MSR_UINTR_STACKADJUST = 0x987,
    X86_MSR_UINTR_MISC = 0x988,
    X86_MSR_UINTR_PD = 0x989,
    X86_MSR_UINTR_TT = 0x98a,
    X86_UARCH_MISC_CTL_DOITM = 1,
    X86_XSTATE_APX = 1U << 19,
    X86_XSTATE_SCALEDATA = 1U << 20,
    X86_XSTATE_ACE = X86_XSTATE_AMX | X86_XSTATE_SCALEDATA,
    X86_XSTATE_TILE_PAYLOADS = X86_XSTATE_TILEDATA | X86_XSTATE_SCALEDATA,
    X86_XSTATE_AVX = X86_XSTATE_SSE | X86_XSTATE_YMM,
    X86_XSTATE_ZMM = X86_XSTATE_OPMASK | X86_XSTATE_ZMM_HI256 | X86_XSTATE_HI16_ZMM,
    X86_XCR0_SUPPORTED = X86_XSTATE_X87 | X86_XSTATE_AVX,
    X86_XSAVE_HEADER = 512,
    X86_XSAVE_YMM_OFFSET = 576,
    X86_XSAVE_YMM_SIZE = 256,
    X86_XSAVE_MAX_SIZE = X86_XSAVE_YMM_OFFSET + X86_XSAVE_YMM_SIZE,
    X86_XSAVE_APX_OFFSET = 0x3c0,
    X86_XSAVE_BNDREGS_OFFSET = 0x3c0,
    X86_XSAVE_BNDCSR_OFFSET = 0x400,
    X86_XSAVE_APX_SIZE = 128,
    X86_XSAVE_OPMASK_OFFSET = 0x440,
    X86_XSAVE_ZMM_HI256_OFFSET = 0x480,
    X86_XSAVE_HI16_ZMM_OFFSET = 0x680,
    X86_XSAVE_PKRU_OFFSET = 0xa80,
    X86_XSAVE_TILECFG_OFFSET = 0xac0,
    X86_XSAVE_TILEDATA_OFFSET = 0xb00,
    X86_AMX_TILES = 8,
    X86_AMX_ROWS = 16,
    X86_AMX_ROW_BYTES = 64,
    X86_AMX_CFG_BYTES = 64,
    X86_ACE_SCALE_INIT = 0x7f,
    X86_XSAVE_SCALEDATA_OFFSET = X86_XSAVE_TILEDATA_OFFSET +
                                 X86_AMX_TILES * X86_AMX_ROWS * X86_AMX_ROW_BYTES,
#ifdef TARGET_X86_64
    X86_XSAVE_AREA_SIZE = X86_XSAVE_SCALEDATA_OFFSET + 128,
#else
    X86_XSAVE_AREA_SIZE = 0xa80,
#endif
};

/* CPUID.01H:EDX and Linux AT_HWCAP describe the same baseline. */
#define X86_CPUID_1_EDX (                                           \
    (1U << 0) | (1U << 3) | (1U << 4) | (1U << 5) | (1U << 6) |     \
    (1U << 8) | (1U << 13) | (1U << 15) | (1U << 19) | (1U << 23) | \
    (1U << 24) | (1U << 25) | (1U << 26))

typedef struct {
    uint16_t selector;
    uint32_t limit;
    uint64_t base;
    uint16_t attr; /* Access byte in bits 7:0, descriptor flags in bits 15:12. */
} X86Segment;

/* One register file for overlapping XMM/YMM/ZMM views. Instruction
 * decoding determines the accessible register count and operand width. */
typedef union {
    uint8_t b[64];
    uint16_t w[32];
    uint32_t l[16];
    uint64_t q[8];
} X86Vector;

#ifdef TARGET_X86_64
typedef struct X86UserInterrupts {
    uint64_t request, handler, stack_adjust, misc, posted_desc, target_table;
    bool uif;
} X86UserInterrupts;
#endif

struct CPUArchState {
    uint64_t pc;
#ifdef X86_HAVE_APX
    uint64_t gpr[2 * X86_APX_FIRST_GPR];
#else
    uint64_t gpr[X86_APX_FIRST_GPR];
#endif
    uint64_t flags, cr[9], dr[8];
    uint64_t umwait_control, tsc_aux;
    uint64_t efer, fs_base, gs_base, kernel_gs_base;
    uint64_t star, lstar, cstar, sfmask, sysenter_cs, sysenter_eip, sysenter_esp;
    uint64_t xcr0;
    uint64_t gdt_base, idt_base, apic_base, pat;
#ifndef CONFIG_USER_ONLY
    struct LocalAPIC* apic; /* Optional board-owned xAPIC, shared by CR8 and MMIO. */
#endif
    uint16_t gdt_limit, idt_limit;
    X86Segment seg[6], tr, ldt;
    X86Segment user_tls[3];
    bool long_mode;
    uint8_t supervisor_access;  /* X86_SUPERVISOR_* during implicit accesses and a privilege switch. */
    unsigned fault_in_delivery; /* Vector + 1, zero outside exception entry. */
    uint64_t irq_unmask_at;     /* Instruction boundary following STI or a load of SS. */
    X86Vector vec[32];
    uint64_t opmask[8];
    uint32_t pkru;
    uint64_t bounds[4][2]; /* Lower bound and one's complement upper bound. */
    uint64_t bndcfgu, bndstatus, bndcfgs;
    uint64_t cet_control[2]; /* Supervisor and user privilege classes. */
    uint64_t ssp, pl_ssp[4], interrupt_ssp_table;
#ifdef TARGET_X86_64
    uint64_t xfd, xfd_err;
    uint64_t user_msr_ctl, uarch_misc_ctl;
    uint64_t xss;
    X86UserInterrupts uintr;
    uint64_t local_ipi[4];
    uint64_t uintr_unmask_at;
    uint8_t tilecfg[X86_AMX_CFG_BYTES];
    uint8_t tile[X86_AMX_TILES][X86_AMX_ROWS][X86_AMX_ROW_BYTES];
    X86Vector scaledata[2];
    uint8_t tile_in_use;
#ifdef CONFIG_USER_ONLY
    bool tiledata_permitted;
#endif
#endif
    uint32_t mxcsr;
    uint16_t fcw, fsw;
    floatx80 fp[8];
    float_status fp_status;
    uint64_t fip, fdp;
    uint16_t fop;
    uint8_t fp_valid;

    /* Set by model selection and restore. Never modified by guest instructions. */
    X86CPUConfig cfg;
};

#define X86_EFLAGS_VM (1U << 17)

static inline bool x86_has(const CPUArchState* a, X86Feature feature) {
    return a->cfg.features[x86_feature_word(feature)] & x86_feature_mask(feature);
}

static inline void x86_set_feature(CPUArchState* a, X86Feature feature, bool enabled) {
    uint32_t* word = &a->cfg.features[x86_feature_word(feature)];
    uint32_t mask = x86_feature_mask(feature);
    *word = enabled ? *word | mask : *word & ~mask;
}

static inline bool x86_has_cet(const CPUArchState* a) {
    return x86_has(a, X86_FEAT_CET_IBT) || x86_has(a, X86_FEAT_CET_SHSTK);
}

static inline bool x86_has_tsc_aux(const CPUArchState* a) {
    return x86_has(a, X86_FEAT_RDTSCP) || x86_has(a, X86_FEAT_RDPID);
}

static inline bool x86_has_amx_row(const CPUArchState* a) {
    return x86_has(a, X86_FEAT_AMX_AVX512) || x86_has(a, X86_FEAT_ACE);
}

static inline bool x86_paging_supported(const CPUArchState* a, uint64_t cr4) {
    return (!(cr4 & X86_CR4_SMEP) || x86_has(a, X86_FEAT_SMEP)) &&
           (!(cr4 & X86_CR4_SMAP) || x86_has(a, X86_FEAT_SMAP)) &&
           (!(cr4 & X86_CR4_LA57) || x86_has(a, X86_FEAT_LA57));
}

void x86_configurable_features(FeatureWordArray mask);

enum { X86_MAX_INSN_BYTES = 15 };

static inline uint64_t x86_code_address(const CPUArchState* a, uint64_t pc) {
    return a->long_mode ? pc : (uint32_t)(a->seg[S_CS].base + pc);
}

static inline unsigned x86_cpl(const CPUArchState* a) {
    return a->flags & X86_EFLAGS_VM ? 3 : (a->seg[S_CS].selector & 3);
}

#define X86_EFLAGS_AC (1U << 18)
enum { X86_SUPERVISOR_DEFAULT,
       X86_SUPERVISOR_IMPLICIT,
       X86_SUPERVISOR_STACK };

static inline bool x86_smap_active(const CPUArchState* a) {
    return (a->cr[4] & X86_CR4_SMAP) &&
           (a->supervisor_access == X86_SUPERVISOR_IMPLICIT || !(a->flags & X86_EFLAGS_AC));
}

void x86_cpuid(const CPUArchState* a, unsigned fn, unsigned subleaf, uint32_t regs[4]);

static inline uint64_t x86_canonicalize(const CPUArchState* a, uint64_t value) {
    unsigned shift = (a->cr[4] & X86_CR4_LA57) ? 7 : 16;
    return (int64_t)(value << shift) >> shift;
}

static inline bool x86_apx_enabled(const CPUArchState* a) {
#ifdef X86_HAVE_APX
    return x86_has(a, X86_FEAT_APX) && a->long_mode && (a->cr[4] & X86_CR4_OSXSAVE) && (a->xcr0 & X86_XSTATE_APX);
#else
    return false;
#endif
}

static inline unsigned x86_supported_xcr0(const CPUArchState* a) {
    unsigned supported = X86_XCR0_SUPPORTED;
    if (x86_has(a, X86_FEAT_AVX512F)) {
        supported |= X86_XSTATE_ZMM;
    }
    if (x86_has(a, X86_FEAT_PKU)) {
        supported |= X86_XSTATE_PKRU;
    }
    if (x86_has(a, X86_FEAT_MPX)) {
        supported |= X86_XSTATE_MPX;
    }
#ifdef TARGET_X86_64
    if (x86_has(a, X86_FEAT_AMX_TILE)) {
        supported |= X86_XSTATE_AMX;
        if (x86_has(a, X86_FEAT_ACE)) {
            supported |= X86_XSTATE_SCALEDATA;
        }
    }
#endif
#ifdef X86_HAVE_APX
    if (x86_has(a, X86_FEAT_APX)) {
        supported |= X86_XSTATE_APX;
    }
#endif
    return supported;
}

static inline unsigned x86_supported_xss(const CPUArchState* a) {
    return (x86_has(a, X86_FEAT_UINTR) ? X86_XSTATE_UINTR : 0) |
           (x86_has_cet(a) ? X86_XSTATE_CET_U : 0) |
           (x86_has(a, X86_FEAT_CET_SHSTK) ? X86_XSTATE_CET_S : 0);
}

static inline bool x86_has_xsaves(const CPUArchState* a) {
    return x86_supported_xss(a) != 0;
}

static inline bool x86_has_xsavec(const CPUArchState* a) {
    return x86_has(a, X86_FEAT_XSAVEC) || x86_has_xsaves(a);
}

#ifdef TARGET_X86_64
static inline bool x86_uintr_pending(const CPUArchState* a) {
    const uint64_t* ipi = a->local_ipi;
    return (a->uintr.uif && a->uintr.request) || (ipi[0] | ipi[1] | ipi[2] | ipi[3]);
}
#endif

static inline bool x86_valid_xcr0(const CPUArchState* a, uint64_t value) {
    return (value & X86_XSTATE_X87) && !(value & ~(uint64_t)x86_supported_xcr0(a)) &&
           (value & X86_XSTATE_AVX) != X86_XSTATE_YMM &&
           (!(value & X86_XSTATE_MPX) || (value & X86_XSTATE_MPX) == X86_XSTATE_MPX) &&
           (!(value & X86_XSTATE_AMX) || (value & X86_XSTATE_AMX) == X86_XSTATE_AMX) &&
           (!(value & X86_XSTATE_SCALEDATA) || (value & X86_XSTATE_AMX) == X86_XSTATE_AMX) &&
           (!(value & X86_XSTATE_ZMM) || (value & (X86_XSTATE_AVX | X86_XSTATE_ZMM)) ==
                                             (X86_XSTATE_AVX | X86_XSTATE_ZMM));
}

#ifdef TARGET_X86_64
static inline bool x86_valid_user_msr_ctl(const CPUArchState* a, uint64_t value) {
    return !(value & 0xffe) && x86_canonicalize(a, value) == value;
}

static inline unsigned x86_xfd_supported(const CPUArchState* a) {
    return x86_has(a, X86_FEAT_AMX_TILE) ? X86_XSTATE_TILEDATA : 0;
}

static inline uint64_t x86_xfd_disabled(const CPUArchState* a) {
    /* IA32_XFD[18] disables both payloads on a CPU with ACE. */
    return a->xfd | ((a->xfd & X86_XSTATE_TILEDATA) ? X86_XSTATE_SCALEDATA : 0);
}
#endif

enum { TARGET_INSN_ALIGNMENT = 1 };
#include "exec/decode-cache.h"

typedef struct X86Address {
    int32_t displacement;
    uint8_t base, index, scale, segment;
} X86Address;

struct CPUState;
typedef struct X86DecodedInsn X86DecodedInsn;
typedef uint64_t X86Replay(struct CPUState* cpu, const X86DecodedInsn* insn, uint64_t next);

struct X86DecodedInsn {
    X86Replay* execute;
    X86Address address;
    union {
        int64_t immediate;
        struct {
            uint8_t left, vex_width, alignment, gp_size, group, control;
        } simd;
    };
    uint8_t length, size, addr_size, dst, src, operation, mode;
    uint8_t dst_shift, src_shift, rep;
    bool has_address, base_disp, notrack;
};

typedef struct X86DecodeSlot {
    uint64_t code, code_mask, tail;
    X86DecodedInsn insn;
} X86DecodeSlot;

typedef struct X86CPU {
    CPUState parent_obj;
    CPUArchState env;
#ifndef CONFIG_USER_ONLY
    int (*acknowledge_intr)(void* opaque);
    void* intr_controller;
#endif
    X86DecodeSlot decode_cache[DECODE_CACHE_SLOTS];
} X86CPU;

typedef X86CPU ArchCPU;
#define X86_CPU(obj) ((X86CPU*)(obj))

#include "exec/cpu-container.h"

#ifndef CONFIG_USER_ONLY
static inline unsigned interp_privilege(const CPUArchState* env) {
    return x86_cpl(env);
}

static inline unsigned interp_mmu_context(const CPUState* cpu, MMUAccessType access) {
    const CPUArchState* env = cpu_env(cpu);
    bool user = x86_cpl(env) == 3 && !env->supervisor_access;
    bool paging = env->cr[0] & (UINT64_C(1) << 31);

    return (user ? INTERP_MMU_USER : 0) | (paging ? INTERP_MMU_PAGING : 0) |
           (!user && x86_smap_active(env) ? INTERP_MMU_PROTECTED : 0);
}

static inline bool interp_cpu_irq_pending(const CPUState* cpu) {
#ifdef TARGET_X86_64
    const CPUArchState* a = cpu_env(cpu);
    return cpu->runtime.external_irq || (x86_has(a, X86_FEAT_UINTR) && x86_uintr_pending(a));
#else
    return cpu->runtime.external_irq;
#endif
}
#endif

void x86_x87_configure(CPUArchState* a);

#ifndef CONFIG_USER_ONLY
void x86_cpu_set_intr(void* opaque, int irq, int level);
bool x86_cpu_accepts_intr(const struct CPUState* cpu);
#endif
uint32_t x86_in(struct CPUState* cpu, unsigned port, unsigned size);
void x86_out(struct CPUState* cpu, unsigned port, unsigned size, uint32_t value);
void x86_interrupt(struct CPUState* cpu, unsigned vector, bool has_error,
                   uint32_t error_code);
uint64_t x86_software_interrupt(struct CPUState* cpu, unsigned vector, uint64_t return_ip);
#ifndef CONFIG_USER_ONLY
void x86_init_flat_segments(CPUArchState* a, uint16_t cs, uint16_t data);
#endif
_Noreturn void x86_fault(struct CPUState* cpu, unsigned vector, unsigned error);
void x86_probe(struct CPUState* cpu, uint64_t addr, unsigned size, bool write);

#endif
