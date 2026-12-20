/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Scalar A64 extensions available at EL0. */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/host-utils.h"
#include "qemu/crc32.h"
#include "insns.h"

static bool crc32(DisasContext* ctx, arg_rrr_e* p, const uint32_t table[256]) {
    if (!dc_isar_feature(aa64_crc32, ctx)) {
        return false;
    }

    CPUArchState* a = cpu_env(ctx->cpu);
    uint64_t data = reg(a, p->rm);
    uint32_t crc = reg(a, p->rn);

    /* CRC instructions consume the low bytes first and preserve the raw CRC. */
    putreg(a, p->rd, crc32_update_le(crc, data, 1U << p->esz, table), 32);
    return true;
}

TRANS(CRC32, crc32(ctx, p, crc32_ieee))
TRANS(CRC32C, crc32(ctx, p, crc32_castagnoli))

static bool minmax(DisasContext* ctx, unsigned rd, unsigned rn, unsigned sf,
                   uint64_t rhs, bool signed_compare, bool maximum) {
    if (!dc_isar_feature(aa64_cssc, ctx)) {
        return false;
    }

    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = sf ? 64 : 32;
    uint64_t lhs = reg(a, rn) & ones(bits);
    rhs &= ones(bits);
    bool greater = signed_compare ? sext(lhs, bits) > sext(rhs, bits) : lhs > rhs;

    putreg(a, rd, greater == maximum ? lhs : rhs, bits);
    return true;
}

#define MINMAX(name, sign, max)                                                             \
    TRANS(name, minmax(ctx, p->rd, p->rn, p->sf, reg(cpu_env(ctx->cpu), p->rm), sign, max)) \
    TRANS(name##_i, minmax(ctx, p->rd, p->rn, p->sf, p->imm, sign, max))
MINMAX(SMAX, true, true)
MINMAX(SMIN, true, false)
MINMAX(UMAX, false, true)
MINMAX(UMIN, false, false)
#undef MINMAX

#define CSSC_UNARY(name, value)                    \
    A64_HANDLER(name) {                            \
        if (!dc_isar_feature(aa64_cssc, ctx)) {    \
            return false;                          \
        }                                          \
        CPUArchState* a = cpu_env(ctx->cpu);       \
        unsigned bits = p->sf ? 64 : 32;           \
        uint64_t src = reg(a, p->rn) & ones(bits); \
        putreg(a, p->rd, (value), bits);           \
        return true;                               \
    }
CSSC_UNARY(CTZ, src ? ctz64(src) : bits)
CSSC_UNARY(CNT, ctpop64(src))
CSSC_UNARY(ABS, sext(src, bits) < 0 ? -src : src)
#undef CSSC_UNARY

A64_HANDLER(CFINV) {
    if (!dc_isar_feature(aa64_flagm, ctx)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    update_nzcv(a, C_FLAG, ~get_nzcv(a));
    return true;
}

A64_HANDLER(RMIF) {
    if (!dc_isar_feature(aa64_flagm, ctx)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    uint64_t mask = (uint64_t)p->mask << 28;
    uint64_t value = ror64(reg(a, p->rn), p->imm);

    update_nzcv(a, mask, value << 28);
    return true;
}

static bool setf(DisasContext* ctx, unsigned rn, unsigned bits) {
    if (!dc_isar_feature(aa64_flagm, ctx)) {
        return false;
    }

    CPUArchState* a = cpu_env(ctx->cpu);
    uint64_t value = reg(a, rn);
    bool negative = (value >> (bits - 1)) & 1;
    bool overflow = ((value >> bits) & 1) != negative;
    uint64_t flags = (negative ? N_FLAG : 0) |
                     (!(value & ones(bits)) ? Z_FLAG : 0) |
                     (overflow ? V_FLAG : 0);

    update_nzcv(a, N_FLAG | Z_FLAG | V_FLAG, flags);
    return true;
}

TRANS(SETF8, setf(ctx, p->rn, 8))
TRANS(SETF16, setf(ctx, p->rn, 16))

A64_HANDLER(XAFLAG) {
    if (!dc_isar_feature(aa64_flagm2, ctx)) {
        return false;
    }

    CPUArchState* a = cpu_env(ctx->cpu);
    bool c = get_nzcv(a) & C_FLAG;
    bool z = get_nzcv(a) & Z_FLAG;
    uint64_t flags = (!c && !z ? N_FLAG : 0) | (c && z ? Z_FLAG : 0) |
                     (c || z ? C_FLAG : 0) | (!c && z ? V_FLAG : 0);

    set_nzcv(a, flags);
    return true;
}

A64_HANDLER(AXFLAG) {
    if (!dc_isar_feature(aa64_flagm2, ctx)) {
        return false;
    }

    CPUArchState* a = cpu_env(ctx->cpu);
    bool v = get_nzcv(a) & V_FLAG;
    uint64_t flags = (!v ? get_nzcv(a) & C_FLAG : 0) |
                     (v || (get_nzcv(a) & Z_FLAG) ? Z_FLAG : 0);

    set_nzcv(a, flags);
    return true;
}

static bool compare_and_branch(DisasContext* ctx, unsigned cc, unsigned rt,
                               uint64_t rhs, unsigned bits, int offset, bool immediate) {
    if (!dc_isar_feature(aa64_cmpbr, ctx) || cc == 4 || cc == 5) {
        return false;
    }

    uint64_t lhs = reg(cpu_env(ctx->cpu), rt) & ones(bits);
    rhs &= ones(bits);
    int64_t slhs = sext(lhs, bits), srhs = sext(rhs, bits);
    bool taken;

    switch (cc) {
    case 0:
        taken = slhs > srhs;
        break;
    case 1:
        taken = immediate ? slhs < srhs : slhs >= srhs;
        break;
    case 2:
        taken = lhs > rhs;
        break;
    case 3:
        taken = immediate ? lhs < rhs : lhs >= rhs;
        break;
    case 6:
        taken = lhs == rhs;
        break;
    default:
        taken = lhs != rhs;
        break;
    }
    if (taken) {
        ctx->next_pc = cpu_env(ctx->cpu)->pc + offset;
    }
    return true;
}

TRANS(CB_cond, compare_and_branch(ctx, p->cc, p->rt, reg(cpu_env(ctx->cpu), p->rm),
                                  8U << p->esz, p->imm, false))
TRANS(CB_cond_imm, compare_and_branch(ctx, p->cc, p->rt, p->imm6,
                                      p->sf ? 64 : 32, p->imm9, true))

A64_HANDLER(MSR_i_DIT) {
    if (!dc_isar_feature(aa64_dit, ctx)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    a->pstate = (a->pstate & ~A64_PSTATE_DIT) | ((p->imm & 1) ? A64_PSTATE_DIT : 0);
    return true;
}

A64_HANDLER(MSR_i_SBSS) {
    if (!dc_isar_feature(aa64_ssbs, ctx)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    a->pstate = (a->pstate & ~A64_PSTATE_SSBS) | ((p->imm & 1) ? A64_PSTATE_SSBS : 0);
    return true;
}

static bool extension_barrier(bool enabled) {
    if (!enabled) {
        return false;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return true;
}

TRANS(SB, extension_barrier(dc_isar_feature(aa64_sb, ctx)))
TRANS(DSB_nXS, extension_barrier(dc_isar_feature(aa64_xs, ctx)))
/* Linux-user wait hints return without entering a low-power state. */
TRANS(WFET, dc_isar_feature(aa64_wfxt, ctx))
TRANS(WFIT, dc_isar_feature(aa64_wfxt, ctx))
