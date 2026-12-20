#ifndef AEMU_I386_INTERP_XSTATE_H
#define AEMU_I386_INTERP_XSTATE_H

#include "cpu.h"
#include "qemu/host-utils.h"

typedef struct X86XSaveComponent {
    unsigned offset, size;
    bool align64;
} X86XSaveComponent;

#ifdef X86_HAVE_APX
#define X86_APX_XSAVE_COMPONENT(X) \
    X(19, X86_XSAVE_APX_OFFSET, gpr[X86_APX_FIRST_GPR], 8, 8, X86_APX_FIRST_GPR, X86_APX_FIRST_GPR)
#else
#define X86_APX_XSAVE_COMPONENT(X)
#endif

#ifdef TARGET_X86_64
#define X86_UINTR_XSAVE_COMPONENT(X) X(14, 0, uintr, 48, 48, 1, 1)
#define X86_AMX_XSAVE_COMPONENTS(X)                                                      \
    X(17, X86_XSAVE_TILECFG_OFFSET, tilecfg, X86_AMX_CFG_BYTES, X86_AMX_CFG_BYTES, 1, 0) \
    X(18, X86_XSAVE_TILEDATA_OFFSET, tile[0][0], X86_AMX_ROW_BYTES, X86_AMX_ROW_BYTES,   \
      X86_AMX_TILES* X86_AMX_ROWS, 0)                                                    \
    X(20, X86_XSAVE_SCALEDATA_OFFSET, scaledata[0], 64, 64, 2, 0)
#else
#define X86_UINTR_XSAVE_COMPONENT(X)
#define X86_AMX_XSAVE_COMPONENTS(X)
#endif

#define X86_XSAVE_COMPONENTS(X)                                                 \
    X(2, X86_XSAVE_YMM_OFFSET, vec[0].q[2], 16, sizeof(X86Vector), 16, 8)       \
    X(3, X86_XSAVE_BNDREGS_OFFSET, bounds[0], 16, 16, 4, 4)                     \
    X(4, X86_XSAVE_BNDCSR_OFFSET, bndcfgu, 64, 64, 1, 1)                        \
    X(5, X86_XSAVE_OPMASK_OFFSET, opmask[0], 8, 8, 8, 8)                        \
    X(6, X86_XSAVE_ZMM_HI256_OFFSET, vec[0].q[4], 32, sizeof(X86Vector), 16, 8) \
    X(7, X86_XSAVE_HI16_ZMM_OFFSET, vec[16].q[0], 64, sizeof(X86Vector), 16, 0) \
    X(9, X86_XSAVE_PKRU_OFFSET, pkru, 8, 8, 1, 1)                               \
    X(11, 0, cet_control[1], 16, 16, 1, 1)                                      \
    X(12, 0, pl_ssp[0], 24, 24, 1, 1)                                           \
    X86_UINTR_XSAVE_COMPONENT(X)                                                \
    X86_AMX_XSAVE_COMPONENTS(X)                                                 \
    X86_APX_XSAVE_COMPONENT(X)

static inline X86XSaveComponent x86_xsave_component(unsigned index) {
    switch (index) {
#define COMPONENT(bit, offset, member, width, stride, regs, legacy) \
    case bit:                                                       \
        return (X86XSaveComponent){offset, (width) * (regs), (1U << bit) & X86_XSTATE_ACE};
        X86_XSAVE_COMPONENTS(COMPONENT)
#undef COMPONENT
    default:
        return (X86XSaveComponent){0};
    }
}

static inline unsigned x86_xsave_size(uint64_t features) {
    unsigned size = X86_XSAVE_YMM_OFFSET;
    for (features &= ~(uint64_t)(X86_XSTATE_X87 | X86_XSTATE_SSE);
         features; features &= features - 1) {
        X86XSaveComponent layout = x86_xsave_component(ctz64(features));
        size = MAX(size, layout.offset + layout.size);
    }
    return size;
}

static inline unsigned x86_xsave_compact_size(uint64_t features) {
    unsigned size = X86_XSAVE_YMM_OFFSET;
    for (features &= ~(uint64_t)(X86_XSTATE_X87 | X86_XSTATE_SSE);
         features; features &= features - 1) {
        X86XSaveComponent layout = x86_xsave_component(ctz64(features));
        if (layout.align64) {
            size = ROUND_UP(size, 64);
        }
        size += layout.size;
    }
    return size;
}

static inline uint64_t x86_xstate_inuse(const CPUArchState* a, uint64_t enabled) {
    static const uint64_t initial_bounds[4][2];
    if ((enabled & X86_XSTATE_BNDREGS) && !memcmp(a->bounds, initial_bounds, sizeof(a->bounds))) {
        enabled &= ~X86_XSTATE_BNDREGS;
    }
    if (!(a->bndcfgu | a->bndstatus)) {
        enabled &= ~X86_XSTATE_BNDCSR;
    }
    if (!a->pkru) {
        enabled &= ~X86_XSTATE_PKRU;
    }
    if (!(a->cet_control[1] | a->pl_ssp[3])) {
        enabled &= ~X86_XSTATE_CET_U;
    }
    if (!(a->pl_ssp[0] | a->pl_ssp[1] | a->pl_ssp[2])) {
        enabled &= ~X86_XSTATE_CET_S;
    }
#ifdef TARGET_X86_64
    const X86UserInterrupts* u = &a->uintr;
    if (!(u->request | u->handler | u->stack_adjust | u->misc | u->posted_desc | u->target_table) && !u->uif) {
        enabled &= ~X86_XSTATE_UINTR;
    }
    static const X86Vector initial_scale = {.b = {[0 ... 63] = X86_ACE_SCALE_INIT}};
    if (!a->tilecfg[0]) {
        enabled &= ~X86_XSTATE_TILECFG;
    }
    if (!a->tile_in_use) {
        enabled &= ~X86_XSTATE_TILEDATA;
    }
    if ((enabled & X86_XSTATE_SCALEDATA) &&
        !memcmp(&a->scaledata[0], &initial_scale, sizeof(initial_scale)) &&
        !memcmp(&a->scaledata[1], &initial_scale, sizeof(initial_scale))) {
        enabled &= ~X86_XSTATE_SCALEDATA;
    }
#endif
    return enabled;
}

typedef enum X86XStateOperation {
    X86_XSAVE,
    X86_XSAVEOPT,
    X86_XSAVEC,
    X86_XSAVES,
    X86_XRSTOR,
    X86_XRSTORS,
} X86XStateOperation;

__attribute__((visibility("hidden"))) void x86_fxstate_transfer(CPUState* cpu, uint64_t ea, bool wide, bool restore);
__attribute__((visibility("hidden"))) void x86_xstate_transfer(CPUState* cpu, uint64_t ea, uint64_t requested, bool wide,
                                                               X86XStateOperation operation);
#ifdef CONFIG_USER_ONLY
void x86_legacy_fpstate_transfer(CPUState* cpu, uint64_t ea, bool restore);
#endif

#endif
