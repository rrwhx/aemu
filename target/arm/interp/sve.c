/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "qemu/osdep.h"
#include "qemu/bit-permute.h"
#include "qemu/bitops.h"
#include "qemu/host-utils.h"
#include "qemu/isa-crypto.h"
#include "exec/interp-memory.h"
#ifdef CONFIG_USER_ONLY
#include "linux-user/mmap.h"
#endif
#include "estimate.h"
#include "fp.h"

static int sve_store_word(DisasContext* ctx, int wide) {
    return 10 + wide;
}

static int sve_indexed_esz(DisasContext* ctx, int wide) {
    return 2 + wide;
}

#include "decode-sve.c.inc"

/* Use the effective ZFR0 fields when selecting instruction forms.
 * Streaming access and the current vector length are checked separately. */
static unsigned sve_field(const DisasContext* ctx, A64ZFRField field) {
    return extract64(GET_IDREG(&cpu_env(ctx->cpu)->cfg.isar, ID_AA64ZFR0), field, 4);
}

static bool sve2(const DisasContext* ctx) {
    return sve_field(ctx, A64_ZFR_SVEVER) >= 1;
}
static bool sve2p1(const DisasContext* ctx) {
    return sve_field(ctx, A64_ZFR_SVEVER) >= 2;
}
static bool sve2p2(const DisasContext* ctx) {
    return sve_field(ctx, A64_ZFR_SVEVER) >= 3;
}

/* Keep allocation checks ahead of all register and memory side effects. */
#define SVE_TRANS(name, available)                                       \
    static inline bool do_##name(DisasContext* ctx, arg_SVE_##name* p);  \
    static bool trans_SVE_##name(DisasContext* ctx, arg_SVE_##name* p) { \
        return (available) && do_##name(ctx, p);                         \
    }                                                                    \
    static inline bool do_##name(DisasContext* ctx, arg_SVE_##name* p)

typedef uint64_t SVEPredicate[A64_SVE_MAX_VL / 64];
typedef uint64_t SVEVector[A64_SVE_MAX_VL / 8];

static unsigned element_bits(unsigned esz) {
    return 8U << esz;
}

static void clear_predicate_after(SVEPredicate p, unsigned limit) {
    unsigned words = limit / 64;

    if (limit % 64) {
        p[words] &= ones(limit % 64);
        words++;
    }
    memset(p + words, 0, sizeof(SVEPredicate) - words * sizeof(p[0]));
}

int a64_sve_set_vl(CPUArchState* a, uint64_t request) {
    if (!a->sve_vl || request > 8192 || request % 16) {
        return -EINVAL;
    }
    unsigned vl = a64_select_vl(a->cfg.sve_vq, request);
    if (vl < a->sve_vl) {
        for (unsigned i = 0; i < ARRAY_SIZE(a->v); i++) {
            memset(vreg_dest(a, i) + vl / 8, 0, sizeof(SVEVector) - vl);
        }
        for (unsigned i = 0; i < ARRAY_SIZE(a->sve_p); i++) {
            clear_predicate_after(preg_dest(a, i), vl);
        }
    }
    a->sve_vl = vl;
    return vl;
}

static void z_write(CPUArchState* a, unsigned rd, const SVEVector out) {
    memcpy(vreg_dest(a, rd), out, a64_vector_length(a));
}

static void p_set(SVEPredicate p, unsigned byte) {
    p[byte / 64] |= UINT64_C(1) << (byte % 64);
}

static unsigned p_next(const SVEPredicate p, unsigned start, unsigned end, unsigned step) {
    for (unsigned i = start; i < end; i += step) {
        if (a64_predicate_active(p, i)) {
            return i;
        }
    }
    return end;
}

static int p_last(const SVEPredicate p, unsigned end, unsigned step) {
    for (int i = (int)end - (int)step; i >= 0; i -= (int)step) {
        if (a64_predicate_active(p, i)) {
            return i;
        }
    }
    return -1;
}

static void p_range(SVEPredicate p, unsigned start, unsigned end, unsigned esz) {
    memset(p, 0, sizeof(SVEPredicate));
    for (unsigned i = start << esz; i < end << esz; i += 1U << esz) {
        p_set(p, i);
    }
}

static void p_test(CPUArchState* a, const SVEPredicate p, const SVEPredicate guard) {
    uint64_t flags = Z_FLAG | C_FLAG;
    bool first = true;

    for (unsigned i = 0; i < DIV_ROUND_UP(a64_vector_length(a), 64); i++) {
        uint64_t g = guard[i];
        uint64_t d = p[i] & g;
        if (!g) {
            continue;
        }
        if (first && (d & (g & -g))) {
            flags |= N_FLAG;
        }
        if (d) {
            flags &= ~Z_FLAG;
        }
        unsigned last = 63 - __builtin_clzll(g);
        flags = (flags & ~C_FLAG) | ((d >> last & 1) ? 0 : C_FLAG);
        first = false;
    }
    set_nzcv(a, flags);
}

static unsigned pattern_count(unsigned count, unsigned pat) {
    if (pat == 0) {
        return 1U << (31 - __builtin_clz(count)); /* POW2 */
    }
    if (pat <= 13) {
        unsigned required = pat <= 8 ? pat : 16U << (pat - 9);
        return count >= required ? required : 0;
    }
    switch (pat) {
    case 29:
        return count - count % 4;
    case 30:
        return count - count % 3;
    case 31:
        return count;
    default:
        return 0;
    }
}

static bool trans_SVE_RDVL(DisasContext* ctx, arg_SVE_RDVL* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    putreg(a, p->rd, (uint64_t)p->imm * a64_vector_length(a), 64);
    return true;
}

static bool trans_SVE_ADDVL(DisasContext* ctx, arg_SVE_ADDVL* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned scale = p->spaced ? a64_vector_length(a) / 8 : a64_vector_length(a);
    putreg_sp(a, p->rd, reg_sp(a, p->rn) + (uint64_t)p->imm * scale, 64);
    return true;
}

static bool trans_SVE_ECOUNT(DisasContext* ctx, arg_SVE_ECOUNT* p) {
    if (!p->inc && p->dec) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    uint64_t result = pattern_count(a64_vector_length(a) >> p->esz, p->pat) * (p->imm + 1);
    if (p->inc) {
        result = reg(a, p->rd) + (p->dec ? -result : result);
    }
    putreg(a, p->rd, result, 64);
    return true;
}

typedef enum SVECountMode { SVE_COUNT_WRAP,
                            SVE_COUNT_SIGNED,
                            SVE_COUNT_UNSIGNED } SVECountMode;

static void sve_adjust_count(CPUArchState* a, unsigned rd, unsigned esz, int delta, SVECountMode mode) {
    uint64_t* dst = vreg_dest(a, rd);
    unsigned bits = element_bits(esz);
    for (unsigned i = 0; i < (a64_vector_length(a) >> esz); i++) {
        uint64_t value = lane(dst, i, bits);
        if (mode == SVE_COUNT_WRAP) {
            value += delta;
        } else {
            bool uns = mode == SVE_COUNT_UNSIGNED;
            __int128 wide = uns ? (__int128)value : sext(value, bits);
            value = aarch64_saturate(NULL, wide + delta, bits, uns);
        }
        set_lane(dst, i, bits, value);
    }
}

static bool trans_SVE_ECOUNT_V(DisasContext* ctx, arg_SVE_ECOUNT_V* p) {
    if (!p->esz) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    int count = pattern_count(a64_vector_length(a) >> p->esz, p->pat) * (p->imm + 1);
    sve_adjust_count(a, p->rd, p->esz, p->dec ? -count : count, SVE_COUNT_WRAP);
    return true;
}

static bool trans_SVE_PTRUE(DisasContext* ctx, arg_SVE_PTRUE* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned count = a64_vector_length(a) >> p->esz;
    unsigned active = pattern_count(count, p->pat);
    p_range(preg_dest(a, p->rd), 0, active, p->esz);
    if (p->s) {
        set_nzcv(a, (active ? N_FLAG : Z_FLAG | C_FLAG));
    }
    return true;
}

static bool trans_SVE_PFALSE(DisasContext* ctx, arg_SVE_PFALSE* p) {
    memset(preg_dest(cpu_env(ctx->cpu), p->rd), 0, sizeof(SVEPredicate));
    return true;
}

static bool trans_SVE_PTEST(DisasContext* ctx, arg_SVE_PTEST* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    p_test(a, preg(a, p->rn), preg(a, p->pg));
    return true;
}

static unsigned count_predicate(const CPUArchState* a, unsigned pn, unsigned pg, unsigned esz) {
    unsigned count = 0;
    for (unsigned i = 0; i < a64_vector_length(a); i += 1U << esz) {
        count += a64_predicate_active(preg(a, pn), i) && a64_predicate_active(preg(a, pg), i);
    }
    return count;
}

static bool trans_SVE_CNTP(DisasContext* ctx, arg_SVE_CNTP* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    putreg(a, p->rd, count_predicate(a, p->rn, p->pg, p->esz), 64);
    return true;
}

static bool trans_SVE_SATCOUNT(DisasContext* ctx, arg_SVE_SATCOUNT* p) {
    if (p->vector && !p->esz) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    int count = p->pg >= 0 ? count_predicate(a, p->pg, p->pg, p->esz) : pattern_count(a64_vector_length(a) >> p->esz, p->pat) * (p->imm + 1);
    int delta = p->dec ? -count : count;
    if (p->vector) {
        sve_adjust_count(a, p->rd, p->esz, delta, p->u ? SVE_COUNT_UNSIGNED : SVE_COUNT_SIGNED);
    } else {
        unsigned bits = p->wide ? 64 : 32;
        uint64_t x = reg(a, p->rd) & ones(bits);
        __int128 value = p->u ? (__int128)x : sext(x, bits);
        putreg(a, p->rd, aarch64_saturate(NULL, value + delta, bits, p->u), 64);
    }
    return true;
}

/* A predicate counter stores a run length, its element size, and inversion. */
A64PredicateCounter a64_read_predicate_counter(const CPUArchState* a, unsigned rn) {
    uint16_t encoded = preg(a, rn)[0];
    A64PredicateCounter counter = {0};
    if (encoded & 15) {
        /* The run spans up to four vectors with one extra bit for the size marker. */
        unsigned valid_bits = 64 - clz64(a64_vector_length(a) - 1) + 3;
        counter.esz = ctz32(encoded);
        unsigned count = (encoded & ones(valid_bits)) >> (counter.esz + 1);
        counter.bytes = count << counter.esz;
        counter.invert = (encoded >> 15) & 1;
    }
    return counter;
}

static void sve_write_counter(CPUArchState* a, unsigned rd, unsigned esz,
                              unsigned lanes, unsigned count, bool high) {
    uint64_t encoded = 0;
    if (count) {
        bool invert = high || count == lanes;
        unsigned run = invert ? lanes - count : count;
        encoded = (((run << 1) | 1) << esz) | ((uint64_t)invert << 15);
    }
    memset(preg_dest(a, rd), 0, sizeof(SVEPredicate));
    preg_dest(a, rd)[0] = encoded;
}

SVE_TRANS(PTRUE_COUNTER, sve2p1(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned lanes = a64_vector_length(a) >> p->esz;
    sve_write_counter(a, p->rd + 8, p->esz, lanes, lanes, false);
    return true;
}

SVE_TRANS(CNTP_COUNTER, sve2p1(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    A64PredicateCounter counter = a64_read_predicate_counter(a, p->rn);
    unsigned bytes = a64_vector_length(a) << (p->vl + 1);
    unsigned esz = MAX(counter.esz, p->esz);
    unsigned count = DIV_ROUND_UP(MIN(counter.bytes, bytes), 1U << esz);
    putreg(a, p->rd, counter.invert ? (bytes >> esz) - count : count, 64);
    return true;
}

SVE_TRANS(PEXT, sve2p1(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    A64PredicateCounter counter = a64_read_predicate_counter(a, p->rn + 8);
    unsigned esz = MAX(counter.esz, p->esz), lanes = a64_vector_length(a) >> esz;
    unsigned regs = 1 + p->pair;
    for (unsigned i = 0; i < regs; i++) {
        unsigned offset = (p->part * regs + i) * a64_vector_length(a);
        unsigned bytes = MIN(counter.bytes - MIN(counter.bytes, offset), a64_vector_length(a));
        unsigned count = DIV_ROUND_UP(bytes, 1U << esz);
        p_range(preg_dest(a, (p->rd + i) % 16), counter.invert ? count : 0,
                counter.invert ? lanes : count, esz);
    }
    return true;
}

SVE_TRANS(FIND_P, sve2p2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    SVEPredicate active;
    for (unsigned i = 0; i < ARRAY_SIZE(active); i++) {
        active[i] = preg(a, p->rn)[i] & preg(a, p->pg)[i];
    }
    int byte;
    if (p->last) {
        byte = p_last(active, a64_vector_length(a), 1U << p->esz);
    } else {
        byte = p_next(active, 0, a64_vector_length(a), 1U << p->esz);
        if (byte == a64_vector_length(a)) {
            byte = -1;
        }
    }
    putreg(a, p->rd, byte < 0 ? UINT64_MAX : (unsigned)byte >> p->esz, 64);
    return true;
}

SVE_TRANS(PSEL, sve2p1(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    uint64_t index = reg(a, p->rv + 12) + p->imm;
    unsigned i = index % (a64_vector_length(a) >> p->esz);
    if (!a64_predicate_active(preg(a, p->rm), i << p->esz)) {
        memset(preg_dest(a, p->rd), 0, sizeof(SVEPredicate));
    } else if (p->rd != p->rn) {
        memcpy(preg_dest(a, p->rd), preg(a, p->rn), sizeof(SVEPredicate));
    }
    return true;
}

static void sve_while_flags(CPUArchState* a, unsigned lanes, unsigned count, bool high) {
    uint64_t flags = 0;
    if (!count) {
        flags = Z_FLAG | C_FLAG;
    } else {
        if (!high || count == lanes) {
            flags |= N_FLAG;
        }
        if (!high && count != lanes) {
            flags |= C_FLAG;
        }
    }
    set_nzcv(a, flags);
}

static void sve_while_predicate(CPUArchState* a, unsigned rd, unsigned esz,
                                unsigned count, bool high, unsigned regs) {
    unsigned lanes = a64_vector_length(a) >> esz;
    sve_while_flags(a, lanes * regs, count, high);
    for (unsigned i = 0; i < regs; i++) {
        unsigned r = high ? rd + regs - 1 - i : rd + i;
        unsigned active = MIN(count, lanes);
        p_range(preg_dest(a, r), high ? lanes - active : 0, high ? lanes : active, esz);
        count -= active;
    }
}

SVE_TRANS(WHILE, p->scale ? sve2p1(ctx) : p->lt || sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = p->sf ? 64 : 32;
    unsigned regs = 1 << p->scale, lanes = (a64_vector_length(a) >> p->esz) * regs;
    uint64_t x = reg(a, p->rn) & ones(bits), y = reg(a, p->rm) & ones(bits);
    __int128 lhs = p->u ? (__int128)x : sext(x, bits);
    __int128 rhs = p->u ? (__int128)y : sext(y, bits);
    bool inclusive = p->eq == p->lt;
    __int128 span = (p->lt ? rhs - lhs : lhs - rhs) + inclusive;
    __int128 limit = p->lt ? (p->u ? (__int128)ones(bits) : (ones(bits) >> 1)) : (p->u ? (__int128)0 : -((__int128)1 << (bits - 1)));
    /* At an inclusive bound at the end of the integer range, wrapping
     * the scalar still satisfies the predicate for every lane. */
    unsigned count = inclusive && rhs == limit ? lanes : MIN(MAX(span, 0), lanes);
    if (p->counter) {
        sve_write_counter(a, p->rd + 8, p->esz, lanes, count, !p->lt);
        sve_while_flags(a, lanes, count, !p->lt);
    } else {
        sve_while_predicate(a, p->rd * regs, p->esz, count, !p->lt, regs);
    }
    return true;
}

SVE_TRANS(WHILEPTR, sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    uint64_t n = reg(a, p->rn), m = reg(a, p->rm);
    uint64_t sep = (m >= n ? m - n : p->rw ? n - m
                                           : 0) >>
                   p->esz;
    unsigned lanes = a64_vector_length(a) >> p->esz;
    sve_while_predicate(a, p->rd, p->esz, sep ? MIN(sep, lanes) : lanes, false, 1);
    return true;
}

static bool trans_SVE_CTERM(DisasContext* ctx, arg_SVE_CTERM* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = p->sf ? 64 : 32;
    uint64_t diff = (reg(a, p->rn) ^ reg(a, p->rm)) & ones(bits);
    bool stop = p->ne ? diff != 0 : diff == 0;
    uint64_t flags = stop ? N_FLAG : (get_nzcv(a) & C_FLAG) ? 0
                                                            : V_FLAG;
    update_nzcv(a, N_FLAG | V_FLAG, flags);
    return true;
}

static bool trans_SVE_PLOGIC(DisasContext* ctx, arg_SVE_PLOGIC* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned op = p->h * 4 + p->o * 2 + p->l;
    if (op == 3 && p->s) {
        return false;
    }
    SVEPredicate out = {0};
    for (unsigned i = 0; i < DIV_ROUND_UP(a64_vector_length(a), 64); i++) {
        uint64_t n = preg(a, p->rn)[i], m = preg(a, p->rm)[i], g = preg(a, p->pg)[i];
        uint64_t result;
        switch (op) {
        case 0:
            result = n & m;
            break;
        case 1:
            result = n & ~m;
            break;
        case 2:
            result = n ^ m;
            break;
        case 3: /* SEL merges outside Pg. */
            out[i] = (n & g) | (m & ~g);
            continue;
        case 4:
            result = n | m;
            break;
        case 5:
            result = n | ~m;
            break;
        case 6:
            result = ~(n | m);
            break;
        default:
            result = ~(n & m);
            break;
        }
        out[i] = result & g;
    }
    if (p->s) {
        p_test(a, out, preg(a, p->pg));
    }
    memcpy(preg_dest(a, p->rd), out, sizeof(out));
    return true;
}

static bool trans_SVE_PITER(DisasContext* ctx, arg_SVE_PITER* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned step = 1U << p->esz, start = 0;
    SVEPredicate out = {0}, guard = {0};

    if (p->next) {
        int last = p_last(preg(a, p->rd), a64_vector_length(a), step);
        start = last < 0 ? 0 : last + step;
        for (unsigned i = 0; i < a64_vector_length(a); i += step) {
            if (a64_predicate_active(preg(a, p->pg), i)) {
                p_set(guard, i);
            }
        }
    } else {
        memcpy(out, preg(a, p->rd), sizeof(out));
        memcpy(guard, preg(a, p->pg), sizeof(guard));
    }
    unsigned next = p_next(guard, start, a64_vector_length(a), step);
    if (next < a64_vector_length(a)) {
        p_set(out, next);
    }
    p_test(a, out, guard);
    memcpy(preg_dest(a, p->rd), out, sizeof(out));
    return true;
}

static bool trans_SVE_PBREAK(DisasContext* ctx, arg_SVE_PBREAK* p) {
    if (p->s && p->merge) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    const uint64_t* guard = preg(a, p->pg);
    const uint64_t* source = preg(a, p->rm < 0 ? p->rn : p->rm);
    SVEPredicate out = {0};
    int last = p->propagate ? p_last(guard, a64_vector_length(a), 1) : -1;
    bool enabled = !p->propagate || (last >= 0 && a64_predicate_active(preg(a, p->rn), last));

    if (p->propagate == 2) {
        if (enabled) {
            memcpy(out, preg(a, p->rd), sizeof(out));
        }
    } else if (enabled) {
        bool stop = false;
        for (unsigned i = 0; i < a64_vector_length(a); i++) {
            bool active = a64_predicate_active(guard, i);
            bool found = active && a64_predicate_active(source, i);
            if (active ? !stop && !(p->before && found) : p->merge && a64_predicate_active(preg(a, p->rd), i)) {
                p_set(out, i);
            }
            stop |= found;
        }
    }
    if (p->s) {
        SVEPredicate all;
        if (p->propagate == 2) {
            p_range(all, 0, a64_vector_length(a), 0);
            guard = all;
        }
        p_test(a, out, guard);
    }
    memcpy(preg_dest(a, p->rd), out, sizeof(out));
    return true;
}

static bool trans_SVE_SETFFR(DisasContext* ctx, arg_SVE_SETFFR* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!a->sve_vl) {
        return false;
    }
    p_range(preg_dest(a, A64_FFR), 0, a64_vector_length(a), 0);
    return true;
}

static bool trans_SVE_RDFFR(DisasContext* ctx, arg_SVE_RDFFR* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!a->sve_vl) {
        return false;
    }
    SVEPredicate out;
    for (unsigned i = 0; i < ARRAY_SIZE(out); i++) {
        out[i] = preg(a, A64_FFR)[i] & (p->pg < 0 ? UINT64_MAX : preg(a, p->pg)[i]);
    }
    if (p->s) {
        p_test(a, out, preg(a, p->pg));
    }
    memcpy(preg_dest(a, p->rd), out, sizeof(out));
    return true;
}

static bool trans_SVE_WRFFR(DisasContext* ctx, arg_SVE_WRFFR* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!a->sve_vl) {
        return false;
    }
    memcpy(preg_dest(a, A64_FFR), preg(a, p->rn), sizeof(SVEPredicate));
    return true;
}

SVE_TRANS(PMOV, sve2p1(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned elements = a64_vector_length(a) >> p->esz;
    unsigned offset = p->imm * elements;
    if (p->to_vector) {
        uint64_t* dst = vreg_dest(a, p->rd);
        if (!p->imm) {
            memset(dst, 0, a64_vector_length(a));
        }
        for (unsigned i = 0; i < elements; i++) {
            unsigned bit = offset + i;
            uint64_t mask = UINT64_C(1) << (bit % 64);
            uint64_t value = a64_predicate_active(preg(a, p->rn), i << p->esz) ? mask : 0;
            dst[bit / 64] = (dst[bit / 64] & ~mask) | value;
        }
    } else {
        memset(preg_dest(a, p->rd), 0, sizeof(SVEPredicate));
        for (unsigned i = 0; i < elements; i++) {
            unsigned bit = offset + i;
            if (vreg(a, p->rn)[bit / 64] >> (bit % 64) & 1) {
                p_set(preg_dest(a, p->rd), i << p->esz);
            }
        }
    }
    return true;
}

static bool trans_SVE_MOVPRFX(DisasContext* ctx, arg_SVE_MOVPRFX* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    if (p->rn != p->rd) {
        z_write(a, p->rd, vreg(a, p->rn));
    }
    return true;
}

static bool trans_SVE_PREFIX_P(DisasContext* ctx, arg_SVE_PREFIX_P* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        if (a64_predicate_active(preg(a, p->pg), i << p->esz)) {
            set_lane(vreg_dest(a, p->rd), i, bits, lane(vreg(a, p->rn), i, bits));
        } else if (!p->m) {
            set_lane(vreg_dest(a, p->rd), i, bits, 0);
        }
    }
    return true;
}

static void index_vector(CPUArchState* a, unsigned rd, unsigned esz, uint64_t start, uint64_t step) {
    unsigned bits = element_bits(esz);
    for (unsigned i = 0; i < a64_vector_length(a) >> esz; i++, start += step) {
        set_lane(vreg_dest(a, rd), i, bits, start);
    }
}

static bool trans_SVE_DUP_GPR(DisasContext* ctx, arg_SVE_DUP_GPR* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    index_vector(a, p->rd, p->esz, reg_sp(a, p->rn), 0);
    return true;
}

static bool trans_SVE_DUP_LANE(DisasContext* ctx, arg_SVE_DUP_LANE* p) {
    if (!(p->imm & 31)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned esz = __builtin_ctz(p->imm), index = p->imm >> (esz + 1);
    bool in_range = index < (a64_vector_length(a) >> esz);

    if (esz == 4) {
        uint64_t lo = in_range ? vreg(a, p->rn)[2 * index] : 0;
        uint64_t hi = in_range ? vreg(a, p->rn)[2 * index + 1] : 0;
        for (unsigned i = 0; i < a64_vector_length(a) / 8; i += 2) {
            vreg_dest(a, p->rd)[i] = lo;
            vreg_dest(a, p->rd)[i + 1] = hi;
        }
    } else {
        uint64_t value = in_range ? lane(vreg(a, p->rn), index, element_bits(esz)) : 0;
        index_vector(a, p->rd, esz, value, 0);
    }
    return true;
}

SVE_TRANS(DUPQ, sve2p1(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz), group = 16U >> p->esz;
    for (unsigned base = 0; base < (a64_vector_length(a) >> p->esz); base += group) {
        uint64_t value = lane(vreg(a, p->rn), base + p->index, bits);
        for (unsigned i = 0; i < group; i++) {
            set_lane(vreg_dest(a, p->rd), base + i, bits, value);
        }
    }
    return true;
}

static bool trans_SVE_DUP_IMM(DisasContext* ctx, arg_SVE_DUP_IMM* p) {
    if (!p->esz && p->sh) {
        return false;
    }
    index_vector(cpu_env(ctx->cpu), p->rd, p->esz, (uint64_t)p->imm << (8 * p->sh), 0);
    return true;
}

static bool trans_SVE_DUP_FP(DisasContext* ctx, arg_SVE_DUP_FP* p) {
    if (!p->esz) {
        return false;
    }
    index_vector(cpu_env(ctx->cpu), p->rd, p->esz,
                 aarch64_fp_imm(p->imm, element_bits(p->esz)), 0);
    return true;
}

static bool trans_SVE_COPY(DisasContext* ctx, arg_SVE_COPY* p) {
    if (!p->esz && (p->shift || p->kind == 3)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    uint64_t value;

    switch (p->kind) {
    case 0:
        value = lane(vreg(a, p->rn), 0, bits);
        break;
    case 1:
        value = reg_sp(a, p->rn);
        break;
    case 2:
        value = (uint64_t)p->imm << (p->shift * 8);
        break;
    default:
        value = aarch64_fp_imm(p->imm, bits);
        break;
    }
    for (unsigned i = 0; i < (a64_vector_length(a) >> p->esz); i++) {
        if (a64_predicate_active(preg(a, p->pg), i << p->esz)) {
            set_lane(vreg_dest(a, p->rd), i, bits, value);
        } else if (p->zero) {
            set_lane(vreg_dest(a, p->rd), i, bits, 0);
        }
    }
    return true;
}

static bool trans_SVE_LOG_IMM(DisasContext* ctx, arg_SVE_LOG_IMM* p) {
    uint64_t mask;
    if (!a64_decode_logical_mask(p->dbm, 64, &mask)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    for (unsigned i = 0; i < a64_vector_length(a) / 8; i++) {
        uint64_t old = vreg(a, p->rd)[i];
        vreg_dest(a, p->rd)[i] = p->op == 0 ? old | mask : p->op == 1 ? old ^ mask
                                                       : p->op == 2   ? old & mask
                                                                      : mask;
    }
    return true;
}

static bool trans_SVE_INDEX(DisasContext* ctx, arg_SVE_INDEX* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    uint64_t start = p->rn < 0 ? (uint64_t)p->imm1 : reg(a, p->rn);
    uint64_t step = p->rm < 0 ? (uint64_t)p->imm2 : reg(a, p->rm);
    index_vector(a, p->rd, p->esz, start, step);
    return true;
}

static bool trans_SVE_INCP(DisasContext* ctx, arg_SVE_INCP* p) {
    if (!p->general && !p->esz) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    int count = count_predicate(a, p->pg, p->pg, p->esz);
    int step = p->dec ? -count : count;
    if (p->general) {
        putreg(a, p->rd, reg(a, p->rd) + step, 64);
    } else {
        sve_adjust_count(a, p->rd, p->esz, step, SVE_COUNT_WRAP);
    }
    return true;
}

static bool trans_SVE_LAST(DisasContext* ctx, arg_SVE_LAST* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned count = a64_vector_length(a) >> p->esz, bits = element_bits(p->esz);
    int last = p_last(preg(a, p->pg), a64_vector_length(a), 1U << p->esz);
    unsigned active = last < 0 ? 0 : (last >> p->esz) + 1;
    uint64_t value;
    if (p->conditional && !active) {
        if (p->kind != 1) {
            return true;
        }
        value = lane(vreg(a, p->rd), 0, bits);
    } else {
        unsigned index = p->before ? (active ? active : count) - 1 : active % count;
        value = lane(vreg(a, p->rn), index, bits);
    }
    switch (p->kind) {
    case 0:
        putreg(a, p->rd, value, 64);
        break;
    case 1:
        a64_write_v(a, p->rd, value, 0);
        break;
    case 2:
        index_vector(a, p->rd, p->esz, value, 0);
        break;
    }
    return true;
}

static bool trans_SVE_SEL(DisasContext* ctx, arg_SVE_SEL* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        unsigned reg = a64_predicate_active(preg(a, p->pg), i << p->esz) ? p->rn : p->rm;
        set_lane(vreg_dest(a, p->rd), i, bits, lane(vreg(a, reg), i, bits));
    }
    return true;
}

static bool trans_SVE_REV(DisasContext* ctx, arg_SVE_REV* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz), count = a64_vector_length(a) >> p->esz;
    SVEVector out = {0};
    for (unsigned i = 0; i < count; i++) {
        set_lane(out, i, bits, lane(vreg(a, p->rn), count - i - 1, bits));
    }
    z_write(a, p->rd, out);
    return true;
}

/* Index into the concatenated source vectors or predicates. */
static unsigned permute_index(unsigned op, unsigned index, unsigned count) {
    unsigned odd = op & 1;
    switch (op >> 1) {
    case 0:
        return (index & 1) * count + index / 2 + odd * (count / 2);
    case 1:
        return 2 * index + odd;
    default:
        return (index & 1) * count + (index & ~1U) + odd;
    }
}

SVE_TRANS(PERM, p->group ? sve2p1(ctx) : p->esz != 4 || sve_field(ctx, A64_ZFR_F64MM)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    if (p->op >= 6 || (p->esz == 4 && (!a->sve_vl || a64_vector_length(a) < 32))) {
        return false;
    }
    unsigned count = (p->group ? 16 : a64_vector_length(a)) >> p->esz;
    unsigned limit = (p->op >> 1) == 1 ? count : count & ~1U;
    unsigned bits = element_bits(p->esz);
    SVEVector out = {0};
    for (unsigned base = 0; base < (a64_vector_length(a) >> p->esz); base += count) {
        for (unsigned i = 0; i < limit; i++) {
            unsigned index = permute_index(p->op, i, count);
            bool second = index >= count;
            unsigned reg = second ? p->rm : p->rn;
            index = base + index - (second ? count : 0);
            if (p->esz == 4) {
                out[2 * (base + i)] = vreg(a, reg)[2 * index];
                out[2 * (base + i) + 1] = vreg(a, reg)[2 * index + 1];
            } else {
                set_lane(out, base + i, bits, lane(vreg(a, reg), index, bits));
            }
        }
    }
    z_write(a, p->rd, out);
    return true;
}

static bool trans_SVE_PPERM(DisasContext* ctx, arg_SVE_PPERM* p) {
    if (p->rm >= 0 && p->op >= 6) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned width = 1U << p->esz, count = a64_vector_length(a) >> p->esz;
    SVEPredicate out = {0};

    if (p->op >= 7) {
        unsigned offset = p->op == 8 ? a64_vector_length(a) / 2 : 0;
        for (unsigned i = 0; i < a64_vector_length(a) / 2; i++) {
            if (a64_predicate_active(preg(a, p->rn), offset + i)) {
                p_set(out, i * 2);
            }
        }
    } else {
        for (unsigned i = 0; i < count; i++) {
            unsigned index = p->op == 6 ? count - 1 - i : permute_index(p->op, i, count);
            bool second = index >= count;
            unsigned reg = second ? p->rm : p->rn;
            unsigned dst = i * width, src = (index - (second ? count : 0)) * width;
            uint64_t elem = (preg(a, reg)[src / 64] >> (src % 64)) & ones(width);
            out[dst / 64] |= elem << (dst % 64);
        }
    }
    memcpy(preg_dest(a, p->rd), out, sizeof(out));
    return true;
}

SVE_TRANS(EXT, p->segment ? sve2p1(ctx) : p->rn < 0 || sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned n = p->rn < 0 ? p->rd : p->rn;
    unsigned m = p->rm < 0 ? (n + 1) % 32 : p->rm;
    unsigned width = p->segment ? 16 : a64_vector_length(a);
    unsigned off = p->imm < width ? p->imm : 0;
    SVEVector out = {0};

    for (unsigned base = 0; base < a64_vector_length(a); base += width) {
        for (unsigned i = 0; i < width; i++) {
            unsigned src = i + off;
            bool second = src >= width;
            unsigned reg = second ? m : n;
            set_lane(out, base + i, 8, lane(vreg(a, reg), base + src - (second ? width : 0), 8));
        }
    }
    z_write(a, p->rd, out);
    return true;
}

static bool trans_SVE_INSR(DisasContext* ctx, arg_SVE_INSR* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz), count = a64_vector_length(a) >> p->esz;
    uint64_t value = p->fp ? vreg(a, p->rn)[0] : reg(a, p->rn);
    uint64_t* dst = vreg_dest(a, p->rd);
    for (unsigned i = count - 1; i > 0; i--) {
        set_lane(dst, i, bits, lane(dst, i - 1, bits));
    }
    set_lane(dst, 0, bits, value);
    return true;
}

static bool trans_SVE_UNPK(DisasContext* ctx, arg_SVE_UNPK* p) {
    if (!p->esz) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz), count = a64_vector_length(a) >> p->esz;
    unsigned offset = p->high ? count : 0;
    SVEVector out = {0};
    for (unsigned i = 0; i < count; i++) {
        uint64_t value = lane(vreg(a, p->rn), offset + i, bits / 2);
        set_lane(out, i, bits, p->u ? value : (uint64_t)sext(value, bits / 2));
    }
    z_write(a, p->rd, out);
    return true;
}

SVE_TRANS(TABLE, p->segment ? sve2p1(ctx) : (p->tables == 1 && !p->extend) || sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz), count = (p->segment ? 16 : a64_vector_length(a)) >> p->esz;
    SVEVector out = {0};

    for (unsigned base = 0; base < (a64_vector_length(a) >> p->esz); base += count) {
        for (unsigned i = 0; i < count; i++) {
            uint64_t index = lane(vreg(a, p->rm), base + i, bits), value = 0;
            if (index < p->tables * count) {
                unsigned reg = (p->rn + index / count) % 32;
                value = lane(vreg(a, reg), base + index % count, bits);
            } else if (p->extend) {
                value = lane(vreg(a, p->rd), base + i, bits);
            }
            set_lane(out, base + i, bits, value);
        }
    }
    z_write(a, p->rd, out);
    return true;
}

SVE_TRANS(LUTI, dc_isar_feature(aa64_lut, ctx)) {
    if (!dc_isar_feature(aa64_lut, ctx)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    bool wide_table = p->esz == 1 && p->width == 4;
    if (wide_table && !p->pair && a64_vector_length(a) < 32) {
        return false;
    }
    unsigned bits = element_bits(p->esz);
    const uint64_t* table = vreg(a, p->rn);
    const uint64_t* high = p->pair ? vreg(a, (p->rn + 1) % 32) : NULL;
    SVEVector out = {0};
    aarch64_luti(out, table, high, vreg(a, p->rm), bits, bits, p->width,
                 a64_vector_length(a) >> p->esz, p->index);
    z_write(a, p->rd, out);
    return true;
}

static unsigned sve_match_count(const uint64_t* table, uint64_t value, unsigned esz,
                                unsigned start, unsigned end, const uint64_t* guard) {
    unsigned bits = element_bits(esz), count = 0;
    for (unsigned i = start; i < end; i++) {
        if ((!guard || a64_predicate_active(guard, i << esz)) && lane(table, i, bits) == value) {
            count++;
        }
    }
    return count;
}

SVE_TRANS(MATCH, sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    if (p->esz > 1 || !a->sve_vl) {
        return false;
    }
    unsigned bits = element_bits(p->esz), segment = 128 / bits;
    SVEPredicate out = {0}, guard = {0};
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        unsigned byte = i << p->esz;
        if (a64_predicate_active(preg(a, p->pg), byte)) {
            p_set(guard, byte);
            unsigned start = i & ~(segment - 1);
            uint64_t value = lane(vreg(a, p->rn), i, bits);
            bool match = sve_match_count(vreg(a, p->rm), value, p->esz, start, start + segment, NULL);
            if (match != p->invert) {
                p_set(out, byte);
            }
        }
    }
    p_test(a, out, guard);
    memcpy(preg_dest(a, p->rd), out, sizeof(out));
    return true;
}

SVE_TRANS(HISTCNT, sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    if (p->esz < 2 || !a->sve_vl) {
        return false;
    }
    unsigned bits = element_bits(p->esz);
    const uint64_t* guard = preg(a, p->pg);
    SVEVector out = {0};
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        if (a64_predicate_active(guard, i << p->esz)) {
            uint64_t value = lane(vreg(a, p->rn), i, bits);
            unsigned count = sve_match_count(vreg(a, p->rm), value, p->esz, 0, i + 1, guard);
            set_lane(out, i, bits, count);
        }
    }
    z_write(a, p->rd, out);
    return true;
}

SVE_TRANS(HISTSEG, sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!a->sve_vl) {
        return false;
    }
    SVEVector out = {0};
    for (unsigned i = 0; i < a64_vector_length(a); i++) {
        unsigned start = i & ~15U;
        uint64_t value = lane(vreg(a, p->rn), i, 8);
        set_lane(out, i, 8, sve_match_count(vreg(a, p->rm), value, 0, start, start + 16, NULL));
    }
    z_write(a, p->rd, out);
    return true;
}

SVE_TRANS(PACK, p->op == 2 ? p->rm >= 0 || sve2(ctx) : (p->op != 1 && p->esz >= 2) || sve2p2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz), count = a64_vector_length(a) >> p->esz;
    const uint64_t* guard = preg(a, p->pg);
    SVEVector out = {0};
    if (p->op == 2) { /* SPLICE keeps the range from first to last active element. */
        unsigned n = p->rn < 0 ? p->rd : p->rn;
        unsigned m = p->rm < 0 ? (n + 1) % 32 : p->rm;
        unsigned first = p_next(guard, 0, a64_vector_length(a), 1U << p->esz);
        unsigned active = 0;
        if (first < a64_vector_length(a)) {
            unsigned last = p_last(guard, a64_vector_length(a), 1U << p->esz);
            active = ((last - first) >> p->esz) + 1;
        }
        for (unsigned i = 0; i < active; i++) {
            set_lane(out, i, bits, lane(vreg(a, n), (first >> p->esz) + i, bits));
        }
        for (unsigned i = active; i < count; i++) {
            set_lane(out, i, bits, lane(vreg(a, m), i - active, bits));
        }
    } else {
        /* COMPACT packs active elements, EXPAND places them in active lanes. */
        for (unsigned i = 0, packed = 0; i < count; i++) {
            if (a64_predicate_active(guard, i << p->esz)) {
                unsigned src = p->op ? packed : i, dst = p->op ? i : packed;
                set_lane(out, dst, bits, lane(vreg(a, p->rn), src, bits));
                packed++;
            }
        }
    }
    z_write(a, p->rd, out);
    return true;
}

SVE_TRANS(REVERSE, p->zero ? sve2p2(ctx) : p->esz != 4 || sve2p1(ctx)) {
    if (p->op < 3 && p->esz <= p->op) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    for (unsigned i = 0; i < (a64_vector_length(a) >> p->esz); i++) {
        bool on = a64_predicate_active(preg(a, p->pg), i << p->esz);
        if (!on && !p->zero) {
            continue;
        }
        if (p->esz == 4) {
            uint64_t lo = on ? vreg(a, p->rn)[2 * i + 1] : 0;
            uint64_t hi = on ? vreg(a, p->rn)[2 * i] : 0;
            vreg_dest(a, p->rd)[2 * i] = lo;
            vreg_dest(a, p->rd)[2 * i + 1] = hi;
        } else {
            uint64_t src = on ? lane(vreg(a, p->rn), i, bits) : 0, value = 0;
            if (p->op == 3) {
                value = revbit64(src) >> (64 - bits);
            } else {
                unsigned unit = 8U << p->op;
                for (unsigned b = 0; b < bits; b += unit) {
                    value |= ((src >> b) & ones(unit)) << (bits - b - unit);
                }
            }
            set_lane(vreg_dest(a, p->rd), i, bits, value);
        }
    }
    return true;
}

static bool sve_addsub(DisasContext* ctx, arg_sve_rrr* p, bool subtract) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        uint64_t n = lane(vreg(a, p->rn), i, bits), m = lane(vreg(a, p->rm), i, bits);
        set_lane(vreg_dest(a, p->rd), i, bits, subtract ? n - m : n + m);
    }
    return true;
}

static bool trans_SVE_ADD(DisasContext* ctx, arg_SVE_ADD* p) {
    return sve_addsub(ctx, p, false);
}
static bool trans_SVE_SUB(DisasContext* ctx, arg_SVE_SUB* p) {
    return sve_addsub(ctx, p, true);
}

static bool trans_SVE_SAT_ARITH(DisasContext* ctx, arg_SVE_SAT_ARITH* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    for (unsigned i = 0; i < (a64_vector_length(a) >> p->esz); i++) {
        uint64_t n = lane(vreg(a, p->rn), i, bits), m = lane(vreg(a, p->rm), i, bits);
        __int128 lhs = p->u ? (__int128)n : sext(n, bits);
        __int128 rhs = p->u ? (__int128)m : sext(m, bits);
        set_lane(vreg_dest(a, p->rd), i, bits, aarch64_saturate(NULL, lhs + (p->sub ? -rhs : rhs), bits, p->u));
    }
    return true;
}

static bool trans_SVE_ADR(DisasContext* ctx, arg_SVE_ADR* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!a->sve_vl) {
        return false;
    }
    unsigned bits = p->mode == 2 ? 32 : 64;
    for (unsigned i = 0; i < a64_vector_length(a) * 8 / bits; i++) {
        uint64_t base = lane(vreg(a, p->rn), i, bits), offset = lane(vreg(a, p->rm), i, bits);
        if (p->mode < 2) {
            offset = p->mode == 0 ? (uint64_t)sext(offset, 32) : (uint32_t)offset;
        }
        set_lane(vreg_dest(a, p->rd), i, bits, base + (offset << p->scale));
    }
    return true;
}

static bool trans_SVE_LOGIC(DisasContext* ctx, arg_SVE_LOGIC* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    for (unsigned i = 0; i < a64_vector_length(a) / 8; i++) {
        uint64_t n = vreg(a, p->rn)[i], m = vreg(a, p->rm)[i];
        vreg_dest(a, p->rd)[i] = p->op == 0 ? n & m : p->op == 1 ? n | m
                                                  : p->op == 2   ? n ^ m
                                                                 : n & ~m;
    }
    return true;
}

SVE_TRANS(LOGIC3, sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    for (unsigned i = 0; i < a64_vector_length(a) / 8; i++) {
        uint64_t n = vreg(a, p->rd)[i], m = vreg(a, p->rm)[i], k = vreg(a, p->ra)[i];
        if (p->select) {
            if (p->op & 1) {
                n = ~n;
            }
            if (p->op & 2) {
                m = ~m;
            }
            vreg_dest(a, p->rd)[i] = (n & k) | (m & ~k);
        } else {
            vreg_dest(a, p->rd)[i] = n ^ (p->op ? m & ~k : m ^ k);
        }
    }
    return true;
}

SVE_TRANS(EOR_INTERLEAVE, sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    for (unsigned i = p->top; i < a64_vector_length(a) >> p->esz; i += 2) {
        uint64_t n = lane(vreg(a, p->rn), i, bits), m = lane(vreg(a, p->rm), i ^ 1, bits);
        set_lane(vreg_dest(a, p->rd), i, bits, n ^ m);
    }
    return true;
}

SVE_TRANS(BIT_PERM, sve_field(ctx, A64_ZFR_BITPERM)) {
    if (p->op == 3) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        uint64_t n = lane(vreg(a, p->rn), i, bits), m = lane(vreg(a, p->rm), i, bits);
        uint64_t value = p->op == 1 ? bit_deposit_mask(n, m) : bit_extract_mask(n, m);
        if (p->op == 2 && m != ones(bits)) {
            value |= bit_extract_mask(n, m ^ ones(bits)) << ctpop64(m);
        }
        set_lane(vreg_dest(a, p->rd), i, bits, value);
    }
    return true;
}

static uint64_t int_bin(unsigned op, unsigned bits, uint64_t n, uint64_t m) {
    switch (op) {
    case 0:
        return n + m;
    case 1:
        return n - m;
    case 2:
        return m - n;
    case 3 ... 6:
        return aarch64_int_minmax(n, m, bits, !(op & 1), op >= 5);
    case 7:
        return sext(n, bits) < sext(m, bits) ? m - n : n - m;
    case 8:
        return n < m ? m - n : n - m;
    case 9:
        return n * m;
    case 10:
        return n | m;
    case 11:
        return n ^ m;
    case 12:
        return n & m;
    case 13:
        return n & ~m;
    case 15:
        return ((__int128)sext(n, bits) * sext(m, bits)) >> bits;
    case 16:
        return ((__uint128_t)n * m) >> bits;
    case 17:
        return m ? (__int128)sext(n, bits) / sext(m, bits) : 0;
    case 18:
        return m ? n / m : 0;
    case 19:
        return n ? (__int128)sext(m, bits) / sext(n, bits) : 0;
    case 20:
        return n ? m / n : 0;
    default:
        abort();
    }
}

static bool trans_SVE_INT_M(DisasContext* ctx, arg_SVE_INT_M* p) {
    if (p->op >= 17 && p->esz < 2) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        if (a64_predicate_active(preg(a, p->pg), i << p->esz)) {
            uint64_t n = lane(vreg(a, p->rd), i, bits), m = lane(vreg(a, p->rm), i, bits);
            set_lane(vreg_dest(a, p->rd), i, bits, int_bin(p->op, bits, n, m));
        }
    }
    return true;
}

SVE_TRANS(ABA, sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        uint64_t n = lane(vreg(a, p->rn), i, bits), m = lane(vreg(a, p->rm), i, bits);
        uint64_t acc = lane(vreg(a, p->rd), i, bits);
        set_lane(vreg_dest(a, p->rd), i, bits, acc + int_bin(7 + p->u, bits, n, m));
    }
    return true;
}

SVE_TRANS(INT_ARITH, sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    bool uns = p->op & 1;
    bool subtract = p->op & 2;
    bool reverse = p->op >= 6;
    bool mixed = p->sat && (p->op == 4 || p->op == 5);
    bool round = !p->sat && (p->op == 4 || p->op == 5);

    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        if (!a64_predicate_active(preg(a, p->pg), i << p->esz)) {
            continue;
        }
        uint64_t n = lane(vreg(a, p->rd), i, bits), m = lane(vreg(a, p->rm), i, bits);
        __int128 lhs = uns ? (__int128)n : sext(n, bits);
        __int128 rhs = uns != mixed ? (__int128)m : sext(m, bits);
        __int128 sum = subtract ? (reverse ? rhs - lhs : lhs - rhs) : lhs + rhs;
        uint64_t value = p->sat ? aarch64_saturate(NULL, sum, bits, uns) : (sum + round) >> 1;
        set_lane(vreg_dest(a, p->rd), i, bits, value);
    }
    return true;
}

SVE_TRANS(INT_SHIFT, sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    unsigned data = p->reverse ? p->rm : p->rd;
    unsigned shift = p->reverse ? p->rd : p->rm;
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        if (a64_predicate_active(preg(a, p->pg), i << p->esz)) {
            uint64_t src = lane(vreg(a, data), i, bits);
            __int128 value = p->u ? (__int128)src : sext(src, bits);
            int64_t amount = sext(lane(vreg(a, shift), i, bits), bits);
            set_lane(vreg_dest(a, p->rd), i, bits,
                     aarch64_int_shift(NULL, value, amount, bits, p->u, p->round, p->sat));
        }
    }
    return true;
}

SVE_TRANS(INT_NEG, p->zero ? sve2p2(ctx) : sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        if (a64_predicate_active(preg(a, p->pg), i << p->esz)) {
            __int128 value = sext(lane(vreg(a, p->rn), i, bits), bits);
            if (p->negate || value < 0) {
                value = -value;
            }
            set_lane(vreg_dest(a, p->rd), i, bits, aarch64_saturate(NULL, value, bits, false));
        } else if (p->zero) {
            set_lane(vreg_dest(a, p->rd), i, bits, 0);
        }
    }
    return true;
}

SVE_TRANS(RECIP_U, p->zero ? sve2p2(ctx) : sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    for (unsigned i = 0; i < a64_vector_length(a) / 4; i++) {
        if (a64_predicate_active(preg(a, p->pg), 4 * i)) {
            uint32_t value = lane(vreg(a, p->rn), i, 32);
            uint32_t result = p->root ? aarch64_rsqrte_u32(value) : aarch64_recpe_u32(value);
            set_lane(vreg_dest(a, p->rd), i, 32, result);
        } else if (p->zero) {
            set_lane(vreg_dest(a, p->rd), i, 32, 0);
        }
    }
    return true;
}

SVE_TRANS(ADALP, sve2(ctx)) {
    if (!p->esz) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        if (a64_predicate_active(preg(a, p->pg), i << p->esz)) {
            uint64_t n = lane(vreg(a, p->rn), 2 * i, bits / 2);
            uint64_t m = lane(vreg(a, p->rn), 2 * i + 1, bits / 2);
            uint64_t sum = p->u ? n + m : sext(n, bits / 2) + sext(m, bits / 2);
            set_lane(vreg_dest(a, p->rd), i, bits, lane(vreg(a, p->rd), i, bits) + sum);
        }
    }
    return true;
}

SVE_TRANS(INT_PAIR, sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i += 2) {
        uint64_t x0 = lane(vreg(a, p->rd), i, bits), x1 = lane(vreg(a, p->rd), i + 1, bits);
        uint64_t y0 = lane(vreg(a, p->rm), i, bits), y1 = lane(vreg(a, p->rm), i + 1, bits);
        if (a64_predicate_active(preg(a, p->pg), i << p->esz)) {
            set_lane(vreg_dest(a, p->rd), i, bits, int_bin(p->op, bits, x0, x1));
        }
        if (a64_predicate_active(preg(a, p->pg), (i + 1) << p->esz)) {
            set_lane(vreg_dest(a, p->rd), i + 1, bits, int_bin(p->op, bits, y0, y1));
        }
    }
    return true;
}

SVE_TRANS(INT_CLAMP, sve2p1(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        uint64_t n = lane(vreg(a, p->rn), i, bits), m = lane(vreg(a, p->rm), i, bits);
        uint64_t value = lane(vreg(a, p->rd), i, bits);
        value = aarch64_int_minmax(value, n, bits, p->u, false);
        set_lane(vreg_dest(a, p->rd), i, bits, aarch64_int_minmax(value, m, bits, p->u, true));
    }
    return true;
}

enum SVEShift {
    SVE_ASR,
    SVE_LSR,
    SVE_SRSHR,
    SVE_LSL,
    SVE_ASRD,
    SVE_URSHR,
    SVE_SQSHL,
    SVE_UQSHL,
    SVE_SQSHLU,
};

static bool trans_SVE_INT_IMM(DisasContext* ctx, arg_SVE_INT_IMM* p) {
    if ((p->shifted && (p->op == 2 || (!p->esz && p->sh))) ||
        (!p->shifted && p->op > 4)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    uint64_t imm = (uint64_t)p->imm << (p->sh * 8);
    if (!p->shifted && (p->op == 0 || p->op == 2 || p->op == 4)) {
        imm = sext(imm, 8) & ones(bits);
    }
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        uint64_t n = lane(vreg(a, p->rd), i, bits), result;
        if (!p->shifted) {
            result = int_bin(p->op == 4 ? 9 : p->op + 3, bits, n, imm);
        } else if (p->op >= 4) {
            bool uns = p->op & 1;
            __int128 value = uns ? (__int128)n : sext(n, bits);
            result = aarch64_saturate(NULL, value + (p->op >= 6 ? -(__int128)imm : imm), bits, uns);
        } else {
            result = int_bin(p->op == 3 ? 2 : p->op, bits, n, imm);
        }
        set_lane(vreg_dest(a, p->rd), i, bits, result);
    }
    return true;
}

static uint64_t sve_shift_lane(unsigned op, unsigned bits, uint64_t value, uint64_t shift) {
    switch (op) {
    case SVE_ASR:
        return sext(value, bits) >> MIN(shift, bits - 1);
    case SVE_LSR:
        return shift < bits ? value >> shift : 0;
    case SVE_LSL:
        return shift < bits ? value << shift : 0;
    case SVE_ASRD:
        return sext(value, bits) / ((__int128)1 << shift);
    case SVE_SRSHR:
        return ((__int128)sext(value, bits) + ((__int128)1 << (shift - 1))) >> shift;
    case SVE_URSHR:
        return ((__int128)value + ((__int128)1 << (shift - 1))) >> shift;
    default: {
        __int128 number = op == SVE_UQSHL ? (__int128)value : sext(value, bits);
        return aarch64_saturate(NULL, number * ((__int128)1 << shift), bits, op != SVE_SQSHL);
    }
    }
}

static int sve_shift_esz(unsigned imm) {
    return imm < 8 ? -1 : 60 - clz64(imm);
}

SVE_TRANS(SHIFT, p->rm >= 0 || (p->op != SVE_SRSHR && p->op < SVE_URSHR) || sve2(ctx)) {
    unsigned esz = p->esz, shift = 0;
    bool immediate = p->rm < 0;
    if (immediate) {
        int size = sve_shift_esz(p->imm);
        if (size < 0 || (p->pg < 0 && p->op == SVE_SRSHR)) {
            return false;
        }
        esz = size;
        unsigned bits = element_bits(esz);
        bool left = p->op == SVE_LSL || p->op >= SVE_SQSHL;
        shift = left ? p->imm - bits : 2 * bits - p->imm;
    } else if ((p->wide && esz == 3) || p->op == SVE_SRSHR) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(esz), rn = p->rn < 0 ? p->rd : p->rn;
    SVEVector out = {0};
    if (p->pg >= 0) {
        memcpy(out, vreg(a, p->rd), a64_vector_length(a));
    }
    for (unsigned i = 0; i < a64_vector_length(a) >> esz; i++) {
        if (p->pg >= 0 && !a64_predicate_active(preg(a, p->pg), i << esz)) {
            continue;
        }
        uint64_t value = lane(vreg(a, rn), i, bits);
        uint64_t amount = shift;
        if (!immediate) {
            amount = lane(vreg(a, p->rm), p->wide ? (i << esz) / 8 : i,
                          p->wide ? 64 : bits);
            if (p->reverse) {
                uint64_t tmp = amount;
                amount = value;
                value = tmp;
            }
        }
        set_lane(out, i, bits, sve_shift_lane(p->op, bits, value, amount));
    }
    z_write(a, p->rd, out);
    return true;
}

SVE_TRANS(SHIFT_LONG, sve2(ctx)) {
    int esz = sve_shift_esz(p->imm);
    if (esz < 0 || esz > 2) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(esz);
    unsigned shift = p->imm - bits;
    for (unsigned i = 0; i < a64_vector_length(a) >> (esz + 1); i++) {
        uint64_t value = lane(vreg(a, p->rn), 2 * i + p->top, bits);
        if (!p->u) {
            value = sext(value, bits);
        }
        set_lane(vreg_dest(a, p->rd), i, bits * 2, value << shift);
    }
    return true;
}

SVE_TRANS(SHIFT_ACC, sve2(ctx)) {
    int esz = sve_shift_esz(p->imm);
    if (esz < 0) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(esz);
    unsigned shift = 2 * bits - p->imm;
    unsigned op = p->round ? (p->u ? SVE_URSHR : SVE_SRSHR) : (p->u ? SVE_LSR : SVE_ASR);
    for (unsigned i = 0; i < a64_vector_length(a) >> esz; i++) {
        uint64_t value = lane(vreg(a, p->rn), i, bits);
        uint64_t acc = lane(vreg(a, p->rd), i, bits);
        set_lane(vreg_dest(a, p->rd), i, bits, acc + sve_shift_lane(op, bits, value, shift));
    }
    return true;
}

SVE_TRANS(SHIFT_INSERT, sve2(ctx)) {
    int esz = sve_shift_esz(p->imm);
    if (esz < 0) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(esz);
    unsigned shift = p->left ? p->imm - bits : 2 * bits - p->imm;
    uint64_t preserve = p->left ? ones(shift) : ~ones(bits - shift);
    for (unsigned i = 0; i < a64_vector_length(a) >> esz; i++) {
        uint64_t value = lane(vreg(a, p->rn), i, bits);
        uint64_t acc = lane(vreg(a, p->rd), i, bits);
        value = sve_shift_lane(p->left ? SVE_LSL : SVE_LSR, bits, value, shift);
        set_lane(vreg_dest(a, p->rd), i, bits, (acc & preserve) | value);
    }
    return true;
}

SVE_TRANS(XAR, sve2(ctx)) {
    int esz = sve_shift_esz(p->imm);
    if (esz < 0) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(esz);
    unsigned right = (2 * bits - p->imm) % bits, left = (bits - right) % bits;
    for (unsigned i = 0; i < a64_vector_length(a) >> esz; i++) {
        uint64_t value = lane(vreg(a, p->rd), i, bits) ^ lane(vreg(a, p->rm), i, bits);
        set_lane(vreg_dest(a, p->rd), i, bits, (value >> right) | (value << left));
    }
    return true;
}

SVE_TRANS(CARRY_LONG, sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = p->dbl ? 64 : 32;
    uint64_t invert = p->subtract ? ones(bits) : 0;
    for (unsigned i = 0; i < a64_vector_length(a) * 8 / bits; i += 2) {
        uint64_t acc = lane(vreg(a, p->rd), i, bits);
        uint64_t addend = lane(vreg(a, p->rn), i + p->top, bits) ^ invert;
        uint64_t carry = lane(vreg(a, p->rm), i + 1, bits) & 1;
        __uint128_t sum = (__uint128_t)acc + addend + carry;
        set_lane(vreg_dest(a, p->rd), i, bits, sum);
        set_lane(vreg_dest(a, p->rd), i + 1, bits, sum >> bits);
    }
    return true;
}

static void sve_write_narrow_lane(uint64_t* dst, unsigned i, unsigned bits,
                                  uint64_t value, bool top) {
    uint64_t narrow = value & ones(bits);
    if (top) {
        narrow = lane(dst, 2 * i, bits) | (narrow << bits);
    }
    set_lane(dst, i, bits * 2, narrow);
}

SVE_TRANS(NARROW, sve2(ctx)) {
    int esz = sve_shift_esz(p->imm);
    if (esz < 0 || esz > 2) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(esz);
    if (p->extract && p->imm != bits) {
        return false;
    }
    unsigned shift = p->extract ? 0 : 2 * bits - p->imm;
    for (unsigned i = 0; i < a64_vector_length(a) >> (esz + 1); i++) {
        uint64_t input = lane(vreg(a, p->rn), i, bits * 2);
        uint64_t value = aarch64_narrow_lane(input, bits * 2, bits, shift, p->round, p->mode);
        sve_write_narrow_lane(vreg_dest(a, p->rd), i, bits, value, p->top);
    }
    return true;
}

SVE_TRANS(NARROW_PAIR, sve2p2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned shift = p->round ? 16 - p->imm : 0;
    for (unsigned i = 0; i < a64_vector_length(a) / 4; i++) {
        uint64_t n = lane(vreg(a, p->rn * 2), i, 32);
        uint64_t m = lane(vreg(a, p->rn * 2 + 1), i, 32);
        uint64_t low = aarch64_narrow_lane(n, 32, 16, shift, p->round, p->mode) & UINT16_MAX;
        uint64_t high = aarch64_narrow_lane(m, 32, 16, shift, p->round, p->mode) & UINT16_MAX;
        set_lane(vreg_dest(a, p->rd), i, 32, low | (high << 16));
    }
    return true;
}

SVE_TRANS(NARROW_HIGH, sve2(ctx)) {
    if (!p->esz) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz), narrow = bits / 2;
    uint64_t rounding = p->round ? UINT64_C(1) << (narrow - 1) : 0;
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        uint64_t n = lane(vreg(a, p->rn), i, bits), m = lane(vreg(a, p->rm), i, bits);
        uint64_t value = (p->subtract ? n - m : n + m) + rounding;
        sve_write_narrow_lane(vreg_dest(a, p->rd), i, narrow, value >> narrow, p->top);
    }
    return true;
}

static uint64_t sve_unary_lane(unsigned op, unsigned bits, uint64_t value) {
    uint64_t sign = UINT64_C(1) << (bits - 1);
    switch (op) {
    case 0:
        return clz64(value ^ (value & sign ? ones(bits) : 0)) - (65 - bits);
    case 1:
        return clz64(value) - (64 - bits);
    case 2:
        return __builtin_popcountll(value);
    case 3:
        return !value;
    case 4:
        return value & ~sign;
    case 5:
        return value ^ sign;
    default:
        return ~value;
    }
}

SVE_TRANS(UNARY, p->merge || sve2p2(ctx)) {
    unsigned from = p->op / 2;
    if (p->extend ? p->op < 6 && p->esz <= from : p->op == 7 || (!p->esz && (p->op == 4 || p->op == 5))) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        uint64_t result = 0;
        if (a64_predicate_active(preg(a, p->pg), i << p->esz)) {
            uint64_t value = lane(vreg(a, p->rn), i, bits);
            if (!p->extend) {
                result = sve_unary_lane(p->op, bits, value);
            } else if (p->op < 6) {
                unsigned width = element_bits(from);
                result = p->op & 1 ? value & ones(width) : sext(value, width);
            } else {
                result = p->op == 7 || sext(value, bits) < 0 ? -value : value;
            }
        } else if (p->merge) {
            continue;
        }
        set_lane(vreg_dest(a, p->rd), i, bits, result);
    }
    return true;
}

static bool sve_mac(DisasContext* ctx, const arg_sve_mac* p, bool fp) {
    CPUArchState* a = cpu_env(ctx->cpu);
    bool bfloat = fp && p->esz == 0;
    if (bfloat && (!a->sve_vl || !sve_field(ctx, A64_ZFR_B16B16))) {
        return false;
    }
    unsigned esz = bfloat ? 1 : p->esz;
    unsigned bits = element_bits(esz), per_segment = 128 / bits;
    unsigned status_bits = bfloat ? 32 : bits;
    unsigned rn = p->mul_dst ? p->rd : p->rn;
    unsigned rm = fp && p->mul_dst ? p->rn : p->rm;
    unsigned ra = p->mul_dst ? (fp ? p->rm : p->rn) : p->rd;
    SVEVector out = {0};
    float_status status = {0};
    if (fp) {
        status = aarch64_fp_lane_status(a, status_bits);
    }
    if (p->pg >= 0) {
        memcpy(out, vreg(a, p->rd), a64_vector_length(a));
    }
    for (unsigned i = 0; i < a64_vector_length(a) >> esz; i++) {
        if (p->pg >= 0 && !a64_predicate_active(preg(a, p->pg), i << esz)) {
            continue;
        }
        unsigned mi = p->index < 0 ? i : i - i % per_segment + p->index;
        uint64_t n = lane(vreg(a, rn), i, bits), m = lane(vreg(a, rm), mi, bits);
        uint64_t acc = lane(vreg(a, ra), i, bits), result;
        if (fp) {
            uint64_t sign = UINT64_C(1) << (bits - 1);
            if (p->op == 1 || p->op == 2) {
                n ^= sign;
            }
            if (p->op & 2) {
                acc ^= sign;
            }
            result = bfloat ? bfloat16_muladd(n, m, acc, 0, &status) : FP_LANE(bits, muladd, n, m, acc, 0, &status);
        } else {
            result = p->op ? acc - n * m : acc + n * m;
        }
        set_lane(out, i, bits, result);
    }
    if (fp) {
        aarch64_fp_accumulate_lanes(a, &status, status_bits);
    }
    z_write(a, p->rd, out);
    return true;
}

SVE_TRANS(MAC, p->index < 0 || sve2(ctx)) {
    return sve_mac(ctx, p, false);
}
static bool trans_SVE_FMA(DisasContext* ctx, arg_SVE_FMA* p) {
    return sve_mac(ctx, p, true);
}

SVE_TRANS(DOT, !p->two || sve2p1(ctx)) {
    if (p->mixed && !dc_isar_feature(aa64_i8mm, ctx)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    aarch64_int_dot(vreg_dest(a, p->rd), vreg(a, p->rn), vreg(a, p->rm), a64_vector_length(a),
                    p->dbl ? 64 : 32, p->two ? 2 : 4, p->index, p->u, p->u ^ p->mixed);
    return true;
}

static bool trans_SVE_MMLA(DisasContext* ctx, arg_SVE_MMLA* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!a->sve_vl || (p->um && !p->un) || !dc_isar_feature(aa64_i8mm, ctx)) {
        return false;
    }
    aarch64_int_dot(vreg_dest(a, p->rd), vreg(a, p->rn), vreg(a, p->rm), a64_vector_length(a),
                    32, 8, -1, p->un, p->um);
    return true;
}

SVE_TRANS(CADD, sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz), rot = 1 + 2 * p->rot;
    SVEVector out = {0};
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        int64_t n = sext(lane(vreg(a, p->rd), i, bits), bits);
        __int128 m = sext(lane(vreg(a, p->rm), i ^ 1, bits), bits);
        __int128 sum = n + (aarch64_complex_subtract(rot, i & 1) ? -m : m);
        uint64_t value = p->sat ? aarch64_saturate(NULL, sum, bits, false) : (uint64_t)sum;
        set_lane(out, i, bits, value);
    }
    z_write(a, p->rd, out);
    return true;
}

SVE_TRANS(CMLA, sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz), segment = 128 / bits;
    unsigned swap = p->rot & 1;
    SVEVector out = {0};
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        unsigned pair = i & ~1U;
        unsigned j = p->index < 0 ? pair : (pair & ~(segment - 1)) + 2 * p->index;
        uint64_t n = lane(vreg(a, p->rn), pair + swap, bits);
        uint64_t m = lane(vreg(a, p->rm), j + ((i & 1) ^ swap), bits);
        uint64_t acc = lane(vreg(a, p->rd), i, bits);
        bool subtract = aarch64_complex_subtract(p->rot, i & 1);
        uint64_t value;
        if (p->sat) {
            value = aarch64_saturating_mul_high(NULL, sext(n, bits), sext(m, bits),
                                                sext(acc, bits), bits, true, subtract);
        } else {
            uint64_t product = n * m;
            value = subtract ? acc - product : acc + product;
        }
        set_lane(out, i, bits, value);
    }
    z_write(a, p->rd, out);
    return true;
}

SVE_TRANS(CDOT, sve2(ctx)) {
    if (p->esz < 2) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz), segment = 128 / bits, narrow = bits / 4;
    unsigned swap = p->rot & 1;
    bool subtract = p->rot == 0 || p->rot == 3;
    SVEVector out = {0};
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        unsigned j = p->index < 0 ? i : (i & ~(segment - 1)) + p->index;
        uint64_t acc = lane(vreg(a, p->rd), i, bits);
        for (unsigned pair = 0; pair < 4; pair += 2) {
            int64_t nr = sext(lane(vreg(a, p->rn), i * 4 + pair, narrow), narrow);
            int64_t ni = sext(lane(vreg(a, p->rn), i * 4 + pair + 1, narrow), narrow);
            int64_t mr = sext(lane(vreg(a, p->rm), j * 4 + pair + swap, narrow), narrow);
            int64_t mi = sext(lane(vreg(a, p->rm), j * 4 + pair + (swap ^ 1), narrow), narrow);
            acc += nr * mr + (subtract ? -ni * mi : ni * mi);
        }
        set_lane(out, i, bits, acc);
    }
    z_write(a, p->rd, out);
    return true;
}

SVE_TRANS(PMUL, sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    for (unsigned i = 0; i < a64_vector_length(a); i++) {
        uint8_t n = lane(vreg(a, p->rn), i, 8), m = lane(vreg(a, p->rm), i, 8);
        set_lane(vreg_dest(a, p->rd), i, 8, isa_clmul64(n, m));
    }
    return true;
}

SVE_TRANS(PMULL, sve2(ctx) && (p->esz != 0 || sve_field(ctx, A64_ZFR_AES) >= 2)) {
    if (p->esz == 2 || (p->esz == 0 && !dc_isar_feature(aa64_pmull, ctx))) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = p->esz ? element_bits(p->esz - 1) : 64;
    for (unsigned i = 0; i < a64_vector_length(a) * 4 / bits; i++) {
        uint64_t n = lane(vreg(a, p->rn), 2 * i + p->top, bits);
        uint64_t m = lane(vreg(a, p->rm), 2 * i + p->top, bits);
        __uint128_t product = isa_clmul64(n, m);
        if (bits == 64) {
            vreg_dest(a, p->rd)[2 * i] = product;
            vreg_dest(a, p->rd)[2 * i + 1] = product >> 64;
        } else {
            set_lane(vreg_dest(a, p->rd), i, bits * 2, product);
        }
    }
    return true;
}

SVE_TRANS(PMULL_PAIR, sve_field(ctx, A64_ZFR_AES) >= 3) {
    if (!dc_isar_feature(aa64_pmull, ctx)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned rd = 2 * p->rd;
    SVEVector out[2] = {0};
    for (unsigned i = 0; i < a64_vector_length(a) / 8; i += 2) {
        for (unsigned j = 0; j < 2; j++) {
            __uint128_t product = isa_clmul64(vreg(a, p->rn)[i + j], vreg(a, p->rm)[i + j]);
            if (p->accumulate) {
                product ^= ((__uint128_t)vreg(a, rd + j)[i + 1] << 64) | vreg(a, rd + j)[i];
            }
            out[j][i] = product;
            out[j][i + 1] = product >> 64;
        }
    }
    z_write(a, rd, out[0]);
    z_write(a, rd + 1, out[1]);
    return true;
}

SVE_TRANS(AES, sve_field(ctx, A64_ZFR_AES) >= 1) {
    CPUArchState* a = cpu_env(ctx->cpu);
    for (unsigned i = 0; i < a64_vector_length(a) / 8; i += 2) {
        uint64_t* state = &vreg_dest(a, p->rd)[i];
        if (p->rm < 0) {
            state[0] = isa_aes_mix_columns(state[0], p->inverse);
            state[1] = isa_aes_mix_columns(state[1], p->inverse);
        } else {
            a64_aes_round(state, &vreg(a, p->rm)[i], p->inverse, false);
        }
    }
    return true;
}

SVE_TRANS(AES_GROUP, sve_field(ctx, A64_ZFR_AES) >= 3) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned words = a64_vector_length(a) / 8;
    unsigned rd = p->rd << p->shift;
    unsigned count = 1U << p->shift;
    unsigned index = words <= 4 ? p->index % (words / 2) : p->index;

    for (unsigned base = 0; base < words; base += 8) {
        unsigned element = base + 2 * index;
        uint64_t key[2] = {0};

        /* Read the key before updating any register in the destination group. */
        if (element < words) {
            key[0] = vreg(a, p->rm)[element];
            key[1] = vreg(a, p->rm)[element + 1];
        }
        for (unsigned reg = rd; reg < rd + count; reg++) {
            for (unsigned i = base; i < MIN(base + 8, words); i += 2) {
                a64_aes_round(&vreg_dest(a, reg)[i], key, p->inverse, p->mix);
            }
        }
    }
    return true;
}

SVE_TRANS(SM4, sve_field(ctx, A64_ZFR_SM4)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!a->sve_vl) { /* SM4 in streaming mode requires FA64. */
        return false;
    }
    unsigned rn = p->rn < 0 ? p->rd : p->rn;
    for (unsigned i = 0; i < a64_vector_length(a) / 8; i += 2) {
        a64_sm4_round(&vreg_dest(a, p->rd)[i], &vreg(a, rn)[i], &vreg(a, p->rm)[i], p->rn >= 0);
    }
    return true;
}

SVE_TRANS(RAX1, sve_field(ctx, A64_ZFR_SHA3)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    for (unsigned i = 0; i < a64_vector_length(a) / 8; i++) {
        vreg_dest(a, p->rd)[i] = vreg(a, p->rn)[i] ^ rol64(vreg(a, p->rm)[i], 1);
    }
    return true;
}

SVE_TRANS(ADD_LONG, sve2(ctx)) {
    if (!p->esz) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz), narrow = bits / 2;
    unsigned first_bits = p->wide ? bits : narrow;
    unsigned ntop = p->ntop < 0 ? p->top : p->ntop;
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        uint64_t n = lane(vreg(a, p->rn), p->wide ? i : 2 * i + ntop, first_bits);
        uint64_t m = lane(vreg(a, p->rm), 2 * i + p->top, narrow);
        __int128 lhs = p->u ? (__int128)n : sext(n, first_bits);
        __int128 rhs = p->u ? (__int128)m : sext(m, narrow);
        __int128 value = p->op == 0 ? lhs + rhs : lhs - rhs;
        if (p->op >= 2 && value < 0) {
            value = -value;
        }
        if (p->op == 3) {
            value += lane(vreg(a, p->rd), i, bits);
        }
        set_lane(vreg_dest(a, p->rd), i, bits, value);
    }
    return true;
}

SVE_TRANS(MUL_LONG, sve2(ctx)) {
    if (!p->esz) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz), narrow = bits / 2;
    unsigned per_segment = 128 / narrow;
    unsigned ntop = p->ntop < 0 ? p->top : p->ntop;
    SVEVector out = {0};
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        unsigned j = p->index < 0 ? 2 * i + p->top : (2 * i & ~(per_segment - 1)) + p->index;
        uint64_t n = lane(vreg(a, p->rn), 2 * i + ntop, narrow);
        uint64_t m = lane(vreg(a, p->rm), j, narrow);
        __int128 lhs = p->u ? (__int128)n : sext(n, narrow);
        __int128 rhs = p->u ? (__int128)m : sext(m, narrow);
        __int128 value = lhs * rhs;
        if (p->sat) {
            value = sext(aarch64_saturate(NULL, 2 * value, bits, false), bits);
        }
        if (p->acc) {
            uint64_t dst = lane(vreg(a, p->rd), i, bits);
            __int128 acc = p->sat ? (__int128)sext(dst, bits) : dst;
            value = p->sub ? acc - value : acc + value;
            if (p->sat) {
                value = aarch64_saturate(NULL, value, bits, false);
            }
        }
        set_lane(out, i, bits, value);
    }
    z_write(a, p->rd, out);
    return true;
}

SVE_TRANS(MUL_HIGH, sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz), per_segment = 128 / bits;
    SVEVector out = {0};
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        unsigned j = p->index < 0 ? i : (i & ~(per_segment - 1)) + p->index;
        int64_t n = sext(lane(vreg(a, p->rn), i, bits), bits);
        int64_t m = sext(lane(vreg(a, p->rm), j, bits), bits);
        int64_t acc = p->acc ? sext(lane(vreg(a, p->rd), i, bits), bits) : 0;
        uint64_t value = aarch64_saturating_mul_high(NULL, n, m, acc, bits, p->round, p->sub);
        set_lane(out, i, bits, value);
    }
    z_write(a, p->rd, out);
    return true;
}

SVE_TRANS(INT_MUL, sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz), per_segment = 128 / bits;
    SVEVector out = {0};
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        unsigned j = p->index < 0 ? i : (i & ~(per_segment - 1)) + p->index;
        uint64_t n = lane(vreg(a, p->rn), i, bits), m = lane(vreg(a, p->rm), j, bits);
        set_lane(out, i, bits, int_bin(p->op, bits, n, m));
    }
    z_write(a, p->rd, out);
    return true;
}

static bool trans_SVE_FP8_MUL(DisasContext* ctx, arg_SVE_FP8_MUL* p) {
    if (p->op == A64_FP8_MATRIX && !cpu_env(ctx->cpu)->sve_vl) {
        return false;
    }
    return aarch64_fp8_multiply(ctx, p->rd, p->rn, p->rm, p->op,
                                a64_vector_length(cpu_env(ctx->cpu)), p->half, p->select, p->index);
}

SVE_TRANS(WIDEN_MAC, p->bf ? (p->subtract ? sve2p1(ctx) : sve_field(ctx, A64_ZFR_BF16)) : sve2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    float_status status = aarch64_fp_status(a);
    bool flush = a->fpcr & (1U << 19);
    SVEVector out = {0};

    for (unsigned i = 0; i < a64_vector_length(a) / 4; i++) {
        unsigned n = 2 * i + p->top;
        unsigned m = p->index < 0 ? n : (n & ~7U) + p->index;
        uint16_t x = lane(vreg(a, p->rn), n, 16), y = lane(vreg(a, p->rm), m, 16);
        float32 acc = lane(vreg(a, p->rd), i, 32);
        set_lane(out, i, 32, aarch64_fp_widening_mac(acc, x, y, flush, p->subtract, p->bf, &status));
    }
    z_write(a, p->rd, out);
    aarch64_fp_accumulate(a, &status);
    return true;
}

static bool sve_bfdot(CPUArchState* a, unsigned rd, unsigned rn, unsigned rm, int index, bool matrix) {
    bool extended = a->fpcr & (1U << 13);
    float_status status = aarch64_bfdot_status(a, extended);
    SVEVector out = {0};

    for (unsigned i = 0; i < a64_vector_length(a) / 4; i++) {
        unsigned n = matrix ? i & ~1U : i;
        unsigned m = matrix ? (i & ~3U) + (i & 1) * 2 : index < 0 ? i
                                                                  : (i & ~3U) + index;
        float32 acc = lane(vreg(a, rd), i, 32);
        acc = aarch64_bfdot_add(acc, lane(vreg(a, rn), n, 32), lane(vreg(a, rm), m, 32), extended, &status);
        if (matrix) {
            acc = aarch64_bfdot_add(acc, lane(vreg(a, rn), n + 1, 32), lane(vreg(a, rm), m + 1, 32),
                                    extended, &status);
        }
        set_lane(out, i, 32, acc);
    }
    z_write(a, rd, out);
    /* BFDOT and BFMMLA leave FPSR unchanged. */
    return true;
}

SVE_TRANS(FP_DOT, p->bf ? sve_field(ctx, A64_ZFR_BF16) : sve2p1(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    if (p->bf) {
        return sve_bfdot(a, p->rd, p->rn, p->rm, p->index, false);
    }
    float_status half_status = aarch64_fp_lane_status(a, 16);
    float_status status = aarch64_fp_status(a);
    SVEVector out = {0};
    for (unsigned i = 0; i < a64_vector_length(a) / 4; i++) {
        unsigned j = p->index < 0 ? i : (i & ~3U) + p->index;
        uint32_t n = lane(vreg(a, p->rn), i, 32);
        uint32_t m = lane(vreg(a, p->rm), j, 32);
        float32 product = float16_dot2(n, m, &half_status);
        float32 acc = lane(vreg(a, p->rd), i, 32);
        set_lane(out, i, 32, float32_add(acc, product, &status));
    }
    z_write(a, p->rd, out);
    aarch64_fp_accumulate_lanes(a, &half_status, 16);
    aarch64_fp_accumulate(a, &status);
    return true;
}

static bool trans_SVE_BFMM(DisasContext* ctx, arg_SVE_BFMM* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    return a->sve_vl && sve_bfdot(a, p->rd, p->rn, p->rm, -1, true);
}

SVE_TRANS(FMMLA, sve_field(ctx, p->dbl ? A64_ZFR_F64MM : A64_ZFR_F32MM)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = p->dbl ? 64 : 32, count = a64_vector_length(a) * 8 / bits;
    if (!a->sve_vl || count < 4) {
        return false;
    }
    float_status status = aarch64_fp_status(a);
    SVEVector out;
    memcpy(out, vreg(a, p->rd), a64_vector_length(a));

    for (unsigned base = 0; base + 4 <= count; base += 4) {
        for (unsigned i = 0; i < 4; i++) {
            unsigned n = base + (i & ~1U), m = base + (i & 1) * 2;
            uint64_t x0 = lane(vreg(a, p->rn), n, bits), x1 = lane(vreg(a, p->rn), n + 1, bits);
            uint64_t y0 = lane(vreg(a, p->rm), m, bits), y1 = lane(vreg(a, p->rm), m + 1, bits);
            uint64_t first = FP_LANE(bits, mul, x0, y0, &status);
            uint64_t second = FP_LANE(bits, mul, x1, y1, &status);
            uint64_t sum = FP_LANE(bits, add, first, second, &status);
            uint64_t value = FP_LANE(bits, add, lane(vreg(a, p->rd), base + i, bits), sum, &status);
            set_lane(out, base + i, bits, value);
        }
    }
    z_write(a, p->rd, out);
    aarch64_fp_accumulate(a, &status);
    return true;
}

static uint64_t sve_int_reduce(const CPUArchState* a, const arg_sve_red* p, unsigned start,
                               unsigned stride) {
    bool signed_add = p->op == 14;
    unsigned bits = element_bits(p->esz);
    uint64_t result;
    switch (p->op) {
    case 3:
        result = UINT64_C(1) << (bits - 1);
        break; /* SMAXV starts at INT_MIN. */
    case 5:
        result = ones(bits - 1);
        break; /* SMINV starts at INT_MAX. */
    case 6:
    case 12:
        result = ones(bits);
        break;
    default:
        result = 0;
        break;
    }
    for (unsigned i = start; i < a64_vector_length(a) >> p->esz; i += stride) {
        if (a64_predicate_active(preg(a, p->pg), i << p->esz)) {
            uint64_t value = lane(vreg(a, p->rn), i, bits);
            if (signed_add) {
                result += sext(value, bits);
            } else {
                result = int_bin(p->op, bits, result, value);
            }
        }
    }
    return result;
}

static bool trans_SVE_REDUCE(DisasContext* ctx, arg_SVE_REDUCE* p) {
    if (p->op == 14 && p->esz == 3) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    a64_write_v(a, p->rd, sve_int_reduce(a, p, 0, 1), 0);
    return true;
}

SVE_TRANS(QREDUCE, sve2p1(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz), stride = 128 / bits;
    uint64_t out[2] = {0};
    for (unsigned i = 0; i < stride; i++) {
        set_lane(out, i, bits, sve_int_reduce(a, p, i, stride));
    }
    a64_write_v(a, p->rd, out[0], out[1]);
    return true;
}

static uint64_t sve_fp_binary(unsigned op, unsigned bits, uint64_t n, uint64_t m, float_status* s) {
    uint64_t sign = UINT64_C(1) << (bits - 1), result;
    switch (op) {
    case 9: /* FABD */
        return FP_LANE(bits, sub, n, m, s) & ~sign;
    case 10:
        return aarch64_fp_scale(bits, n, m, s);
    case 11:
        return aarch64_fp_mul_extended(bits, n, m, s);
    case 12:
    case 13:
        return aarch64_fp_reciprocal_step(bits, op == 13, n, m, s);
    case 14: /* FTSMUL */
        result = FP_LANE(bits, mul, n, n, s);
        return FP_LANE(bits, is_any_nan, result) ? result : (result & ~sign) | ((m & 1) << (bits - 1));
    default:
        if (!aarch64_fp_binary(bits, op, n, m, s, &result)) {
            g_assert_not_reached();
        }
        return result;
    }
}

static bool sve_fp_arithmetic(DisasContext* ctx, const arg_sve_fp* p, uint64_t imm, bool reverse) {
    bool bfloat = p->esz == 0;
    CPUArchState* a = cpu_env(ctx->cpu);
    if (p->op == 14 && !a->sve_vl) {
        return false; /* FTSMUL requires FA64 in streaming mode. */
    }
    if (bfloat && (!a->sve_vl || !sve_field(ctx, A64_ZFR_B16B16) || reverse ||
                   p->op == 1 || (p->op > 7 && p->op != 10))) {
        return false;
    }
    unsigned esz = bfloat ? 1 : p->esz;
    unsigned bits = element_bits(esz), rn = p->pg < 0 ? p->rn : p->rd;
    unsigned status_bits = bfloat ? 32 : bits;
    float_status status = aarch64_fp_lane_status(a, status_bits);
    unsigned count = a64_vector_length(a) >> esz;
    SVEVector indexed_result = {0};
    uint64_t* out = p->index < 0 ? vreg_dest(a, p->rd) : indexed_result;
    for (unsigned i = 0; i < count; i++) {
        if (p->pg < 0 || a64_predicate_active(preg(a, p->pg), i << esz)) {
            unsigned j = i;
            if (p->index >= 0) {
                unsigned segment = 128 / bits;
                j = (i & ~(segment - 1)) + p->index;
            }
            uint64_t n = lane(vreg(a, rn), i, bits);
            uint64_t m = p->rm < 0 ? imm : lane(vreg(a, p->rm), j, bits);
            uint64_t value = bfloat ? aarch64_bfloat_binary(p->op, n, m, &status) : sve_fp_binary(p->op, bits, reverse ? m : n, reverse ? n : m, &status);
            set_lane(out, i, bits, value);
        }
    }
    if (p->index >= 0) {
        z_write(a, p->rd, indexed_result);
    }
    aarch64_fp_accumulate_lanes(a, &status, status_bits);
    return true;
}

static bool trans_SVE_FP(DisasContext* ctx, arg_SVE_FP* p) {
    return sve_fp_arithmetic(ctx, p, 0, false);
}

static bool trans_SVE_FP_REV(DisasContext* ctx, arg_SVE_FP_REV* p) {
    return sve_fp_arithmetic(ctx, p, 0, true);
}

static bool trans_SVE_FABS_MINMAX(DisasContext* ctx, arg_SVE_FABS_MINMAX* p) {
    if (!p->esz || !dc_isar_feature(aa64_faminmax, ctx)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    float_status status = aarch64_fp_status(a);
    status.flush_to_zero = status.flush_inputs_to_zero = false;

    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        if (a64_predicate_active(preg(a, p->pg), i << p->esz)) {
            uint64_t n = lane(vreg(a, p->rd), i, bits);
            uint64_t m = lane(vreg(a, p->rm), i, bits);
            uint64_t value = aarch64_fp_abs_minmax(bits, p->min, n, m, &status);
            set_lane(vreg_dest(a, p->rd), i, bits, value);
        }
    }
    aarch64_fp_accumulate(a, &status);
    return true;
}

static bool sve_complex_fp(DisasContext* ctx, const arg_sve_complex* p, bool multiply) {
    if (!p->esz) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    unsigned segment = 128 / bits;
    float_status status = aarch64_fp_lane_status(a, bits);
    SVEVector out;
    memcpy(out, vreg(a, p->rd), a64_vector_length(a));

    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        if (p->pg >= 0 && !a64_predicate_active(preg(a, p->pg), i << p->esz)) {
            continue;
        }
        unsigned pair = i & ~1U;
        unsigned j = p->index < 0 ? pair : (i & ~(segment - 1)) + 2 * p->index;
        uint64_t m = aarch64_rotate_complex_lane(vreg(a, p->rm), j, bits, p->rot, i & 1);
        uint64_t value;
        if (multiply) {
            uint64_t n = lane(vreg(a, p->rn), pair + (p->rot & 1), bits);
            value = FP_LANE(bits, muladd, n, m, lane(out, i, bits), 0, &status);
        } else {
            value = FP_LANE(bits, add, lane(out, i, bits), m, &status);
        }
        set_lane(out, i, bits, value);
    }
    z_write(a, p->rd, out);
    aarch64_fp_accumulate_lanes(a, &status, bits);
    return true;
}

static bool trans_SVE_FCADD(DisasContext* ctx, arg_SVE_FCADD* p) {
    arg_sve_complex args = {
        .rd = p->rd,
        .rn = p->rd,
        .rm = p->rm,
        .esz = p->esz,
        .pg = p->pg,
        .rot = 1 + 2 * p->rot,
        .index = -1,
    };
    return sve_complex_fp(ctx, &args, false);
}

static bool trans_SVE_FCMLA(DisasContext* ctx, arg_SVE_FCMLA* p) {
    return sve_complex_fp(ctx, p, true);
}

SVE_TRANS(FP_PAIR, p->op == 4 || p->op == 5 || sve2(ctx)) {
    if (!p->esz) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    float_status status = aarch64_fp_lane_status(a, bits);
    SVEVector out;
    memcpy(out, vreg(a, p->rd), a64_vector_length(a));

    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        if (a64_predicate_active(preg(a, p->pg), i << p->esz)) {
            const uint64_t* reg = vreg(a, i & 1 ? p->rm : p->rd);
            uint64_t first = lane(reg, i & ~1U, bits);
            uint64_t second = lane(reg, i | 1, bits);
            set_lane(out, i, bits, sve_fp_binary(p->op, bits, first, second, &status));
        }
    }
    z_write(a, p->rd, out);
    aarch64_fp_accumulate_lanes(a, &status, bits);
    return true;
}

SVE_TRANS(FCLAMP, sve2p1(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    bool bfloat = p->esz == 0;
    if (bfloat && (!a->sve_vl || !sve_field(ctx, A64_ZFR_B16B16))) {
        return false;
    }
    unsigned bits = bfloat ? 16 : element_bits(p->esz);
    float_status status = aarch64_fp_lane_status(a, bfloat ? 32 : bits);

    for (unsigned i = 0; i < a64_vector_length(a) * 8 / bits; i++) {
        uint64_t d = lane(vreg(a, p->rd), i, bits);
        uint64_t n = lane(vreg(a, p->rn), i, bits);
        uint64_t m = lane(vreg(a, p->rm), i, bits);
        set_lane(vreg_dest(a, p->rd), i, bits, aarch64_fp_clamp(bits, bfloat, d, n, m, &status));
    }
    aarch64_fp_accumulate_lanes(a, &status, bfloat ? 32 : bits);
    return true;
}

/* Architectural constants as tabulated by QEMU's sve_helper.c. */
static uint64_t sve_fp_exp_coefficient(unsigned esz, uint64_t n) {
    static const uint16_t half[] = {
        0x0000,
        0x0016,
        0x002d,
        0x0045,
        0x005d,
        0x0075,
        0x008e,
        0x00a8,
        0x00c2,
        0x00dc,
        0x00f8,
        0x0114,
        0x0130,
        0x014d,
        0x016b,
        0x0189,
        0x01a8,
        0x01c8,
        0x01e8,
        0x0209,
        0x022b,
        0x024e,
        0x0271,
        0x0295,
        0x02ba,
        0x02e0,
        0x0306,
        0x032e,
        0x0356,
        0x037f,
        0x03a9,
        0x03d4,
    };
    static const uint32_t single[] = {
        0x000000,
        0x0164d2,
        0x02cd87,
        0x043a29,
        0x05aac3,
        0x071f62,
        0x08980f,
        0x0a14d5,
        0x0b95c2,
        0x0d1adf,
        0x0ea43a,
        0x1031dc,
        0x11c3d3,
        0x135a2b,
        0x14f4f0,
        0x16942d,
        0x1837f0,
        0x19e046,
        0x1b8d3a,
        0x1d3eda,
        0x1ef532,
        0x20b051,
        0x227043,
        0x243516,
        0x25fed7,
        0x27cd94,
        0x29a15b,
        0x2b7a3a,
        0x2d583f,
        0x2f3b79,
        0x3123f6,
        0x3311c4,
        0x3504f3,
        0x36fd92,
        0x38fbaf,
        0x3aff5b,
        0x3d08a4,
        0x3f179a,
        0x412c4d,
        0x4346cd,
        0x45672a,
        0x478d75,
        0x49b9be,
        0x4bec15,
        0x4e248c,
        0x506334,
        0x52a81e,
        0x54f35b,
        0x5744fd,
        0x599d16,
        0x5bfbb8,
        0x5e60f5,
        0x60ccdf,
        0x633f89,
        0x65b907,
        0x68396a,
        0x6ac0c7,
        0x6d4f30,
        0x6fe4ba,
        0x728177,
        0x75257d,
        0x77d0df,
        0x7a83b3,
        0x7d3e0c,
    };
    static const uint64_t double_precision[] = {
        0x0000000000000,
        0x02c9a3e778061,
        0x059b0d3158574,
        0x0874518759bc8,
        0x0b5586cf9890f,
        0x0e3ec32d3d1a2,
        0x11301d0125b51,
        0x1429aaea92de0,
        0x172b83c7d517b,
        0x1a35beb6fcb75,
        0x1d4873168b9aa,
        0x2063b88628cd6,
        0x2387a6e756238,
        0x26b4565e27cdd,
        0x29e9df51fdee1,
        0x2d285a6e4030b,
        0x306fe0a31b715,
        0x33c08b26416ff,
        0x371a7373aa9cb,
        0x3a7db34e59ff7,
        0x3dea64c123422,
        0x4160a21f72e2a,
        0x44e086061892d,
        0x486a2b5c13cd0,
        0x4bfdad5362a27,
        0x4f9b2769d2ca7,
        0x5342b569d4f82,
        0x56f4736b527da,
        0x5ab07dd485429,
        0x5e76f15ad2148,
        0x6247eb03a5585,
        0x6623882552225,
        0x6a09e667f3bcd,
        0x6dfb23c651a2f,
        0x71f75e8ec5f74,
        0x75feb564267c9,
        0x7a11473eb0187,
        0x7e2f336cf4e62,
        0x82589994cce13,
        0x868d99b4492ed,
        0x8ace5422aa0db,
        0x8f1ae99157736,
        0x93737b0cdc5e5,
        0x97d829fde4e50,
        0x9c49182a3f090,
        0xa0c667b5de565,
        0xa5503b23e255d,
        0xa9e6b5579fdbf,
        0xae89f995ad3ad,
        0xb33a2b84f15fb,
        0xb7f76f2fb5e47,
        0xbcc1e904bc1d2,
        0xc199bdd85529c,
        0xc67f12e57d14b,
        0xcb720dcef9069,
        0xd072d4a07897c,
        0xd5818dcfba487,
        0xda9e603db3285,
        0xdfc97337b9b5f,
        0xe502ee78b3ff6,
        0xea4afa2a490da,
        0xefa1bee615a27,
        0xf50765b6e4540,
        0xfa7c1819e90d8,
    };

    switch (esz) {
    case 1:
        return half[n & 31] | (extract64(n, 5, 5) << 10);
    case 2:
        return single[n & 63] | (extract64(n, 6, 8) << 23);
    default:
        return double_precision[n & 63] | (extract64(n, 6, 11) << 52);
    }
}

static bool trans_SVE_FEXPA(DisasContext* ctx, arg_SVE_FEXPA* p) {
    if (!p->esz) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        uint64_t value = sve_fp_exp_coefficient(p->esz, lane(vreg(a, p->rn), i, bits));
        set_lane(vreg_dest(a, p->rd), i, bits, value);
    }
    return true;
}

static bool trans_SVE_FTSSEL(DisasContext* ctx, arg_SVE_FTSSEL* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!p->esz || !a->sve_vl) {
        return false;
    }
    unsigned bits = element_bits(p->esz);
    uint64_t one = aarch64_fp_imm(0x70, bits);
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        uint64_t control = lane(vreg(a, p->rm), i, bits);
        uint64_t value = control & 1 ? one : lane(vreg(a, p->rn), i, bits);
        set_lane(vreg_dest(a, p->rd), i, bits, value ^ ((control >> 1 & 1) << (bits - 1)));
    }
    return true;
}

static bool trans_SVE_FTMAD(DisasContext* ctx, arg_SVE_FTMAD* p) {
    /* FTMAD selects a coefficient bank by the sign of the second operand. */
    static const uint64_t coefficients[3][16] = {
        {
            0x3c00,
            0xb155,
            0x2030,
            0x0000,
            0x0000,
            0x0000,
            0x0000,
            0x0000,
            0x3c00,
            0xb800,
            0x293a,
            0x0000,
            0x0000,
            0x0000,
            0x0000,
            0x0000,
        },
        {
            0x3f800000,
            0xbe2aaaab,
            0x3c088886,
            0xb95008b9,
            0x36369d6d,
            0x00000000,
            0x00000000,
            0x00000000,
            0x3f800000,
            0xbf000000,
            0x3d2aaaa6,
            0xbab60705,
            0x37cd37cc,
            0x00000000,
            0x00000000,
            0x00000000,
        },
        {
            0x3ff0000000000000,
            0xbfc5555555555543,
            0x3f8111111110f30c,
            0xbf2a01a019b92fc6,
            0x3ec71de351f3d22b,
            0xbe5ae5e2b60f7b91,
            0x3de5d8408868552f,
            0x0000000000000000,
            0x3ff0000000000000,
            0xbfe0000000000000,
            0x3fa5555555555536,
            0xbf56c16c16c13a0b,
            0x3efa01a019b1e8d8,
            0xbe927e4f7282f468,
            0x3e21ee96d2641b13,
            0xbda8f76380fbb401,
        },
    };
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!p->esz || !a->sve_vl) {
        return false;
    }
    unsigned bits = element_bits(p->esz);
    uint64_t sign = UINT64_C(1) << (bits - 1);
    float_status status = aarch64_fp_lane_status(a, bits);
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        uint64_t n = lane(vreg(a, p->rd), i, bits);
        uint64_t m = lane(vreg(a, p->rm), i, bits);
        unsigned index = p->imm + (m & sign ? 8 : 0);
        uint64_t coeff = coefficients[p->esz - 1][index];
        uint64_t value = FP_LANE(bits, muladd, n, m & ~sign, coeff, 0, &status);
        set_lane(vreg_dest(a, p->rd), i, bits, value);
    }
    aarch64_fp_accumulate_lanes(a, &status, bits);
    return true;
}

static bool trans_SVE_FP_IMM(DisasContext* ctx, arg_SVE_FP_IMM* p) {
    if (!p->esz) {
        return false;
    }
    static const uint8_t ops[] = {2, 3, 0, 3, 6, 7, 4, 5};
    arg_sve_fp fp = {.op = ops[p->op], .rd = p->rd, .rm = -1, .pg = p->pg, .esz = p->esz, .index = -1};
    unsigned imm = p->imm ? (p->op == 2 ? 0x00 : 0x70) : 0x60;
    uint64_t value = !p->imm && p->op >= 4 ? 0 : aarch64_fp_imm(imm, element_bits(p->esz));
    return sve_fp_arithmetic(ctx, &fp, value, p->op == 3);
}

static uint64_t sve_logb(unsigned bits, uint64_t value, float_status* s) {
    unsigned exp_bits = bits == 16 ? 5 : bits == 32 ? 8
                                                    : 11;
    unsigned frac_bits = bits - exp_bits - 1;
    unsigned bias = ones(exp_bits - 1);
    uint64_t x = FP_LANE(bits, squash_input_denormal, value, s);
    uint64_t exponent = (x >> frac_bits) & ones(exp_bits);
    uint64_t fraction = x & ones(frac_bits);

    if (!exponent && fraction) {
        float_raise(float_flag_input_denormal_used, s);
        return (int64_t)(64 - clz64(fraction)) - frac_bits - bias;
    }
    if (exponent && exponent != ones(exp_bits)) {
        return (int64_t)exponent - bias;
    }
    if (exponent && !fraction) {
        return ones(bits - 1);
    }
    float_raise(float_flag_invalid, s);
    return UINT64_C(1) << (bits - 1);
}

static uint64_t sve_fp_unary(unsigned op, unsigned bits, uint64_t value, float_status* s) {
    switch (op) {
    case 0:
        return bits == 16 ? aarch64_recpe_f16(value, s) : bits == 32 ? aarch64_recpe_f32(value, s)
                                                                     : aarch64_recpe_f64(value, s);
    case 1:
        return bits == 16 ? aarch64_rsqrte_f16(value, s) : bits == 32 ? aarch64_rsqrte_f32(value, s)
                                                                      : aarch64_rsqrte_f64(value, s);
    case 2:
        return aarch64_fp_reciprocal_exponent(bits, value, s);
    case 3:
        return FP_LANE(bits, sqrt, value, s);
    default:
        return sve_logb(bits, value, s);
    }
}

SVE_TRANS(FP_UNARY, p->zero ? sve2p2(ctx) : p->op != 4 || sve2(ctx)) {
    if (!p->esz) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    float_status status = aarch64_fp_lane_status(a, bits);
    for (unsigned i = 0; i < (a64_vector_length(a) >> p->esz); i++) {
        if (p->pg < 0 || a64_predicate_active(preg(a, p->pg), i << p->esz)) {
            uint64_t source = lane(vreg(a, p->rn), i, bits);
            set_lane(vreg_dest(a, p->rd), i, bits, sve_fp_unary(p->op, bits, source, &status));
        } else if (p->zero) {
            set_lane(vreg_dest(a, p->rd), i, bits, 0);
        }
    }
    aarch64_fp_accumulate_lanes(a, &status, bits);
    return true;
}

static bool sve_round(CPUArchState* a, unsigned rd, unsigned rn, unsigned pg, unsigned esz,
                      unsigned mode, unsigned range, bool zero) {
    unsigned bits = element_bits(esz);
    float_status status = aarch64_fp_lane_status(a, bits);
    if (mode < 4) {
        status.float_rounding_mode = aarch64_fp_rounding_mode(mode);
    } else if (mode == 4) {
        status.float_rounding_mode = float_round_ties_away;
    }

    for (unsigned i = 0; i < (a64_vector_length(a) >> esz); i++) {
        if (a64_predicate_active(preg(a, pg), i << esz)) {
            uint64_t value = lane(vreg(a, rn), i, bits);
            value = range ? aarch64_fp_round_range(bits, value, range, &status) : aarch64_fp_round_integral(bits, value, mode == 6, &status);
            set_lane(vreg_dest(a, rd), i, bits, value);
        } else if (zero) {
            set_lane(vreg_dest(a, rd), i, bits, 0);
        }
    }
    aarch64_fp_accumulate_lanes(a, &status, bits);
    return true;
}

SVE_TRANS(FRINT, !p->zero || sve2p2(ctx)) {
    return p->esz && p->mode != 5 &&
           sve_round(cpu_env(ctx->cpu), p->rd, p->rn, p->pg, p->esz, p->mode, 0, p->zero);
}

SVE_TRANS(FRANGE, sve2p2(ctx)) {
    return sve_round(cpu_env(ctx->cpu), p->rd, p->rn, p->pg, p->dbl ? 3 : 2,
                     p->exact ? 6 : 3, p->lg ? 64 : 32, p->zero);
}

static bool trans_SVE_FP8_WIDEN(DisasContext* ctx, arg_SVE_FP8_WIDEN* p) {
    if (!dc_isar_feature(aa64_f8cvt, ctx)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    A64FP8Conversion conv = aarch64_fp8_source(a, p->second, p->bf);
    for (unsigned i = 0; i < a64_vector_length(a) / 2; i++) {
        uint8_t input = lane(vreg(a, p->rn), 2 * i + p->top, 8);
        uint16_t value = p->bf ? float8_to_bfloat16(input, conv.format, conv.scale, &conv.status) : float8_to_float16(input, conv.format, conv.scale, &conv.status);
        set_lane(vreg_dest(a, p->rd), i, 16, value);
    }
    aarch64_fp8_accumulate(a, &conv.status);
    return true;
}

static bool trans_SVE_FP8_NARROW(DisasContext* ctx, arg_SVE_FP8_NARROW* p) {
    if (!dc_isar_feature(aa64_f8cvt, ctx)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = p->fp32 ? 32 : 16;
    unsigned lanes = a64_vector_length(a) * 8 / bits;
    A64FP8Conversion conv = aarch64_fp8_destination(a, !p->fp32 && !p->bf);
    SVEVector out = {0};
    if (p->top) {
        memcpy(out, vreg(a, p->rd), a64_vector_length(a));
    }
    for (unsigned i = 0; i < lanes; i++) {
        for (unsigned j = 0; j < 2; j++) {
            uint64_t input = lane(vreg(a, 2 * p->rn + j), i, bits);
            uint8_t value;
            if (p->fp32) {
                value = float32_to_float8(input, conv.format, conv.scale, conv.saturate, &conv.status);
            } else if (p->bf) {
                value = bfloat16_to_float8(input, conv.format, conv.scale, conv.saturate, &conv.status);
            } else {
                value = float16_to_float8(input, conv.format, conv.scale, conv.saturate, &conv.status);
            }
            /* Interleave the input pair. FP32 results occupy even or odd bytes. */
            unsigned index = (2 * i + j) * (bits / 16) + p->top;
            set_lane(out, index, 8, value);
        }
    }
    z_write(a, p->rd, out);
    aarch64_fp8_accumulate(a, &conv.status);
    return true;
}

SVE_TRANS(PREC, (!p->zero || sve2p2(ctx)) &&
                    (p->bf ? sve_field(ctx, A64_ZFR_BF16) : !(p->top || p->odd) || sve2(ctx))) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned esz = MAX(p->src, p->dst), bits = element_bits(esz);
    unsigned src = element_bits(p->src), dst = element_bits(p->dst);
    bool narrow_top = p->top && dst < src;
    unsigned dst_bits = narrow_top ? dst : bits;
    float_status status = aarch64_fp_status(a);
    if (p->odd) {
        status.float_rounding_mode = float_round_to_odd;
    }

    for (unsigned i = 0; i < (a64_vector_length(a) >> esz); i++) {
        uint64_t value = 0;
        if (a64_predicate_active(preg(a, p->pg), i << esz)) {
            unsigned index = i * (bits / src) + (p->top && src < dst);
            uint64_t input = lane(vreg(a, p->rn), index, src);
            value = p->bf ? float32_to_bfloat16(input, &status) : aarch64_fp_convert_precision(src, dst, input, true, &status);
        } else if (!p->zero) {
            continue;
        }
        set_lane(vreg_dest(a, p->rd), narrow_top ? 2 * i + 1 : i, dst_bits, value);
    }
    aarch64_fp_accumulate(a, &status);
    return true;
}

SVE_TRANS(CVT, p->merge || sve2p2(ctx)) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned esz = MAX(p->src, p->dst), bits = element_bits(esz);
    unsigned src = element_bits(p->src), dst = element_bits(p->dst);
    unsigned fp_bits = p->to_int ? src : dst;
    float_status status = aarch64_fp_lane_status(a, fp_bits);

    for (unsigned i = 0; i < a64_vector_length(a) >> esz; i++) {
        uint64_t result = 0;
        if (a64_predicate_active(preg(a, p->pg), i << esz)) {
            uint64_t input = lane(vreg(a, p->rn), i, bits) & ones(src);
            if (p->to_int) {
                result = aarch64_fp_to_int(src, input, p->uns, dst,
                                           float_round_to_zero, 0, &status);
            } else {
                uint64_t value = p->uns ? input : sext(input, src);
                result = aarch64_int_to_fp(dst, value, p->uns, 0, &status);
            }
        } else if (p->merge) {
            continue;
        }
        set_lane(vreg_dest(a, p->rd), i, bits, result);
    }
    aarch64_fp_accumulate_lanes(a, &status, fp_bits);
    return true;
}

static bool sve_fp_compare(unsigned op, unsigned bits, uint64_t n, uint64_t m,
                           float_status* status) {
    if (op >= 7) {
        n &= ones(bits - 1);
        m &= ones(bits - 1);
    }
    FloatRelation relation = op >= 4 && op <= 6 ? FP_LANE(bits, compare_quiet, n, m, status) : FP_LANE(bits, compare, n, m, status);
    switch (op) {
    case 0:
    case 7:
        return relation == float_relation_greater || relation == float_relation_equal;
    case 1:
    case 8:
        return relation == float_relation_greater;
    case 2:
        return relation == float_relation_less;
    case 3:
        return relation <= float_relation_equal;
    case 4:
        return relation == float_relation_equal;
    case 5:
        return relation != float_relation_equal;
    default:
        return relation == float_relation_unordered;
    }
}

static bool trans_SVE_FCMP(DisasContext* ctx, arg_SVE_FCMP* p) {
    if (!p->esz) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    float_status status = aarch64_fp_lane_status(a, bits);
    SVEPredicate out = {0};
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        unsigned byte = i << p->esz;
        if (a64_predicate_active(preg(a, p->pg), byte)) {
            uint64_t n = lane(vreg(a, p->rn), i, bits);
            uint64_t m = p->rm < 0 ? 0 : lane(vreg(a, p->rm), i, bits);
            if (sve_fp_compare(p->op, bits, n, m, &status)) {
                p_set(out, byte);
            }
        }
    }
    memcpy(preg_dest(a, p->rd), out, sizeof(out));
    aarch64_fp_accumulate_lanes(a, &status, bits);
    return true;
}

static uint64_t sve_reduce_identity(unsigned op, unsigned bits, float_status* status) {
    uint64_t infinity = bits == 16 ? float16_infinity : bits == 32 ? float32_infinity
                                                                   : float64_infinity;
    switch (op) {
    case 4:
        return infinity | (UINT64_C(1) << (bits - 1));
    case 5:
        return infinity;
    case 6:
    case 7:
        return FP_LANE(bits, default_nan, status);
    default:
        return 0;
    }
}

static uint64_t sve_fp_reduce(CPUArchState* a, const arg_sve_red* p, unsigned start,
                              unsigned stride, unsigned count, float_status* status) {
    unsigned bits = element_bits(p->esz);
    uint64_t identity = sve_reduce_identity(p->op, bits, status);
    uint64_t values[A64_SVE_MAX_VL / sizeof(uint16_t)];
    unsigned rounded = 1U << (64 - clz64(count - 1));

    for (unsigned i = 0; i < rounded; i++) {
        unsigned elem = start + i * stride;
        values[i] = i < count && a64_predicate_active(preg(a, p->pg), elem << p->esz) ? lane(vreg(a, p->rn), elem, bits) : identity;
    }
    /* Pad the pairwise reduction tree to a power of two with the identity. */
    for (unsigned width = rounded / 2; width; width /= 2) {
        for (unsigned i = 0; i < width; i++) {
            values[i] = sve_fp_binary(p->op, bits, values[i * 2], values[i * 2 + 1], status);
        }
    }
    return values[0];
}

static bool trans_SVE_FREDUCE(DisasContext* ctx, arg_SVE_FREDUCE* p) {
    if (!p->esz) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    float_status status = aarch64_fp_lane_status(a, bits);
    uint64_t value = sve_fp_reduce(a, p, 0, 1, a64_vector_length(a) >> p->esz, &status);
    a64_write_v(a, p->rd, value, 0);
    aarch64_fp_accumulate_lanes(a, &status, bits);
    return true;
}

SVE_TRANS(FQREDUCE, sve2p1(ctx)) {
    if (!p->esz) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz), stride = 128 / bits;
    float_status status = aarch64_fp_lane_status(a, bits);
    uint64_t out[2] = {0};
    for (unsigned i = 0; i < stride; i++) {
        uint64_t value = sve_fp_reduce(a, p, i, stride, a64_vector_length(a) / 16, &status);
        set_lane(out, i, bits, value);
    }
    a64_write_v(a, p->rd, out[0], out[1]);
    aarch64_fp_accumulate_lanes(a, &status, bits);
    return true;
}

static bool trans_SVE_FADDA(DisasContext* ctx, arg_SVE_FADDA* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!p->esz || !a->sve_vl) {
        return false;
    }
    unsigned bits = element_bits(p->esz);
    float_status status = aarch64_fp_lane_status(a, bits);
    uint64_t value = lane(vreg(a, p->rd), 0, bits);
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        if (a64_predicate_active(preg(a, p->pg), i << p->esz)) {
            value = FP_LANE(bits, add, value, lane(vreg(a, p->rn), i, bits), &status);
        }
    }
    a64_write_v(a, p->rd, value, 0);
    aarch64_fp_accumulate_lanes(a, &status, bits);
    return true;
}

static bool int_compare(unsigned op, unsigned bits, uint64_t n, uint64_t m) {
    switch (op) {
    case 0:
        return n >= m;
    case 1:
        return n > m;
    case 2:
        return sext(n, bits) >= sext(m, bits);
    case 3:
        return sext(n, bits) > sext(m, bits);
    case 4:
        return n == m;
    case 5:
        return n != m;
    case 6:
        return n < m;
    case 7:
        return n <= m;
    case 8:
        return sext(n, bits) < sext(m, bits);
    default:
        return sext(n, bits) <= sext(m, bits);
    }
}

static bool sve_compare(DisasContext* ctx, const arg_sve_cmp* p, bool wide) {
    if (wide && p->esz == 3) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = element_bits(p->esz);
    SVEPredicate out = {0}, guard = {0};
    for (unsigned i = 0; i < a64_vector_length(a) >> p->esz; i++) {
        unsigned byte = i << p->esz;
        if (a64_predicate_active(preg(a, p->pg), byte)) {
            uint64_t n = lane(vreg(a, p->rn), i, bits), m;
            if (wide) {
                m = vreg(a, p->rm)[byte / 8];
                if (p->op >= 2 && p->op != 6 && p->op != 7) {
                    n = sext(n, bits);
                }
            } else {
                m = p->rm < 0 ? (uint64_t)p->imm & ones(bits) : lane(vreg(a, p->rm), i, bits);
            }
            p_set(guard, byte);
            if (int_compare(p->op, wide ? 64 : bits, n, m)) {
                p_set(out, byte);
            }
        }
    }
    p_test(a, out, guard);
    memcpy(preg_dest(a, p->rd), out, sizeof(out));
    return true;
}

static bool trans_SVE_CMP(DisasContext* ctx, arg_SVE_CMP* p) {
    return sve_compare(ctx, p, false);
}
static bool trans_SVE_CMP_WIDE(DisasContext* ctx, arg_SVE_CMP_WIDE* p) {
    return sve_compare(ctx, p, true);
}

static bool trans_SVE_WHOLE(DisasContext* ctx, arg_SVE_WHOLE* p) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    unsigned bytes = p->pred ? a64_vector_length(a) / 8 : a64_vector_length(a);
    uint64_t addr = reg_sp(a, p->rn) + (uint64_t)p->imm * bytes;
    SVEVector out = {0};

    a64_check_sp(cpu, p->rn);
    for (unsigned i = 0; i < bytes; i += 8) {
        unsigned size = MIN(8, bytes - i);
        if (p->store) {
            const uint64_t* src = p->pred ? preg(a, p->rd) : vreg(a, p->rd);
            cpu_st(cpu, addr + i, size, src[i / 8]);
        } else {
            out[i / 8] = cpu_ld(cpu, addr + i, size);
        }
    }
    if (!p->store) {
        uint64_t* dst = p->pred ? preg_dest(a, p->rd) : vreg_dest(a, p->rd);
        memcpy(dst, out, p->pred ? sizeof(SVEPredicate) : bytes);
    }
    return true;
}

typedef enum SVEAccess {
    SVE_LOAD,
    SVE_FIRST_FAULT,
    SVE_NONFAULT,
    SVE_STORE,
} SVEAccess;

typedef struct SVEMemoryType {
    unsigned esz, msz;
    bool sign;
} SVEMemoryType;

static const SVEMemoryType sve_load_type[] = {
    {0, 0, false},
    {1, 0, false},
    {2, 0, false},
    {3, 0, false},
    {3, 2, true},
    {1, 1, false},
    {2, 1, false},
    {3, 1, false},
    {3, 1, true},
    {2, 1, true},
    {2, 2, false},
    {3, 2, false},
    {3, 0, true},
    {2, 0, true},
    {1, 0, true},
    {3, 3, false},
};

void a64_check_vector_store(CPUState* cpu, uint64_t addr, unsigned size) {
#ifdef CONFIG_USER_ONLY
    uint64_t clean = aarch64_untag_user(addr);
    unsigned prefix = MIN(size, exec_page_remaining(clean));
    linux_user_access(cpu, clean, prefix, PROT_WRITE);
    if (prefix < size) {
        linux_user_access(cpu, clean + prefix, size - prefix, PROT_WRITE);
    }
#else
    for (unsigned n = 0; n < size;) {
        interp_translate(cpu, addr + n, MMU_DATA_STORE);
        n += MIN(size - n, exec_page_remaining(addr + n));
    }
#endif
}

/* Inactive/fault-suppressed lanes must not take an exception or read MMIO. */
static bool sve_readable(CPUState* cpu, uint64_t addr, unsigned bytes) {
#ifdef CONFIG_USER_ONLY
    return linux_user_host(cpu, aarch64_untag_user(addr), bytes, PROT_READ) != NULL;
#else
    for (unsigned n = 0; n < bytes;) {
        uint64_t pa;
        unsigned part = MIN(bytes - n, exec_page_remaining(addr + n));
        if (!interp_probe_read(cpu, addr + n, &pa) || !interp_phys_ptr(cpu, pa, part, false)) {
            return false;
        }
        n += part;
    }
    return true;
#endif
}

void a64_load_vector_element(CPUState* cpu, uint64_t* out, unsigned i, unsigned esz,
                             unsigned size, bool sign, uint64_t addr) {
    if (esz == 4) {
        if (size == 16) {
            interp_load_words(cpu, addr, out + 2 * i, size);
        } else {
            out[2 * i] = cpu_ld(cpu, addr, size);
            out[2 * i + 1] = 0;
        }
    } else {
        uint64_t value = cpu_ld(cpu, addr, size);
        set_lane(out, i, element_bits(esz), sign ? sext(value, 8 * size) : value);
    }
}

void a64_store_vector_element(CPUState* cpu, const uint64_t* src, unsigned i, unsigned esz,
                              unsigned size, uint64_t addr) {
    if (size == 16) {
        interp_store_words(cpu, addr, src + 2 * i, size);
    } else {
        uint64_t value = esz == 4 ? src[2 * i] : lane(src, i, element_bits(esz));
        cpu_st(cpu, addr, size, value);
    }
}

static bool sve_mem(DisasContext* ctx, arg_sve_mem* p, SVEAccess access) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    bool store = access == SVE_STORE;
    bool limit_faults = access == SVE_FIRST_FAULT || access == SVE_NONFAULT;
    SVEMemoryType type = store ? (SVEMemoryType){p->type & 3, p->type >> 2, false} : sve_load_type[p->type];
    unsigned esz = type.esz, msz = type.msz;
    if (msz > esz || (limit_faults ? !a->sve_vl : p->rm == 31)) {
        return false;
    }
    unsigned count = a64_vector_length(a) >> esz, bytes = 1U << msz;
    uint64_t offset = p->rm < 0 ? (uint64_t)p->imm * count : reg(a, p->rm);
    uint64_t addr = reg_sp(a, p->rn) + (offset << msz);
    SVEVector out = {0};
    bool first = true;
    uint64_t first_page = 0;

    a64_check_sp(cpu, p->rn);
    if (store) {
        for (unsigned i = 0; i < count; i++) {
            if (a64_predicate_active(preg(a, p->pg), i << esz)) {
                a64_check_vector_store(cpu, addr + i * bytes, bytes);
            }
        }
    }
    for (unsigned i = 0; i < count; i++, addr += bytes) {
        if (!a64_predicate_active(preg(a, p->pg), i << esz)) {
            continue;
        }
        if (store) {
            a64_store_vector_element(cpu, vreg(a, p->rd), i, esz, bytes, addr);
            continue;
        }
        if (limit_faults) {
            uint64_t clean = INTERP_USER_ONLY ? aarch64_untag_user(addr) : addr;
            /* As in QEMU, only the first active element may span pages. */
            if (first) {
                first_page = clean & ~EXEC_PAGE_OFFSET_MASK;
            } else if (((clean + bytes - 1) & ~EXEC_PAGE_OFFSET_MASK) != first_page) {
                clear_predicate_after(preg_dest(a, A64_FFR), i << esz);
                break;
            }
            if ((access == SVE_NONFAULT || !first) &&
                !sve_readable(cpu, clean, bytes)) {
                clear_predicate_after(preg_dest(a, A64_FFR), i << esz);
                break;
            }
            first = false;
        }
        a64_load_vector_element(cpu, out, i, esz, bytes, type.sign, addr);
    }
    if (!store) {
        z_write(a, p->rd, out);
    }
    return true;
}

static bool trans_SVE_LOAD(DisasContext* ctx, arg_SVE_LOAD* p) {
    return sve_mem(ctx, p, SVE_LOAD);
}
static bool trans_SVE_LDFF(DisasContext* ctx, arg_SVE_LDFF* p) {
    return sve_mem(ctx, p, SVE_FIRST_FAULT);
}
static bool trans_SVE_LDNF(DisasContext* ctx, arg_SVE_LDNF* p) {
    return sve_mem(ctx, p, SVE_NONFAULT);
}
static bool trans_SVE_STORE(DisasContext* ctx, arg_SVE_STORE* p) {
    return sve_mem(ctx, p, SVE_STORE);
}

static uint64_t sve_address_offset(const CPUArchState* a, const arg_sve_indexed* p, unsigned i) {
    unsigned bits = element_bits(MIN(p->esz, 3));
    uint64_t offset = lane(vreg(a, p->rz), p->esz == 4 ? 2 * i : i, bits);
    if (p->extend < 2) {
        offset = p->extend ? sext(offset, 32) : (uint32_t)offset;
    }
    return offset << (p->scale * p->msz);
}

static bool sve_indexed_mem(DisasContext* ctx, const arg_sve_indexed* p) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (!a->sve_vl || p->msz + !p->uns > p->esz || (!p->msz && p->scale)) {
        return false;
    }
    unsigned bytes = 1U << p->msz, count = a64_vector_length(a) >> p->esz;
    uint64_t base;
    switch (p->base) {
    case 0:
        a64_check_sp(cpu, p->rb);
        base = reg_sp(a, p->rb);
        break;
    case 1:
        base = (uint64_t)p->rb << p->msz;
        break;
    default:
        base = reg(a, p->rb);
        break;
    }

    if (p->store) {
        uint64_t addresses[A64_SVE_MAX_VL / sizeof(uint32_t)];

        /* Validate every enabled address before making any store visible. */
        for (unsigned i = 0; i < count; i++) {
            if (!a64_predicate_active(preg(a, p->pg), i << p->esz)) {
                continue;
            }
            uint64_t va = base + sve_address_offset(a, p, i);
            a64_check_vector_store(cpu, va, bytes);
            addresses[i] = va;
        }
        for (unsigned i = 0; i < count; i++) {
            if (a64_predicate_active(preg(a, p->pg), i << p->esz)) {
                a64_store_vector_element(cpu, vreg(a, p->rd), i, p->esz, bytes, addresses[i]);
            }
        }
    } else {
        SVEVector out = {0};
        bool first = true;
        for (unsigned i = 0; i < count; i++) {
            unsigned byte = i << p->esz;
            if (!a64_predicate_active(preg(a, p->pg), byte)) {
                continue;
            }
            uint64_t va = base + sve_address_offset(a, p, i);
            uint64_t clean = INTERP_USER_ONLY ? aarch64_untag_user(va) : va;
            if (p->first && !first &&
                (bytes > exec_page_remaining(clean) ||
                 !sve_readable(cpu, clean, bytes))) {
                clear_predicate_after(preg_dest(a, A64_FFR), byte);
                break;
            }
            a64_load_vector_element(cpu, out, i, p->esz, bytes, !p->uns, va);
            first = false;
        }
        z_write(a, p->rd, out);
    }
    return true;
}

SVE_TRANS(GATHER, p->esz == 4 ? sve2p1(ctx) : p->base != 2 || sve2(ctx)) {
    return sve_indexed_mem(ctx, p);
}
SVE_TRANS(SCATTER, p->esz == 4 ? sve2p1(ctx) : p->base != 2 || sve2(ctx)) {
    return sve_indexed_mem(ctx, p);
}

SVE_TRANS(CONTIG, p->esz != 4 || sve2p1(ctx)) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (p->rm == 31 ||
        (p->esz == 4 && !p->nreg && (p->msz == 4 || !a->sve_vl))) {
        return false;
    }
    unsigned esz = p->esz < 0 ? p->msz : p->esz;
    unsigned bytes = 1U << p->msz, count = a64_vector_length(a) >> esz;
    unsigned regs = p->nreg + 1, stride = regs * bytes;
    uint64_t offset = p->rm < 0 ? (uint64_t)p->imm * regs * count : reg(a, p->rm);
    uint64_t addr = reg_sp(a, p->rn) + (offset << p->msz);
    const uint64_t* predicate = preg(a, p->pg);

    a64_check_sp(cpu, p->rn);
    if (p->store) {
        for (unsigned i = 0; i < count; i++) {
            if (a64_predicate_active(predicate, i << esz)) {
                a64_check_vector_store(cpu, addr + i * stride, stride);
            }
        }
        for (unsigned i = 0; i < count; i++, addr += stride) {
            if (a64_predicate_active(predicate, i << esz)) {
                for (unsigned r = 0; r < regs; r++) {
                    a64_store_vector_element(cpu, vreg(a, (p->rd + r) % 32), i, esz, bytes, addr + r * bytes);
                }
            }
        }
    } else {
        SVEVector out[4] = {0};
        for (unsigned i = 0; i < count; i++, addr += stride) {
            if (a64_predicate_active(predicate, i << esz)) {
                for (unsigned r = 0; r < regs; r++) {
                    a64_load_vector_element(cpu, out[r], i, esz, bytes, false, addr + r * bytes);
                }
            }
        }
        for (unsigned r = 0; r < regs; r++) {
            z_write(a, (p->rd + r) % 32, out[r]);
        }
    }
    return true;
}

SVE_TRANS(CONTIG_COUNTER, sve2p1(ctx)) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    unsigned vl = a64_vector_length(a), bytes = 1U << p->esz;
    unsigned rd = p->rd * p->nreg, total = p->nreg * vl;
    unsigned reg_stride = 1;
    if (p->strided) {
        if (!(a->svcr & A64_SVCR_SM) || (p->nreg == 4 && (p->rd & 4))) {
            return false;
        }
        rd = p->rd & ~8U; /* The encoded bit is a non-temporal hint. */
        reg_stride = 16 / p->nreg;
    }
    A64PredicateCounter counter = a64_read_predicate_counter(a, p->pg + 8);
    unsigned stride = 1U << MAX(counter.esz, p->esz);
    unsigned start = counter.invert ? ROUND_UP(counter.bytes, stride) : 0;
    unsigned end = counter.invert ? total : MIN(counter.bytes, total);
    uint64_t offset = p->rm < 0 ? (uint64_t)p->imm * total : reg(a, p->rm) << p->esz;
    uint64_t addr = reg_sp(a, p->rn) + offset;

    if (start < end) {
        a64_check_sp(cpu, p->rn);
    }
    if (p->store) {
        for (unsigned i = start; i < end; i += stride) {
            a64_check_vector_store(cpu, addr + i, bytes);
        }
        for (unsigned i = start; i < end; i += stride) {
            unsigned regno = rd + (i / vl) * reg_stride;
            a64_store_vector_element(cpu, vreg(a, regno), (i % vl) >> p->esz, p->esz, bytes, addr + i);
        }
    } else {
        SVEVector out[4] = {0};
        for (unsigned i = start; i < end; i += stride) {
            a64_load_vector_element(cpu, out[i / vl], (i % vl) >> p->esz, p->esz, bytes, false, addr + i);
        }
        for (unsigned r = 0; r < p->nreg; r++) {
            z_write(a, rd + r * reg_stride, out[r]);
        }
    }
    return true;
}

static bool trans_SVE_LD1R(DisasContext* ctx, arg_SVE_LD1R* p) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    SVEMemoryType type = sve_load_type[p->type];
    unsigned bytes = 1U << type.msz, bits = element_bits(type.esz);
    SVEVector out = {0};

    if (count_predicate(a, p->pg, p->pg, type.esz)) {
        a64_check_sp(cpu, p->rn);
        uint64_t val = cpu_ld(cpu, reg_sp(a, p->rn) + p->imm * bytes, bytes);
        for (unsigned i = 0; i < a64_vector_length(a) >> type.esz; i++) {
            if (a64_predicate_active(preg(a, p->pg), i << type.esz)) {
                set_lane(out, i, bits, type.sign ? sext(val, bytes * 8) : val);
            }
        }
    }
    z_write(a, p->rd, out);
    return true;
}

SVE_TRANS(LD_BLOCK, !p->wide || sve_field(ctx, A64_ZFR_F64MM)) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    unsigned block = p->wide ? 32 : 16, bytes = 1U << p->esz;
    if ((p->wide && !a->sve_vl) || a64_vector_length(a) < block || p->rm == 31) {
        return false;
    }
    uint64_t offset = p->rm < 0 ? (uint64_t)p->imm * block : reg(a, p->rm) << p->esz;
    uint64_t addr = reg_sp(a, p->rn) + offset;
    SVEVector out = {0};
    a64_check_sp(cpu, p->rn);
    for (unsigned i = 0; i < block / bytes; i++) {
        if (a64_predicate_active(preg(a, p->pg), i << p->esz)) {
            a64_load_vector_element(cpu, out, i, p->esz, bytes, false, addr + i * bytes);
        }
    }
    for (unsigned i = block; i + block <= a64_vector_length(a); i += block) {
        memcpy(out + i / 8, out, block);
    }
    z_write(a, p->rd, out);
    return true;
}

static bool trans_SVE_PRF(DisasContext* ctx, arg_SVE_PRF* p) {
    return p->rm != 31 && (!p->indexed || cpu_env(ctx->cpu)->sve_vl);
}

bool a64_execute_sve(CPUState* cpu, uint32_t insn) {
    DisasContext ctx = {.cpu = cpu, .insn = insn};
    return a64_vector_length(cpu_env(cpu)) && decode_sve(&ctx, insn);
}
