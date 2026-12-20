#include "qemu/osdep.h"
#include "exec/interp-memory.h"
#include "insns.h"
#include "xstate.h"
#include "x87.h"

typedef struct X86XSaveTransfer {
    unsigned offset, arch_offset, width, stride;
    unsigned regs, legacy_regs;
} X86XSaveTransfer;

static const X86XSaveTransfer xsave_transfers[] = {
#define COMPONENT(bit, offset, member, width, stride, regs, legacy) \
    [bit] = {offset, offsetof(CPUArchState, member), width, stride, regs, legacy},
    X86_XSAVE_COMPONENTS(COMPONENT)
#undef COMPONENT
};

static const uint64_t xcomp_compacted = UINT64_C(1) << 63;

static unsigned xsave_offset(unsigned index, uint64_t format) {
    if (!(format & xcomp_compacted)) {
        return xsave_transfers[index].offset;
    }
    unsigned offset = x86_xsave_compact_size(format & ((UINT64_C(1) << index) - 1));
    return x86_xsave_component(index).align64 ? ROUND_UP(offset, 64) : offset;
}

#ifdef TARGET_X86_64
static void xsave_tile_component(CPUState* cpu, uint64_t addr, unsigned index,
                                 bool present, bool restore) {
    CPUArchState* a = cpu_env(cpu);
    if (index == 17) {
        if (!restore) {
            interp_store_bytes(cpu, addr, a->tilecfg, sizeof(a->tilecfg));
        } else if (present) {
            uint8_t config[X86_AMX_CFG_BYTES];
            interp_load_bytes(cpu, addr, config, sizeof(config), MMU_DATA_LOAD);
            if (!x86_amx_load_config(a, config, true)) {
                /* XRSTOR initializes invalid TILECFG without changing TILEDATA. */
                memset(a->tilecfg, 0, sizeof(a->tilecfg));
            }
        } else {
            memset(a->tilecfg, 0, sizeof(a->tilecfg));
        }
        return;
    }
    if (restore && !present) {
        memset(a->tile, 0, sizeof(a->tile));
        a->tile_in_use = 0;
        return;
    }
    for (unsigned t = 0; t < X86_AMX_TILES; t++) {
        for (unsigned r = 0; r < X86_AMX_ROWS; r++, addr += X86_AMX_ROW_BYTES) {
            if (restore) {
                interp_load_bytes(cpu, addr, x86_tile_dest(a, t)[r], X86_AMX_ROW_BYTES, MMU_DATA_LOAD);
            } else {
                static const uint8_t zero[X86_AMX_ROW_BYTES];
                const uint8_t* row = a->xfd & X86_XSTATE_TILEDATA ? zero : x86_tile(a, t)[r];
                interp_store_bytes(cpu, addr, row, X86_AMX_ROW_BYTES);
            }
        }
    }
    if (restore) {
        a->tile_in_use = (1U << X86_AMX_TILES) - 1;
    }
}

static void xsave_scaledata(CPUState* cpu, uint64_t addr, bool present, bool restore) {
    static const X86Vector initial = {.b = {[0 ... 63] = X86_ACE_SCALE_INIT}};
    CPUArchState* a = cpu_env(cpu);
    for (unsigned i = 0; i < 2; i++, addr += sizeof(initial)) {
        if (restore) {
            if (present) {
                interp_load_words(cpu, addr, a->scaledata[i].q, sizeof(initial));
            } else {
                a->scaledata[i] = initial;
            }
        } else {
            const X86Vector* src = a->xfd & X86_XSTATE_TILEDATA ? &initial : &a->scaledata[i];
            interp_store_words(cpu, addr, src->q, sizeof(initial));
        }
    }
}
#endif

static void xsave_extended(CPUState* cpu, uint64_t ea, uint64_t mask,
                           uint64_t present, uint64_t format, bool restore) {
    CPUArchState* a = cpu_env(cpu);
    for (mask &= ~(uint64_t)(X86_XSTATE_X87 | X86_XSTATE_SSE); mask; mask &= mask - 1) {
        unsigned index = ctz64(mask);
        uint64_t addr = ea + xsave_offset(index, format);
        if ((1U << index) == X86_XSTATE_BNDCSR) {
            if (!restore) {
                cpu_st(cpu, addr, 8, a->bndcfgu);
                cpu_st(cpu, addr + 8, 8, a->bndstatus);
            } else if (present & X86_XSTATE_BNDCSR) {
                uint64_t config = cpu_ld(cpu, addr, 8);
                a->bndstatus = cpu_ld(cpu, addr + 8, 8);
                a->bndcfgu = x86_canonicalize(a, config & ~UINT64_C(0xffc));
            } else {
                a->bndcfgu = a->bndstatus = 0;
            }
            continue;
        }
        if ((1U << index) == X86_XSTATE_PKRU) {
            if (!restore) {
                cpu_st(cpu, addr, 4, a->pkru);
            }
            continue;
        }
        if ((1U << index) == X86_XSTATE_CET_U) {
            if (!restore) {
                cpu_st(cpu, addr, 8, a->cet_control[1]);
                cpu_st(cpu, addr + 8, 8, a->pl_ssp[3]);
            } else {
                uint64_t value = present & X86_XSTATE_CET_U ? cpu_ld(cpu, addr, 8) : 0;
                uint64_t ssp = (present & X86_XSTATE_CET_U) && x86_has(a, X86_FEAT_CET_SHSTK)
                                   ? cpu_ld(cpu, addr + 8, 8)
                                   : 0;
                if (!x86_cet_control_valid(a, value) || (ssp & 3) || x86_canonicalize(a, ssp) != ssp) {
                    x86_fault(cpu, 13, 0);
                }
                a->cet_control[1] = value;
                a->pl_ssp[3] = ssp;
            }
            continue;
        }
        if ((1U << index) == X86_XSTATE_CET_S) {
            if (!restore) {
                interp_store_words(cpu, addr, a->pl_ssp, 3 * sizeof(uint64_t));
            } else {
                uint64_t ssps[3] = {0};
                if (present & X86_XSTATE_CET_S) {
                    interp_load_words(cpu, addr, ssps, sizeof(ssps));
                    for (unsigned cpl = 0; cpl < ARRAY_SIZE(ssps); cpl++) {
                        if ((ssps[cpl] & 3) || x86_canonicalize(a, ssps[cpl]) != ssps[cpl]) {
                            x86_fault(cpu, 13, 0);
                        }
                    }
                }
                memcpy(a->pl_ssp, ssps, sizeof(ssps));
            }
            continue;
        }
#ifdef TARGET_X86_64
        if ((1U << index) == X86_XSTATE_UINTR) {
            x86_uintr_xstate(cpu, addr, restore, (present & X86_XSTATE_UINTR) != 0);
            continue;
        }
        if (index == 17 || index == 18) {
            xsave_tile_component(cpu, addr, index, present & (UINT64_C(1) << index), restore);
            continue;
        }
        if (index == 20) {
            xsave_scaledata(cpu, addr, present & X86_XSTATE_SCALEDATA, restore);
            continue;
        }
#endif
        const X86XSaveTransfer* transfer = &xsave_transfers[index];
        unsigned regs = a->long_mode ? transfer->regs : transfer->legacy_regs;
        uint8_t* reg = (uint8_t*)a + transfer->arch_offset;
        for (unsigned i = 0; i < regs; i++, reg += transfer->stride, addr += transfer->width) {
            if (!restore) {
                interp_store_words(cpu, addr, (const uint64_t*)reg, transfer->width);
            } else if (present & (UINT64_C(1) << index)) {
                interp_load_words(cpu, addr, (uint64_t*)reg, transfer->width);
            } else {
                memset(reg, 0, transfer->width);
            }
        }
    }
}

/* Legacy FXSAVE/FXRSTOR layout (QEMU target/i386/tcg/fpu_helper.c).
 * XMM occupies only the low two qwords in each per-vCPU vector register. */
static void vector_state(CPUState* cpu, uint64_t ea, unsigned first_qword, bool restore) {
    unsigned regs = cpu_env(cpu)->long_mode ? 16 : 8;
    for (unsigned i = 0; i < regs; i++, ea += 16) {
        if (restore) {
            interp_load_words(cpu, ea, x86_vec_dest(cpu_env(cpu), i)->q + first_qword, 16);
        } else {
            interp_store_words(cpu, ea, x86_vec(cpu_env(cpu), i)->q + first_qword, 16);
        }
    }
}

static void fx_x87_registers(CPUState* cpu, uint64_t ea, bool wide, bool restore) {
    CPUArchState* a = cpu_env(cpu);
    if (restore) {
        a->fcw = cpu_ld(cpu, ea, 2);
        a->fsw = cpu_ld(cpu, ea + 2, 2);
        a->fp_valid = cpu_ld(cpu, ea + 4, 1);
        a->fop = cpu_ld(cpu, ea + 6, 2) & 0x7ff;
        a->fip = cpu_ld(cpu, ea + 8, wide ? 8 : 4);
        a->fdp = cpu_ld(cpu, ea + 16, wide ? 8 : 4);
    } else {
        cpu_st(cpu, ea, 2, a->fcw);
        cpu_st(cpu, ea + 2, 2, a->fsw);
        cpu_st(cpu, ea + 4, 2, a->fp_valid);
        cpu_st(cpu, ea + 6, 2, a->fop);
        cpu_st(cpu, ea + 8, 8, wide ? a->fip : (uint32_t)a->fip);
        cpu_st(cpu, ea + 16, 8, wide ? a->fdp : (uint32_t)a->fdp);
    }
    for (unsigned i = 0; i < 8; i++) {
        unsigned r = st_index(a, i);
        uint64_t slot = ea + 32 + i * 16;
        if (restore) {
            uint64_t words[2];
            interp_load_words(cpu, slot, words, 10);
            *x86_fp_dest(a, r) = make_floatx80(words[1], words[0]);
        } else {
            floatx80 v = x86_fp(a, r);
            const uint64_t words[] = {v.low, v.high};
            interp_store_words(cpu, slot, words, 10);
        }
    }
}

void x86_fxstate_transfer(CPUState* cpu, uint64_t ea, bool wide, bool restore) {
    CPUArchState* a = cpu_env(cpu);
    if (a->cr[0] & 12) {
        x86_fault(cpu, 7, 0);
    }
    if (ea & 15) {
        x86_fault(cpu, 13, 0);
    }
    x86_probe(cpu, ea, 512, !restore);
    bool sse_enabled = a->cr[4] & (1U << 9);
    if (sse_enabled) {
        if (restore) {
            uint32_t mxcsr = cpu_ld(cpu, ea + 24, 4);
            if (mxcsr >> 16) {
                x86_fault(cpu, 13, 0);
            }
            a->mxcsr = mxcsr;
        } else {
            cpu_st(cpu, ea + 24, 4, a->mxcsr);
            cpu_st(cpu, ea + 28, 4, 0xffff);
        }
        vector_state(cpu, ea + 160, 0, restore);
    }
    fx_x87_registers(cpu, ea, wide, restore);
}

static void clear_vector_state(CPUArchState* a, unsigned first_qword) {
    unsigned regs = a->long_mode ? 16 : 8;

    for (unsigned i = 0; i < regs; i++) {
        X86Vector* dst = x86_vec_dest(a, i);
        dst->q[first_qword] = 0;
        dst->q[first_qword + 1] = 0;
    }
}

void x86_xstate_transfer(CPUState* cpu, uint64_t ea, uint64_t requested, bool wide,
                         X86XStateOperation operation) {
    CPUArchState* a = cpu_env(cpu);
    bool supervisor = operation == X86_XSAVES || operation == X86_XRSTORS;
    uint64_t enabled = a->xcr0 & x86_supported_xcr0(a);
#ifdef TARGET_X86_64
    if (supervisor) {
        enabled |= a->xss & x86_supported_xss(a);
    }
#endif
    uint64_t rfbm = requested & enabled;
    uint64_t header = ea + X86_XSAVE_HEADER;

    if (!x86_has(a, X86_FEAT_XSAVE) || !(a->cr[4] & X86_CR4_OSXSAVE) || (supervisor && !x86_has_xsaves(a))) {
        x86_fault(cpu, 6, 0);
    }
    if (supervisor && x86_cpl(a)) {
        x86_fault(cpu, 13, 0);
    }
    if (a->cr[0] & 8) {
        x86_fault(cpu, 7, 0);
    }
    if (ea & 63) {
        x86_fault(cpu, 13, 0);
    }
    if (operation != X86_XRSTOR && operation != X86_XRSTORS) {
        bool compact = operation == X86_XSAVEC || operation == X86_XSAVES;
        uint64_t format = compact ? xcomp_compacted | rfbm : 0;
        uint64_t inuse = x86_xstate_inuse(a, rfbm);
#ifdef TARGET_X86_64
        inuse &= ~x86_xfd_disabled(a);
#endif
        uint64_t written = compact ? inuse : rfbm;
        if (operation == X86_XSAVEOPT) {
            written &= inuse | ~(uint64_t)(X86_XSTATE_ACE | X86_XSTATE_PKRU | X86_XSTATE_MPX);
        }
        unsigned size = x86_xsave_size(written);
        if (compact) {
            unsigned last = 64 - clz64(written);
            size = x86_xsave_compact_size(rfbm & ((UINT64_C(1) << last) - 1));
        }
        x86_probe(cpu, ea, size, true);
        uint64_t state = compact ? 0 : cpu_ld(cpu, header, 8);

        if (rfbm & X86_XSTATE_X87) {
            fx_x87_registers(cpu, ea, wide, false);
        }
        if (rfbm & X86_XSTATE_SSE) {
            cpu_st(cpu, ea + 24, 4, a->mxcsr);
            cpu_st(cpu, ea + 28, 4, 0xffff);
            vector_state(cpu, ea + 160, 0, false);
        }
        xsave_extended(cpu, ea, written, 0, format, false);
        cpu_st(cpu, header, 8, (state & ~rfbm) | inuse);
        if (compact) {
            cpu_st(cpu, header + 8, 8, format);
        }
        return;
    }

    x86_probe(cpu, ea, X86_XSAVE_YMM_OFFSET, false);
    uint64_t state = cpu_ld(cpu, header, 8);
    uint64_t format = cpu_ld(cpu, header + 8, 8);
    bool compact = format & xcomp_compacted;
    if ((state & ~enabled) || cpu_ld(cpu, header + 16, 8) || (supervisor && !compact) ||
        (format && (!compact || !x86_has_xsavec(a))) ||
        (compact && ((format & ~(enabled | xcomp_compacted)) || (state & ~format)))) {
        x86_fault(cpu, 13, 0);
    }
    if (compact) {
        for (unsigned offset = 24; offset < 64; offset += 8) {
            if (cpu_ld(cpu, header + offset, 8)) {
                x86_fault(cpu, 13, 0);
            }
        }
    }
    uint64_t load = state & rfbm;
#ifdef TARGET_X86_64
    x86_check_xfd(cpu, load);
#endif
    uint64_t extended = load & ~(uint64_t)(X86_XSTATE_X87 | X86_XSTATE_SSE);
    for (; extended; extended &= extended - 1) {
        unsigned index = ctz64(extended);
        x86_probe(cpu, ea + xsave_offset(index, format), x86_xsave_component(index).size, false);
    }
    uint32_t mxcsr = a->mxcsr;
    if (rfbm & X86_XSTATE_SSE) {
        mxcsr = compact && !(load & X86_XSTATE_SSE) ? 0x1f80 : cpu_ld(cpu, ea + 24, 4);
        if (mxcsr >> 16) {
            x86_fault(cpu, 13, 0);
        }
    }
    if (rfbm & X86_XSTATE_X87) {
        if (load & X86_XSTATE_X87) {
            fx_x87_registers(cpu, ea, wide, true);
        } else {
            a->fcw = 0x37f;
            a->fsw = a->fp_valid = a->fop = 0;
            a->fip = a->fdp = 0;
            memset(a->fp, 0, sizeof(a->fp));
        }
        x86_x87_configure(a);
    }
    if (rfbm & X86_XSTATE_SSE) {
        a->mxcsr = mxcsr;
        if (load & X86_XSTATE_SSE) {
            vector_state(cpu, ea + 160, 0, true);
        } else {
            clear_vector_state(a, 0);
        }
    }
    xsave_extended(cpu, ea, rfbm, load, format, true);
    if (rfbm & X86_XSTATE_PKRU) {
        /* The old permissions apply to every memory access in XRSTOR. */
        uint32_t pkru = load & X86_XSTATE_PKRU
                            ? cpu_ld(cpu, ea + xsave_offset(9, format), 4)
                            : 0;
        x86_write_pkru(cpu, pkru);
    }
}
