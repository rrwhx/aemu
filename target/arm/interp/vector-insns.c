/* A64 Advanced SIMD instruction handlers. */
#include "qemu/osdep.h"
#include "qemu/isa-crypto.h"
#include "exec/packed-ops.h"
#include "fp.h"
#include "estimate.h"

/* AdvSIMD integer arithmetic. Preserve the sources until all lanes complete. */
typedef __int128 NeonWide;

static NeonWide wide(uint64_t value, unsigned bits, bool uns) {
    return uns ? (NeonWide)value : (NeonWide)sext(value, bits);
}

static bool rounding_multiply_accumulate(DisasContext* ctx, unsigned rd, unsigned rn,
                                         unsigned rm, unsigned esz, unsigned count,
                                         int index, bool subtract) {
    if (!dc_isar_feature(aa64_rdm, ctx) || (esz != 1 && esz != 2)) {
        return false;
    }
    if (fp_traps(ctx)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = 8U << esz;
    uint64_t result[2] = {0};

    for (unsigned i = 0; i < count; i++) {
        unsigned j = index < 0 ? i : (unsigned)index;
        int64_t n = sext(lane(vreg(a, rn), i, bits), bits);
        int64_t m = sext(lane(vreg(a, rm), j, bits), bits);
        int64_t acc = sext(lane(vreg(a, rd), i, bits), bits);
        set_lane(result, i, bits, aarch64_saturating_mul_high(a, n, m, acc, bits, true, subtract));
    }
    a64_write_v(a, rd, result[0], result[1]);
    return true;
}

#define RDM(name, sub)                                                                    \
    TRANS(name##_s, rounding_multiply_accumulate(ctx, p->rd, p->rn, p->rm,                \
                                                 p->esz, 1, -1, sub))                     \
    TRANS(name##_si, rounding_multiply_accumulate(ctx, p->rd, p->rn, p->rm,               \
                                                  p->esz, 1, p->idx, sub))                \
    TRANS(name##_v, rounding_multiply_accumulate(ctx, p->rd, p->rn, p->rm,                \
                                                 p->esz, (8 << p->q) >> p->esz, -1, sub)) \
    TRANS(name##_vi, rounding_multiply_accumulate(ctx, p->rd, p->rn, p->rm,               \
                                                  p->esz, (8 << p->q) >> p->esz, p->idx, sub))

RDM(SQRDMLAH, false)
RDM(SQRDMLSH, true)
#undef RDM

/* An indexed dot operand is local to each segment. MMLA uses the two
 * 8-byte rows of Zn and the two 8-byte columns of Zm in that segment. */
void aarch64_int_dot(uint64_t* dst, const uint64_t* n, const uint64_t* m,
                     unsigned bytes, unsigned bits, unsigned terms, int index,
                     bool unsigned_n, bool unsigned_m) {
    bool matrix = terms == 8;
    unsigned group_bits = matrix ? 64 : bits;

    for (unsigned byte = 0; byte < bytes; byte += 16) {
        unsigned words = MIN(bytes - byte, 16) / 8;
        unsigned offset = byte / 8;
        uint64_t out[2] = {0};
        for (unsigned i = 0; i < words * 64 / bits; i++) {
            unsigned ni = matrix ? i / 2 : i;
            unsigned mi = matrix ? i % 2 : index < 0 ? i
                                                     : (unsigned)index;
            uint64_t left = lane(n + offset, ni, group_bits);
            uint64_t right = lane(m + offset, mi, group_bits);
            uint64_t dot = aarch64_int_dot_product(left, right, terms, group_bits / terms,
                                                   unsigned_n, unsigned_m);
            set_lane(out, i, bits, lane(dst + offset, i, bits) + dot);
        }
        memcpy(dst + offset, out, words * sizeof(out[0]));
    }
}

static bool int_dot(DisasContext* ctx, bool enabled, unsigned rd, unsigned rn,
                    unsigned rm, unsigned count, int index, bool matrix,
                    bool unsigned_n, bool unsigned_m) {
    if (!enabled) {
        return false;
    }
    if (fp_traps(ctx)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    aarch64_int_dot(vreg_dest(a, rd), vreg(a, rn), vreg(a, rm), count * 4, 32,
                    matrix ? 8 : 4, index, unsigned_n, unsigned_m);
    if (count == 2) {
        vreg_dest(a, rd)[1] = 0;
    }
    a64_clear_v_upper(a, vreg_dest(a, rd));
    return true;
}

void aarch64_luti(uint64_t* dst, const uint64_t* table, const uint64_t* table_high,
                  const uint64_t* indices, unsigned bits, unsigned entry_bits, unsigned index_bits,
                  unsigned count, unsigned index) {
    unsigned entries = 128 / entry_bits;
    for (unsigned i = 0; i < count; i++) {
        unsigned entry = lane(indices, index * count + i, index_bits);
        uint64_t value = table_high && entry >= entries ? lane(table_high, entry - entries, entry_bits) : lane(table, entry, entry_bits);
        set_lane(dst, i, bits, value);
    }
}

static bool lut_indexed(DisasContext* ctx, arg_rrx_e* p, unsigned index_bits) {
    if (!dc_isar_feature(aa64_lut, ctx)) {
        return false;
    }
    if (!fp_traps(ctx)) {
        CPUArchState* a = cpu_env(ctx->cpu);
        unsigned bits = 8U << p->esz;
        uint64_t out[2] = {0};
        aarch64_luti(out, vreg(a, p->rn), vreg(a, (p->rn + 1) % 32), vreg(a, p->rm),
                     bits, bits, index_bits, 128 / bits, p->idx);
        a64_write_v(a, p->rd, out[0], out[1]);
    }
    return true;
}

TRANS(LUTI2_1b, lut_indexed(ctx, p, 2))
TRANS(LUTI2_1h, lut_indexed(ctx, p, 2))
TRANS(LUTI4_1b, lut_indexed(ctx, p, 4))
TRANS(LUTI4_2h, lut_indexed(ctx, p, 4))

#define DOT(name, feature, un, um)                                                           \
    TRANS(name##_v, int_dot(ctx, dc_isar_feature(aa64_##feature, ctx), p->rd, p->rn, p->rm,  \
                            2 << p->q, -1, false, un, um))                                   \
    TRANS(name##_vi, int_dot(ctx, dc_isar_feature(aa64_##feature, ctx), p->rd, p->rn, p->rm, \
                             2 << p->q, p->idx, false, un, um))
#define MMLA(name, un, um) \
    TRANS(name, int_dot(ctx, dc_isar_feature(aa64_i8mm, ctx), p->rd, p->rn, p->rm, 4, -1, true, un, um))

DOT(SDOT, dotprod, false, false)
DOT(UDOT, dotprod, true, true)
DOT(USDOT, i8mm, true, false)
TRANS(SUDOT_vi, int_dot(ctx, dc_isar_feature(aa64_i8mm, ctx), p->rd, p->rn, p->rm,
                        2 << p->q, p->idx, false, false, true))
MMLA(SMMLA, false, false)
MMLA(UMMLA, true, true)
MMLA(USMMLA, true, false)
#undef DOT
#undef MMLA

uint64_t aarch64_int_shift(CPUArchState* a, __int128 x, int64_t amt,
                           unsigned bits, bool uns, bool round, bool saturate) {
    if (amt < 0) {
        if (amt < -(int)bits) {
            return !round && x < 0 ? UINT64_MAX : 0;
        }
        NeonWide bias = round ? (NeonWide)1 << (-amt - 1) : 0;
        return (x + bias) >> -amt;
    }
    if (amt >= bits) {
        if (!saturate || x == 0) {
            return 0;
        }
        return aarch64_saturate(a, x < 0 ? -((NeonWide)1 << bits) : (NeonWide)1 << bits, bits, uns);
    }
    if (saturate) {
        return aarch64_saturate(a, x * ((NeonWide)1 << amt), bits, uns);
    }
    return (uint64_t)x << amt;
}

uint64_t aarch64_narrow_lane(uint64_t input, unsigned src_bits, unsigned dst_bits,
                             unsigned shift, bool round, A64NarrowMode mode) {
    bool signed_input = mode == A64_NARROW_SIGNED || mode == A64_NARROW_SIGNED_TO_UNSIGNED;
    __int128 value = signed_input ? (__int128)sext(input, src_bits) : input;
    if (round) {
        value += (__int128)1 << (shift - 1);
    }
    value >>= shift;
    return mode == A64_NARROW_WRAP ? (uint64_t)value : aarch64_saturate(NULL, value, dst_bits, mode != A64_NARROW_SIGNED);
}

static bool neon_int_three(CPUArchState* a, uint32_t i) {
    unsigned q = i >> 30 & 1, bits = 8U << (i >> 22 & 3);
    unsigned op = i >> 11 & 31, rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31;
    bool scalar = i & (1 << 28), u = i & (1 << 29);
    unsigned count = scalar ? 1 : (64U << q) / bits;
    uint64_t out[2] = {0, 0};
    if (bits == 64 && !q) {
        return false;
    }
    if (op >= 24 || op == 3) {
        return false; /* FP or logicals */
    }
    /* Scalar three-same permits saturating operations at all lane widths.
     * Scalar compares and non-saturating shifts use 64-bit lanes. */
    switch (op) {
    case 1:
    case 5:
    case 9:
    case 11:
        break;
    case 6:
    case 7:
    case 8:
    case 10:
    case 16:
    case 17:
        if (scalar && bits != 64) {
            return false;
        }
        break;
    case 22:
        if (bits != 16 && bits != 32) {
            return false;
        }
        break;
    case 23:
        if (u || scalar) {
            return false;
        }
        break;
    default:
        if (bits == 64 || scalar) {
            return false;
        }
        break;
    }
    if (op == 16 || op == 17) {
        PackedOp operation = op == 16 ? (u ? PACKED_SUB : PACKED_ADD)
                                      : (u ? PACKED_EQ : PACKED_TEST);
        packed_128(out, vreg(a, rn), vreg(a, rm), bits, operation);
        a64_write_v(a, rd, out[0], q && !scalar ? out[1] : 0);
        return true;
    }
    for (unsigned n = 0; n < count; n++) {
        uint64_t x = lane(vreg(a, rn), n, bits), y = lane(vreg(a, rm), n, bits);
        uint64_t d = lane(vreg(a, rd), n, bits), result;
        NeonWide left = wide(x, bits, u), right = wide(y, bits, u);
        switch (op) {
        case 0:
            result = (left + right) >> 1;
            break; /* HADD */
        case 1:
            result = aarch64_saturate(a, left + right, bits, u);
            break;
        case 2:
            result = (left + right + 1) >> 1;
            break;
        case 4:
            result = (left - right) >> 1;
            break;
        case 5:
            result = aarch64_saturate(a, left - right, bits, u);
            break;
        case 6:
            result = -(uint64_t)(left > right);
            break;
        case 7:
            result = -(uint64_t)(left >= right);
            break;
        case 8:
        case 9:
        case 10:
        case 11:
            result = aarch64_int_shift(a, left, (int8_t)y, bits, u, op & 2, op & 1);
            break;
        case 12:
            result = left > right ? x : y;
            break;
        case 13:
            result = left < right ? x : y;
            break;
        case 14:
        case 15:
            result = (left > right ? left - right : right - left) + (op == 15 ? d : 0);
            break;
        case 18:
            result = u ? d - x * y : d + x * y;
            break;
        case 19:
            if (u && bits != 8) {
                return false;
            }
            result = u ? (uint64_t)isa_clmul64(x, y) : x * y;
            break;
        case 20:
        case 21:
        case 23: {
            unsigned src = n < count / 2 ? rn : rm;
            unsigned idx = n * 2 % count;
            left = wide(lane(vreg(a, src), idx, bits), bits, u);
            right = wide(lane(vreg(a, src), idx + 1, bits), bits, u);
            if (op == 23) {
                result = left + right;
            } else if (op == 20) {
                result = left > right ? left : right;
            } else {
                result = left < right ? left : right;
            }
            break;
        }
        case 22: { /* SQDMULH, SQRDMULH */
            NeonWide product = (NeonWide)sext(x, bits) * sext(y, bits) * 2;
            if (u) {
                product += (NeonWide)1 << (bits - 1);
            }
            result = aarch64_saturate(a, product >> bits, bits, false);
            break;
        }
        default:
            return false;
        }
        set_lane(out, n, bits, result);
    }
    a64_write_v(a, rd, out[0], out[1]);
    return true;
}

static bool neon_int_long(CPUArchState* a, uint32_t i) {
    unsigned q = i >> 30 & 1, bits = 8U << (i >> 22 & 3), width = bits * 2;
    unsigned op = i >> 12 & 15, rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31;
    bool scalar = i & (1 << 28), u = i & (1 << 29);
    bool narrow = op == 4 || op == 6, doubling = op == 9 || op == 11 || op == 13;
    unsigned count = scalar ? 1 : 64 / bits;
    uint64_t out[2] = {0, 0};
    if (bits == 64 || (scalar && !doubling) || (doubling && (u || bits == 8))) {
        return false;
    }
    if (narrow && q) {
        out[0] = vreg(a, rd)[0];
    }
    for (unsigned n = 0; n < count; n++) {
        unsigned idx = n + ((!scalar && q) ? count : 0);
        NeonWide x = wide(lane(vreg(a, rn), idx, bits), bits, u);
        NeonWide y = wide(lane(vreg(a, rm), idx, bits), bits, u);
        NeonWide d = wide(lane(vreg(a, rd), n, width), width, u);
        NeonWide r;
        switch (op) {
        case 0:
            r = x + y;
            break;
        case 1:
            r = wide(lane(vreg(a, rn), n, width), width, u) + y;
            break;
        case 2:
            r = x - y;
            break;
        case 3:
            r = wide(lane(vreg(a, rn), n, width), width, u) - y;
            break;
        case 4:
        case 6:
            x = lane(vreg(a, rn), n, width);
            y = lane(vreg(a, rm), n, width);
            r = (op == 4 ? x + y : x - y) + (u ? (NeonWide)1 << (bits - 1) : 0);
            set_lane(out, idx, bits, r >> bits);
            continue;
        case 5:
        case 7:
            r = (x >= y ? x - y : y - x) + (op == 5 ? d : 0);
            break;
        case 8:
            r = d + x * y;
            break;
        case 10:
            r = d - x * y;
            break;
        case 12:
            r = x * y;
            break;
        case 9:
        case 11:
        case 13:
            r = sext(aarch64_saturate(a, x * y * 2, width, false), width);
            if (op != 13) {
                r = aarch64_saturate(a, op == 9 ? d + r : d - r, width, false);
            }
            break;
        case 14:
            if (bits != 8 || u) {
                return false;
            }
            r = isa_clmul64((uint8_t)x, (uint8_t)y);
            break;
        default:
            return false;
        }
        set_lane(out, n, width, r);
    }
    a64_write_v(a, rd, out[0], out[1]);
    return true;
}

static bool neon_shift_immediate(CPUArchState* a, uint32_t i) {
    unsigned q = i >> 30 & 1, imm = i >> 16 & 127, op = i >> 11 & 31;
    bool scalar = i & (1 << 28), u = i & (1 << 29);
    unsigned rd = i & 31, rn = i >> 5 & 31;
    if (imm < 8) {
        return false;
    }
    unsigned bits = 1U << (31 - __builtin_clz(imm));
    unsigned lshift = imm - bits, rshift = bits - lshift;
    unsigned count = scalar ? 1 : (64U << q) / bits;
    bool narrow = op >= 16 && op <= 19, extend = op == 20;
    uint64_t out[2] = {0, 0};
    if (narrow || extend) {
        if (bits == 64 || (scalar && (extend || (op <= 17 && !u)))) {
            return false;
        }
        count = scalar ? 1 : 64 / bits;
        if (q && !scalar && narrow) {
            out[0] = vreg(a, rd)[0];
        }
    } else if ((bits == 64 && !q) || (scalar && bits < 64 && op != 12 && op != 14)) {
        return false;
    }
    for (unsigned n = 0; n < count; n++) {
        unsigned idx = n + (extend && q ? count : 0);
        uint64_t x = lane(vreg(a, rn), idx, narrow ? 2 * bits : bits);
        uint64_t d = lane(vreg(a, rd), n, bits), result;
        NeonWide sx = wide(x, bits, u);
        switch (op) {
        case 0:
        case 2:
        case 4:
        case 6:
            result = aarch64_int_shift(a, sx, -(int)rshift, bits, u, op & 4, false);
            if (op & 2) {
                result += d;
            }
            break;
        case 8: /* SRI */
            if (!u) {
                return false;
            }
            result = d;
            if (rshift < bits) {
                result = (d & ~ones(bits - rshift)) | (x >> rshift);
            }
            break;
        case 10:
            result = (x << lshift) | (u ? d & ones(lshift) : 0);
            break;
        case 12: /* SQSHLU */
            if (!u) {
                return false;
            }
            result = aarch64_saturate(a, (NeonWide)sext(x, bits) * ((NeonWide)1 << lshift), bits, true);
            break;
        case 14:
            result = aarch64_int_shift(a, sx, lshift, bits, u, false, true);
            break;
        case 16:
        case 17:
        case 18:
        case 19: {
            bool signed_input = !(u && op >= 18);
            NeonWide value = wide(x, 2 * bits, !signed_input);
            if (op & 1) {
                value += (NeonWide)1 << (rshift - 1);
            }
            value >>= rshift;
            result = (u || op >= 18) ? aarch64_saturate(a, value, bits, u) : (uint64_t)value;
            set_lane(out, n + ((!scalar && q) ? count : 0), bits, result);
            continue;
        }
        case 20:
            set_lane(out, n, bits * 2, (uint64_t)sx << lshift);
            continue;
        default:
            return false;
        }
        set_lane(out, n, bits, result);
    }
    a64_write_v(a, rd, out[0], out[1]);
    return true;
}

static bool neon_permute(CPUArchState* a, uint32_t i) {
    unsigned bits = 8U << (i >> 22 & 3), len = 64U << (i >> 30 & 1);
    unsigned rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31;
    unsigned op = i >> 12 & 7, count = len / bits;
    uint64_t out[2] = {0, 0};
    if (count < 2 || !(op & 3)) {
        return false;
    }
    unsigned half = op >> 2;
    for (unsigned n = 0; n < count; n++) {
        unsigned r = n & 1 ? rm : rn, idx;
        switch (op & 3) {
        case 1: /* UZP */
            r = n < count / 2 ? rn : rm;
            idx = 2 * n % count + half;
            break;
        case 2:
            idx = (n & ~1U) + half;
            break; /* TRN */
        default:
            idx = n / 2 + half * count / 2;
            break; /* ZIP */
        }
        set_lane(out, n, bits, lane(vreg(a, r), idx, bits));
    }
    a64_write_v(a, rd, out[0], out[1]);
    return true;
}

static bool neon_table(CPUArchState* a, uint32_t i) {
    unsigned count = 8U << (i >> 30 & 1), tables = 1 + (i >> 13 & 3);
    unsigned rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31;
    uint64_t out[2] = {0, 0};
    for (unsigned n = 0; n < count; n++) {
        unsigned idx = lane(vreg(a, rm), n, 8);
        if (idx < 16 * tables) {
            set_lane(out, n, 8, lane(vreg(a, (rn + idx / 16) % 32), idx % 16, 8));
        } else if (i & (1 << 12)) {
            set_lane(out, n, 8, lane(vreg(a, rd), n, 8));
        }
    }
    a64_write_v(a, rd, out[0], out[1]);
    return true;
}

static bool neon_int_misc(CPUArchState* a, uint32_t i) {
    unsigned bits = 8U << (i >> 22 & 3), q = i >> 30 & 1;
    unsigned rd = i & 31, rn = i >> 5 & 31, op = i >> 12 & 31;
    bool scalar = i & (1 << 28), u = i & (1 << 29);
    unsigned count = scalar ? 1 : (64U << q) / bits;
    uint64_t out[2] = {0, 0};
    if (!q && bits == 64) {
        return false;
    }
    if (scalar && op != 3 && op != 7 && op != 18 && op != 20 &&
        !(op >= 8 && op <= 11 && bits == 64)) {
        return false;
    }
    if (op == 10) { /* CMLT against zero */
        if (u) {
            return false;
        }
        packed_128(out, vreg(a, rn), NULL, bits, PACKED_NEGATIVE);
        a64_write_v(a, rd, out[0], q && !scalar ? out[1] : 0);
        return true;
    }
    if (op == 18 || op == 19 || op == 20) {
        if (bits == 64 || (op == 18 && scalar && !u) || (op == 19 && !u)) {
            return false;
        }
        count = scalar ? 1 : 64 / bits;
        if (q && !scalar && op != 19) {
            out[0] = vreg(a, rd)[0];
        }
    } else if (op == 2 || op == 6) {
        if (bits == 64) {
            return false;
        }
        count /= 2;
    } else if (op == 5) {
        if (!(bits == 8 || (bits == 16 && u))) {
            return false;
        }
        bits = 8;
        count = (64U << q) / 8;
    }
    for (unsigned n = 0; n < count; n++) {
        uint64_t x = lane(vreg(a, rn), n, bits), d = lane(vreg(a, rd), n, bits);
        NeonWide sx = sext(x, bits);
        uint64_t result;
        switch (op) {
        case 0:
        case 1: { /* REV64, REV32, REV16 */
            unsigned group = op ? 16 : u ? 32
                                         : 64;
            if (bits >= group || (op && u)) {
                return false;
            }
            result = lane(vreg(a, rn), n ^ (group / bits - 1), bits);
            break;
        }
        case 2:
        case 6: { /* ADDL(P), ADALP */
            NeonWide sum = wide(lane(vreg(a, rn), 2 * n, bits), bits, u) +
                           wide(lane(vreg(a, rn), 2 * n + 1, bits), bits, u);
            if (op == 6) {
                sum += lane(vreg(a, rd), n, 2 * bits);
            }
            set_lane(out, n, 2 * bits, sum);
            continue;
        }
        case 3: /* SUQADD, USQADD */
            result = aarch64_saturate(a, wide(d, bits, u) + wide(x, bits, !u), bits, u);
            break;
        case 4: /* CLS, CLZ */
            if (bits == 64) {
                return false;
            }
            if (!u && sx < 0) {
                x ^= ones(bits);
            }
            result = x ? (unsigned)__builtin_clzll(x) - (64 - bits) : bits;
            result -= !u;
            break;
        case 5:
            if (!u) {
                result = __builtin_popcount(x);
            } else if (!(i & (1 << 22))) {
                result = ~x;
            } else {
                x = ((x >> 1) & 0x55) | ((x & 0x55) << 1);
                x = ((x >> 2) & 0x33) | ((x & 0x33) << 2);
                result = (x >> 4) | (x << 4);
            }
            break;
        case 7:
            result = aarch64_saturate(a, u || sx < 0 ? -sx : sx, bits, false);
            break;
        case 8:
            result = -(uint64_t)(u ? sx >= 0 : sx > 0);
            break;
        case 9:
            result = -(uint64_t)(u ? sx <= 0 : sx == 0);
            break;
        case 11:
            result = u || sx < 0 ? -sx : sx;
            break;
        case 18:
        case 20: {
            uint64_t source = lane(vreg(a, rn), n, bits * 2);
            NeonWide val = wide(source, bits * 2, op == 20 && u);
            result = op == 18 && !u ? source : aarch64_saturate(a, val, bits, u);
            set_lane(out, n + ((!scalar && q) ? count : 0), bits, result);
            continue;
        }
        case 19:
            x = lane(vreg(a, rn), n + (q ? count : 0), bits);
            set_lane(out, n, bits * 2, x << bits);
            continue;
        default:
            return false;
        }
        set_lane(out, n, bits, result);
    }
    a64_write_v(a, rd, out[0], out[1]);
    return true;
}

static bool neon_int_reduce(CPUArchState* a, uint32_t i) {
    unsigned bits = 8U << (i >> 22 & 3), q = i >> 30 & 1;
    unsigned rd = i & 31, rn = i >> 5 & 31, op = i >> 12 & 31;
    bool u = i & (1 << 29);
    if (bits == 64 || (bits == 32 && !q)) {
        return false;
    }
    unsigned count = (64U << q) / bits;
    NeonWide r = wide(lane(vreg(a, rn), 0, bits), bits, u);
    for (unsigned n = 1; n < count; n++) {
        NeonWide x = wide(lane(vreg(a, rn), n, bits), bits, u);
        switch (op) {
        case 3:
            r += x;
            break;
        case 10:
            if (x > r) {
                r = x;
            }
            break;
        case 26:
            if (x < r) {
                r = x;
            }
            break;
        case 27:
            if (u) {
                return false;
            }
            r += x;
            break;
        default:
            return false;
        }
    }
    a64_write_v(a, rd, (uint64_t)r & ones(op == 3 ? 2 * bits : bits), 0);
    return true;
}

/* Armv8-A FP/AdvSIMD lane operations. */
static bool neon_fp_three(CPUArchState* a, uint32_t i) {
    unsigned q = i >> 30 & 1, op = i >> 11 & 31, rd = i & 31;
    unsigned rn = i >> 5 & 31, rm = i >> 16 & 31;
    bool half = !(i & (1 << 21)), dbl = !half && (i & (1 << 22));
    bool alt = i & (1 << 23), u = i & (1 << 29);
    bool scalar = i & (1 << 28);
    /* Half-precision shares the operation order in the low three bits. */
    if (half) {
        op += 24;
    }
    bool pair = u && (op == 24 || op == 30 || (op == 26 && !alt));
    unsigned bits = half ? 16 : dbl ? 64
                                    : 32,
             count = scalar ? 1 : (64U << q) / bits;
    uint64_t sign = UINT64_C(1) << (bits - 1), out[2] = {0, 0};
    if ((!scalar && dbl && !q) || (scalar && (pair || op == 25))) {
        return false;
    }
    float_status s = aarch64_fp_lane_status(a, bits);
    for (unsigned n = 0; n < count; n++) {
        uint64_t x = lane(vreg(a, rn), n, bits), y = lane(vreg(a, rm), n, bits);
        uint64_t value;
        if (pair) {
            unsigned regnum = n < count / 2 ? rn : rm;
            unsigned idx = 2 * n % count;
            x = lane(vreg(a, regnum), idx, bits);
            y = lane(vreg(a, regnum), idx + 1, bits);
        }
        switch (op) {
        case 24: /* FMAXNM, FMINNM and pairwise */
            if (scalar) {
                return false;
            }
            aarch64_fp_binary(bits, alt ? 7 : 6, x, y, &s, &value);
            break;
        case 25: /* FMLA/FMLS */
            if (u) {
                return false;
            }
            value = FP_LANE(bits, muladd, alt ? x ^ sign : x, y, lane(vreg(a, rd), n, bits), 0, &s);
            break;
        case 26: /* FADD/FSUB, FADDP, FABD */
            if (scalar && !(u && alt)) {
                return false;
            }
            aarch64_fp_binary(bits, alt ? 3 : 2, x, y, &s, &value);
            if (alt && u) {
                value &= ~sign;
            }
            break;
        case 27: /* FMUL, FMULX */
            if (alt || (u && scalar)) {
                return false;
            }
            value = u ? FP_LANE(bits, mul, x, y, &s) : aarch64_fp_mul_extended(bits, x, y, &s);
            break;
        case 28:
        case 29: {
            if ((!u && alt) || (op == 29 && !u)) {
                return false;
            }
            if (op == 29) {
                x &= ~sign;
                y &= ~sign;
            }
            bool cmp = u ? (alt ? FP_LANE(bits, lt, y, x, &s) : FP_LANE(bits, le, y, x, &s))
                         : FP_LANE(bits, eq_quiet, x, y, &s);
            value = -(uint64_t)cmp;
            break;
        }
        case 30:
            if (scalar) {
                return false;
            }
            aarch64_fp_binary(bits, alt ? 5 : 4, x, y, &s, &value);
            break;
        case 31:
            if (u && (alt || scalar)) {
                return false;
            }
            value = u ? FP_LANE(bits, div, x, y, &s) : aarch64_fp_reciprocal_step(bits, alt, x, y, &s);
            break;
        default:
            return false;
        }
        set_lane(out, n, bits, value);
    }
    a64_write_v(a, rd, out[0], out[1]);
    aarch64_fp_accumulate_lanes(a, &s, bits);
    return true;
}

static uint64_t fp_reduce_tree(const uint64_t src[2], unsigned first, unsigned count,
                               unsigned bits, unsigned op, float_status* s) {
    if (count == 1) {
        return lane(src, first, bits);
    }
    unsigned half = count / 2;
    uint64_t low = fp_reduce_tree(src, first, half, bits, op, s);
    uint64_t high = fp_reduce_tree(src, first + half, half, bits, op, s);
    uint64_t result;

    aarch64_fp_binary(bits, op, low, high, s, &result);
    return result;
}

static bool neon_fp_reduce(CPUArchState* a, uint32_t i) {
    bool scalar = i & (1 << 28), alt = i & (1 << 23), q = i & (1 << 30);
    bool half = !(i & (1 << 29)), dbl = !half && (i & (1 << 22));
    unsigned bits = half ? 16 : dbl ? 64
                                    : 32;
    unsigned op = i >> 12 & 31, bin;
    unsigned rd = i & 31, rn = i >> 5 & 31;

    if (!scalar && ((!half && !q) || dbl)) {
        return false;
    }
    switch (op) {
    case 12:
        bin = alt ? 7 : 6;
        break;
    case 15:
        bin = alt ? 5 : 4;
        break;
    case 13:
        if (!scalar || alt) {
            return false;
        }
        bin = 2;
        break;
    default:
        return false;
    }
    unsigned count = scalar ? 2 : (q ? 128 : 64) / bits;
    float_status s = aarch64_fp_lane_status(a, bits);

    a64_write_v(a, rd, fp_reduce_tree(vreg(a, rn), 0, count, bits, bin, &s), 0);
    aarch64_fp_accumulate_lanes(a, &s, bits);
    return true;
}

static bool neon_fp_misc(CPUArchState* a, uint32_t i) {
    bool scalar = i & (1 << 28), alt = i & (1 << 23);
    bool half = (i >> 19 & 3) == 3, dbl = !half && (i & (1 << 22));
    bool u = i & (1 << 29), q = i & (1 << 30), fixed = i >> 24 & 1;
    unsigned rd = i & 31, rn = i >> 5 & 31, op = i >> 12 & 31;
    unsigned bits = half ? 16 : dbl ? 64
                                    : 32,
             scale = 0;
    if (fixed) {
        unsigned imm = i >> 16 & 127;
        if (imm < 16) {
            return false;
        }
        bits = imm < 32 ? 16 : imm < 64 ? 32
                                        : 64;
        dbl = bits == 64;
        scale = 2 * bits - imm;
        op = (i >> 11 & 31) == 28 ? 29 : 27;
        alt = op == 27;
    }
    if (!scalar && !q && dbl) {
        return false;
    }
    unsigned count = scalar ? 1 : (64U << q) / bits;
    uint64_t out[2] = {0, 0}, sign = UINT64_C(1) << (bits - 1);
    float_status s = aarch64_fp_lane_status(a, bits);
    for (unsigned n = 0; n < count; n++) {
        uint64_t x = lane(vreg(a, rn), n, bits), result;
        switch (op) {
        case 12:
        case 13:
        case 14: /* FP comparisons with zero */
            if (!alt || (op == 14 && u)) {
                return false;
            }
            if (op == 12) {
                result = u ? FP_LANE(bits, le, 0, x, &s) : FP_LANE(bits, lt, 0, x, &s);
            } else if (op == 13) {
                result = u ? FP_LANE(bits, le, x, 0, &s) : FP_LANE(bits, eq_quiet, x, 0, &s);
            } else {
                result = FP_LANE(bits, lt, x, 0, &s);
            }
            result = -result;
            break;
        case 15:
            if (!alt || scalar) {
                return false;
            }
            result = u ? x ^ sign : x & ~sign;
            break;
        case 24:
        case 25: {
            if (scalar || (op == 24 && u && alt)) {
                return false;
            }
            FloatRoundMode mode = s.float_rounding_mode;
            if (!u) {
                s.float_rounding_mode = aarch64_fp_rounding_mode((op - 24) * 2 + alt);
            } else if (op == 24) {
                s.float_rounding_mode = float_round_ties_away;
            }
            result = aarch64_fp_round_integral(bits, x, op == 25 && u && !alt, &s);
            s.float_rounding_mode = mode;
            break;
        }
        case 26:
        case 27:
        case 28:
            if (op == 28 && alt) {
                if (scalar || dbl) {
                    return false;
                }
                result = u ? aarch64_rsqrte_u32(x) : aarch64_recpe_u32(x);
            } else {
                FloatRoundMode rm = op == 28 ? float_round_ties_away
                                             : aarch64_fp_rounding_mode(2 * (op - 26) + alt);
                result = aarch64_fp_to_int(bits, x, u, bits, rm, scale, &s);
            }
            break;
        case 29:
            if (!alt && u) {
                result = aarch64_int_to_fp(bits, x, true, -(int)scale, &s);
            } else if (!alt) {
                result = aarch64_int_to_fp(bits, sext(x, bits), false, -(int)scale, &s);
            } else if (u) {
                result = bits == 16 ? aarch64_rsqrte_f16(x, &s) : dbl ? aarch64_rsqrte_f64(x, &s)
                                                                      : aarch64_rsqrte_f32(x, &s);
            } else {
                result = bits == 16 ? aarch64_recpe_f16(x, &s) : dbl ? aarch64_recpe_f64(x, &s)
                                                                     : aarch64_recpe_f32(x, &s);
            }
            break;
        case 31:
            if (!alt) {
                return false;
            }
            if (!scalar && u) {
                result = FP_LANE(bits, sqrt, x, &s);
            } else if (scalar && !u) { /* FRECPX */
                result = aarch64_fp_reciprocal_exponent(bits, x, &s);
            } else {
                return false;
            }
            break;
        default:
            return false;
        }
        set_lane(out, n, bits, result);
    }
    a64_write_v(a, rd, out[0], out[1]);
    aarch64_fp_accumulate_lanes(a, &s, bits);
    return true;
}

static bool neon_precision(CPUArchState* a, uint32_t i) {
    unsigned q = i >> 30 & 1, bits = 16U << (i >> 22 & 1);
    bool scalar = i & (1 << 28), odd = i & (1 << 29), widen = i & (1 << 12);
    unsigned rd = i & 31, rn = i >> 5 & 31, count = scalar ? 1 : 64 / bits;
    bool ieee = !(a->fpcr & (1U << 26));
    uint64_t out[2] = {0, 0};
    float_status s = aarch64_fp_status(a);
    if ((i & (1 << 23)) || (odd && (widen || bits != 32)) || (scalar && !odd)) {
        return false;
    }
    if (odd) {
        s.float_rounding_mode = float_round_to_odd;
    }
    if (!widen && !scalar && q) {
        out[0] = vreg(a, rd)[0];
    }
    for (unsigned n = 0; n < count; n++) {
        unsigned idx = n + ((!scalar && q) ? count : 0);
        if (widen) {
            uint64_t x = lane(vreg(a, rn), idx, bits);
            uint64_t result = aarch64_fp_convert_precision(bits, 2 * bits, x, ieee, &s);
            set_lane(out, n, 2 * bits, result);
        } else {
            uint64_t x = lane(vreg(a, rn), n, bits * 2);
            uint64_t result = aarch64_fp_convert_precision(2 * bits, bits, x, ieee, &s);
            set_lane(out, idx, bits, result);
        }
    }
    aarch64_fp_accumulate(a, &s);
    a64_write_v(a, rd, out[0], out[1]);
    return true;
}

static bool neon_indexed(CPUArchState* a, uint32_t i) {
    unsigned size = i >> 22 & 3, op = i >> 12 & 15;
    bool fp = op == 1 || op == 5 || op == 9;
    unsigned bits = fp && !size ? 16 : 8U << size;
    unsigned rn = i >> 5 & 31, rd = i & 31, rm = i >> 16 & 31;
    bool q = i & (1U << 30), scalar = i & (1 << 28), u = i & (1 << 29);
    unsigned index = i >> 11 & 1, count = scalar ? 1 : (64U << q) / bits;
    bool widen = (op & 3) == 2 || (op & 3) == 3;
    if (bits == 8 || op >= 14) {
        return false;
    }
    if (bits < 64) {
        index = 2 * index + (i >> 21 & 1);
        if (bits == 16) {
            index = 2 * index + (rm >> 4);
            rm &= 15;
        }
    } else if ((i & (1 << 21)) || (!scalar && !q)) {
        return false;
    }
    if (widen) {
        if (bits == 64) {
            return false;
        }
        count = scalar ? 1 : 64 / bits;
    }
    uint64_t y = lane(vreg(a, rm), index, bits), out[2] = {0, 0};
    float_status s = aarch64_fp_lane_status(a, fp ? bits : 32);
    for (unsigned n = 0; n < count; n++) {
        unsigned idx = n + (widen && q && !scalar ? count : 0);
        uint64_t x = lane(vreg(a, rn), idx, bits);
        uint64_t d = lane(vreg(a, rd), n, widen ? bits * 2 : bits);
        uint64_t result;
        if (fp) {
            if (u && op != 9) {
                return false;
            }
            if (op == 9) {
                result = u ? aarch64_fp_mul_extended(bits, x, y, &s) : FP_LANE(bits, mul, x, y, &s);
            } else {
                x ^= op == 5 ? UINT64_C(1) << (bits - 1) : 0;
                result = FP_LANE(bits, muladd, x, y, d, 0, &s);
            }
        } else if (bits == 64) {
            return false;
        } else if (op == 0 || op == 4 || op == 8) {
            if (scalar || (op == 8) == u) {
                return false;
            }
            result = op == 8 ? x * y : op == 4 ? d - x * y
                                               : d + x * y;
        } else if (op == 12 || op == 13) {
            if (u) {
                return false;
            }
            NeonWide product = (NeonWide)sext(x, bits) * sext(y, bits) * 2;
            if (op == 13) {
                product += (NeonWide)1 << (bits - 1);
            }
            result = aarch64_saturate(a, product >> bits, bits, false);
        } else {
            NeonWide product = wide(x, bits, u) * wide(y, bits, u);
            NeonWide acc = wide(d, 2 * bits, u);
            if (op & 1) {
                if (u) {
                    return false;
                }
                product = sext(aarch64_saturate(a, product * 2, 2 * bits, false), 2 * bits);
            } else if (scalar) {
                return false;
            }
            if (op < 8) {
                product = op < 4 ? acc + product : acc - product;
            }
            result = op & 1 ? aarch64_saturate(a, product, 2 * bits, false) : (uint64_t)product;
        }
        set_lane(out, n, widen ? 2 * bits : bits, result);
    }
    aarch64_fp_accumulate_lanes(a, &s, fp ? bits : 32);
    a64_write_v(a, rd, out[0], out[1]);
    return true;
}

static bool simd_logic(CPUArchState* a, uint32_t i) {
    unsigned rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31;
    unsigned q = i >> 30 & 1;
    uint64_t out[2] = {0, 0};
    unsigned op = (i >> 22 & 3) | ((i >> 29 & 1) << 2);
    for (unsigned n = 0; n <= q; n++) {
        uint64_t x = vreg(a, rn)[n], y = vreg(a, rm)[n], d = vreg(a, rd)[n];
        switch (op) {
        case 0:
            out[n] = x & y;
            break;
        case 1:
            out[n] = x & ~y;
            break;
        case 2:
            out[n] = x | y;
            break;
        case 3:
            out[n] = x | ~y;
            break;
        case 4:
            out[n] = x ^ y;
            break;
        case 5:
            out[n] = (x & d) | (y & ~d);
            break;
        case 6:
            out[n] = (x & y) | (d & ~y);
            break;
        case 7:
            out[n] = (x & ~y) | (d & y);
            break;
        }
    }
    a64_write_v(a, rd, out[0], out[1]);
    return true;
}

static bool simd_addp(CPUArchState* a, uint32_t i) {
    unsigned rn = i >> 5 & 31, rd = i & 31;
    a64_write_v(a, rd, vreg(a, rn)[0] + vreg(a, rn)[1], 0);
    return true;
}

static bool simd_modified_imm(CPUArchState* a, uint32_t i) {
    unsigned q = i >> 30 & 1, len = 64U << q, bits;
    unsigned rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31;
    uint64_t out[2] = {0, 0};
    unsigned mode = i >> 12 & 15, op = i >> 29 & 1;
    uint64_t imm = ((rm & 7) << 5) | rn;
    bool merge = false;
    if (mode < 12) {
        merge = mode & 1;
        bits = mode < 8 ? 32 : 16;
        imm <<= ((mode & (mode < 8 ? 6 : 2)) / 2) * 8;
    } else if (mode < 14) {
        bits = 32;
        unsigned shift = mode == 12 ? 8 : 16;
        imm = (imm << shift) | ones(shift);
    } else if (mode == 14 && op) {
        bits = 64;
        uint64_t bitmap = imm;
        imm = 0;
        for (unsigned n = 0; n < 8; n++) {
            if (bitmap & (1U << n)) {
                imm |= 255ULL << (n * 8);
            }
        }
    } else if (mode == 15) {
        if (op && !q) {
            return false;
        }
        bits = i & (1 << 11) ? 16 : op ? 64
                                       : 32;
        imm = aarch64_fp_imm(imm, bits);
    } else {
        bits = 8;
    }
    for (unsigned n = 0; n < len / bits; n++) {
        uint64_t value = op && mode < 14 ? ~imm : imm;
        if (merge) {
            uint64_t prior = lane(vreg(a, rd), n, bits);
            value = op ? prior & value : prior | value;
        }
        out[n * bits / 64] |= (value & ones(bits)) << (n * bits % 64);
    }
    a64_write_v(a, rd, out[0], out[1]);
    return true;
}

static bool simd_copy(CPUArchState* a, uint32_t i) {
    unsigned q = i >> 30 & 1, len = 64U << q;
    unsigned rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31;
    uint64_t out[2] = {0, 0};
    if (!(rm & 15)) {
        return false;
    }
    unsigned esz = __builtin_ctz(rm);
    unsigned index = rm >> (esz + 1), op = i >> 11 & 15;
    unsigned bits = 8U << esz;
    uint64_t element = lane(vreg(a, rn), index, bits);
    if ((i & (1U << 28)) != 0) { /* scalar DUP */
        a64_write_v(a, rd, element, 0);
    } else if (i & (1U << 29)) { /* INS (element) */
        /* imm4 selects the source lane; bits below the element scale
         * do not contribute to the index (including noncanonical aliases). */
        if (!q) {
            return false;
        }
        set_lane(vreg_dest(a, rd), index, bits, lane(vreg(a, rn), op >> esz, bits));
        a64_clear_v_upper(a, vreg_dest(a, rd));
    } else {
        switch (op) {
        case 0:
        case 1: /* DUP */
            if (!q && bits == 64) {
                return false;
            }
            if (op == 1) {
                element = reg(a, rn);
            }
            for (unsigned n = 0; n < len / bits; n++) {
                set_lane(out, n, bits, element);
            }
            a64_write_v(a, rd, out[0], out[1]);
            break;
        case 3: /* INS (general) */
            if (!q) {
                return false;
            }
            set_lane(vreg_dest(a, rd), index, bits, reg(a, rn));
            a64_clear_v_upper(a, vreg_dest(a, rd));
            break;
        case 5: /* SMOV */
            if (bits >= (q ? 64U : 32U)) {
                return false;
            }
            putreg(a, rd, sext(element, bits), q ? 64 : 32);
            break;
        case 7: /* UMOV */
            if (q != (bits == 64)) {
                return false;
            }
            putreg(a, rd, element, q ? 64 : 32);
            break;
        default:
            return false;
        }
    }
    return true;
}

static bool simd_ext(CPUArchState* a, uint32_t i) {
    unsigned len = 64U << (i >> 30 & 1);
    unsigned rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31;
    uint64_t out[2] = {0, 0};
    unsigned count = len / 8, first = i >> 11 & 15;
    if (first >= count) {
        return false;
    }
    for (unsigned n = 0; n < count; n++) {
        unsigned idx = first + n;
        unsigned r = idx < count ? rn : rm;
        uint64_t value = lane(vreg(a, r), idx % count, 8);
        out[n / 8] |= value << ((n % 8) * 8);
    }
    a64_write_v(a, rd, out[0], out[1]);
    return true;
}

static bool scalar_long_or_indexed(CPUArchState* a, uint32_t i) {
    return i & (1U << 24) ? neon_indexed(a, i) : neon_int_long(a, i);
}

FP(DUP_element_s, simd_copy)
FP(DUP_element_v, simd_copy)
FP(DUP_general, simd_copy)
FP(INS_general, simd_copy)
FP(SMOV, simd_copy)
FP(UMOV, simd_copy)
FP(INS_element, simd_copy)

FP_HSD(FMULX_s, neon_fp_three)
FP_HSD(FCMEQ_s, neon_fp_three)
FP_HSD(FCMGE_s, neon_fp_three)
FP_HSD(FCMGT_s, neon_fp_three)
FP_HSD(FACGE_s, neon_fp_three)
FP_HSD(FACGT_s, neon_fp_three)
FP_HSD(FABD_s, neon_fp_three)
FP_HSD(FRECPS_s, neon_fp_three)
FP_HSD(FRSQRTS_s, neon_fp_three)
FP_HSD(FADD_v, neon_fp_three)
FP_HSD(FSUB_v, neon_fp_three)
FP_HSD(FDIV_v, neon_fp_three)
FP_HSD(FMUL_v, neon_fp_three)
FP_HSD(FMAX_v, neon_fp_three)
FP_HSD(FMIN_v, neon_fp_three)
FP_HSD(FMAXNM_v, neon_fp_three)
FP_HSD(FMINNM_v, neon_fp_three)
FP_HSD(FMULX_v, neon_fp_three)
FP_HSD(FMLA_v, neon_fp_three)
FP_HSD(FMLS_v, neon_fp_three)
FP_HSD(FCMEQ_v, neon_fp_three)
FP_HSD(FCMGE_v, neon_fp_three)
FP_HSD(FCMGT_v, neon_fp_three)
FP_HSD(FACGE_v, neon_fp_three)
FP_HSD(FACGT_v, neon_fp_three)
FP_HSD(FABD_v, neon_fp_three)
FP_HSD(FRECPS_v, neon_fp_three)
FP_HSD(FRSQRTS_v, neon_fp_three)
FP_HSD(FADDP_v, neon_fp_three)
FP_HSD(FMAXP_v, neon_fp_three)
FP_HSD(FMINP_v, neon_fp_three)
FP_HSD(FMAXNMP_v, neon_fp_three)
FP_HSD(FMINNMP_v, neon_fp_three)

FP(SQADD_s, neon_int_three)
FP(UQADD_s, neon_int_three)
FP(SQSUB_s, neon_int_three)
FP(UQSUB_s, neon_int_three)
FP(SSHL_s, neon_int_three)
FP(USHL_s, neon_int_three)
FP(SRSHL_s, neon_int_three)
FP(URSHL_s, neon_int_three)
FP(SQSHL_s, neon_int_three)
FP(UQSHL_s, neon_int_three)
FP(SQRSHL_s, neon_int_three)
FP(UQRSHL_s, neon_int_three)
FP(ADD_s, neon_int_three)
FP(SUB_s, neon_int_three)
FP(CMGT_s, neon_int_three)
FP(CMHI_s, neon_int_three)
FP(CMGE_s, neon_int_three)
FP(CMHS_s, neon_int_three)
FP(CMTST_s, neon_int_three)
FP(CMEQ_s, neon_int_three)
FP(SQDMULH_s, neon_int_three)
FP(SQRDMULH_s, neon_int_three)
FP(ADDP_v, neon_int_three)
FP(SMAXP_v, neon_int_three)
FP(SMINP_v, neon_int_three)
FP(UMAXP_v, neon_int_three)
FP(UMINP_v, neon_int_three)
FP(SQADD_v, neon_int_three)
FP(UQADD_v, neon_int_three)
FP(SQSUB_v, neon_int_three)
FP(UQSUB_v, neon_int_three)
FP(SSHL_v, neon_int_three)
FP(USHL_v, neon_int_three)
FP(SRSHL_v, neon_int_three)
FP(URSHL_v, neon_int_three)
FP(SQSHL_v, neon_int_three)
FP(UQSHL_v, neon_int_three)
FP(SQRSHL_v, neon_int_three)
FP(UQRSHL_v, neon_int_three)
FP(ADD_v, neon_int_three)
FP(SUB_v, neon_int_three)
FP(CMGT_v, neon_int_three)
FP(CMHI_v, neon_int_three)
FP(CMGE_v, neon_int_three)
FP(CMHS_v, neon_int_three)
FP(CMTST_v, neon_int_three)
FP(CMEQ_v, neon_int_three)
FP(SHADD_v, neon_int_three)
FP(UHADD_v, neon_int_three)
FP(SHSUB_v, neon_int_three)
FP(UHSUB_v, neon_int_three)
FP(SRHADD_v, neon_int_three)
FP(URHADD_v, neon_int_three)
FP(SMAX_v, neon_int_three)
FP(UMAX_v, neon_int_three)
FP(SMIN_v, neon_int_three)
FP(UMIN_v, neon_int_three)
FP(SABD_v, neon_int_three)
FP(UABD_v, neon_int_three)
FP(SABA_v, neon_int_three)
FP(UABA_v, neon_int_three)
FP(MUL_v, neon_int_three)
FP(PMUL_v, neon_int_three)
FP(MLA_v, neon_int_three)
FP(MLS_v, neon_int_three)
FP(SQDMULH_v, neon_int_three)
FP(SQRDMULH_v, neon_int_three)

FP(SUQADD_s, neon_int_misc)
FP(USQADD_s, neon_int_misc)
FP(SUQADD_v, neon_int_misc)
FP(USQADD_v, neon_int_misc)
FP(SQABS_s, neon_int_misc)
FP(SQNEG_s, neon_int_misc)
FP(ABS_s, neon_int_misc)
FP(NEG_s, neon_int_misc)
FP(CMGT0_s, neon_int_misc)
FP(CMGE0_s, neon_int_misc)
FP(CMEQ0_s, neon_int_misc)
FP(CMLE0_s, neon_int_misc)
FP(CMLT0_s, neon_int_misc)
FP(SQXTUN_s, neon_int_misc)
FP(SQXTN_s, neon_int_misc)
FP(UQXTN_s, neon_int_misc)
FP(SQABS_v, neon_int_misc)
FP(SQNEG_v, neon_int_misc)
FP(ABS_v, neon_int_misc)
FP(NEG_v, neon_int_misc)
FP(CLS_v, neon_int_misc)
FP(CLZ_v, neon_int_misc)
FP(CNT_v, neon_int_misc)
FP(NOT_v, neon_int_misc)
FP(RBIT_v, neon_int_misc)
FP(CMGT0_v, neon_int_misc)
FP(CMGE0_v, neon_int_misc)
FP(CMEQ0_v, neon_int_misc)
FP(CMLE0_v, neon_int_misc)
FP(CMLT0_v, neon_int_misc)
FP(REV16_v, neon_int_misc)
FP(REV32_v, neon_int_misc)
FP(REV64_v, neon_int_misc)
FP(SADDLP_v, neon_int_misc)
FP(UADDLP_v, neon_int_misc)
FP(SADALP_v, neon_int_misc)
FP(UADALP_v, neon_int_misc)
FP(XTN, neon_int_misc)
FP(SQXTUN_v, neon_int_misc)
FP(SQXTN_v, neon_int_misc)
FP(UQXTN_v, neon_int_misc)
FP(SHLL_v, neon_int_misc)

FP(SQDMULL_si, scalar_long_or_indexed)
FP(SQDMLAL_si, scalar_long_or_indexed)
FP(SQDMLSL_si, scalar_long_or_indexed)

FP_HSD(FADDP_s, neon_fp_reduce)
FP_HSD(FMAXP_s, neon_fp_reduce)
FP_HSD(FMINP_s, neon_fp_reduce)
FP_HSD(FMAXNMP_s, neon_fp_reduce)
FP_HSD(FMINNMP_s, neon_fp_reduce)
FP(FMAXNMV_s, neon_fp_reduce)
FP(FMINNMV_s, neon_fp_reduce)
FP(FMAXV_s, neon_fp_reduce)
FP(FMINV_s, neon_fp_reduce)
FP_HSD(FMAXNMV_h, neon_fp_reduce)
FP_HSD(FMINNMV_h, neon_fp_reduce)
FP_HSD(FMAXV_h, neon_fp_reduce)
FP_HSD(FMINV_h, neon_fp_reduce)

FP(ADDP_s, simd_addp)

FP(AND_v, simd_logic)
FP(BIC_v, simd_logic)
FP(ORR_v, simd_logic)
FP(ORN_v, simd_logic)
FP(EOR_v, simd_logic)
FP(BSL_v, simd_logic)
FP(BIT_v, simd_logic)
FP(BIF_v, simd_logic)

FP(SMULL_v, neon_int_long)
FP(UMULL_v, neon_int_long)
FP(SMLAL_v, neon_int_long)
FP(UMLAL_v, neon_int_long)
FP(SMLSL_v, neon_int_long)
FP(UMLSL_v, neon_int_long)
FP(SADDL_v, neon_int_long)
FP(UADDL_v, neon_int_long)
FP(SSUBL_v, neon_int_long)
FP(USUBL_v, neon_int_long)
FP(SABAL_v, neon_int_long)
FP(UABAL_v, neon_int_long)
FP(SABDL_v, neon_int_long)
FP(UABDL_v, neon_int_long)
FP(SQDMULL_v, neon_int_long)
FP(SQDMLAL_v, neon_int_long)
FP(SQDMLSL_v, neon_int_long)
FP(SADDW, neon_int_long)
FP(UADDW, neon_int_long)
FP(SSUBW, neon_int_long)
FP(USUBW, neon_int_long)
FP(ADDHN, neon_int_long)
FP(RADDHN, neon_int_long)
FP(SUBHN, neon_int_long)
FP(RSUBHN, neon_int_long)
FP(PMULL_p8, neon_int_long)

FP_HSD(FMUL_si, neon_indexed)
FP_HSD(FMLA_si, neon_indexed)
FP_HSD(FMLS_si, neon_indexed)
FP_HSD(FMULX_si, neon_indexed)
FP(SQDMULH_si, neon_indexed)
FP(SQRDMULH_si, neon_indexed)
FP_HSD(FMUL_vi, neon_indexed)
FP_HSD(FMLA_vi, neon_indexed)
FP_HSD(FMLS_vi, neon_indexed)
FP_HSD(FMULX_vi, neon_indexed)
FP(MUL_vi, neon_indexed)
FP(MLA_vi, neon_indexed)
FP(MLS_vi, neon_indexed)
FP(SQDMULH_vi, neon_indexed)
FP(SQRDMULH_vi, neon_indexed)
FP(SMULL_vi, neon_indexed)
FP(UMULL_vi, neon_indexed)
FP(SMLAL_vi, neon_indexed)
FP(UMLAL_vi, neon_indexed)
FP(SMLSL_vi, neon_indexed)
FP(UMLSL_vi, neon_indexed)
FP(SQDMULL_vi, neon_indexed)
FP(SQDMLAL_vi, neon_indexed)
FP(SQDMLSL_vi, neon_indexed)

FP(EXT_d, simd_ext)
FP(EXT_q, simd_ext)

FP(TBL_TBX, neon_table)

FP(UZP1, neon_permute)
FP(UZP2, neon_permute)
FP(TRN1, neon_permute)
FP(TRN2, neon_permute)
FP(ZIP1, neon_permute)
FP(ZIP2, neon_permute)

FP(ADDV, neon_int_reduce)
FP(SADDLV, neon_int_reduce)
FP(UADDLV, neon_int_reduce)
FP(SMAXV, neon_int_reduce)
FP(UMAXV, neon_int_reduce)
FP(SMINV, neon_int_reduce)
FP(UMINV, neon_int_reduce)

FP(Vimm, simd_modified_imm)
TRANS(FMOVI_v_h, dc_isar_feature(aa64_fp16, ctx) &&
                     aarch64_execute_fp(ctx, simd_modified_imm))

FP(SSHR_v, neon_shift_immediate)
FP(USHR_v, neon_shift_immediate)
FP(SSRA_v, neon_shift_immediate)
FP(USRA_v, neon_shift_immediate)
FP(SRSHR_v, neon_shift_immediate)
FP(URSHR_v, neon_shift_immediate)
FP(SRSRA_v, neon_shift_immediate)
FP(URSRA_v, neon_shift_immediate)
FP(SRI_v, neon_shift_immediate)
FP(SHL_v, neon_shift_immediate)
FP(SLI_v, neon_shift_immediate)
FP(SSHLL_v, neon_shift_immediate)
FP(USHLL_v, neon_shift_immediate)
FP(SHRN_v, neon_shift_immediate)
FP(RSHRN_v, neon_shift_immediate)
FP(SQSHL_vi, neon_shift_immediate)
FP(UQSHL_vi, neon_shift_immediate)
FP(SQSHLU_vi, neon_shift_immediate)
FP(SQSHRN_v, neon_shift_immediate)
FP(UQSHRN_v, neon_shift_immediate)
FP(SQSHRUN_v, neon_shift_immediate)
FP(SQRSHRN_v, neon_shift_immediate)
FP(UQRSHRN_v, neon_shift_immediate)
FP(SQRSHRUN_v, neon_shift_immediate)
FP(SSHR_s, neon_shift_immediate)
FP(USHR_s, neon_shift_immediate)
FP(SSRA_s, neon_shift_immediate)
FP(USRA_s, neon_shift_immediate)
FP(SRSHR_s, neon_shift_immediate)
FP(URSHR_s, neon_shift_immediate)
FP(SRSRA_s, neon_shift_immediate)
FP(URSRA_s, neon_shift_immediate)
FP(SRI_s, neon_shift_immediate)
FP(SHL_s, neon_shift_immediate)
FP(SLI_s, neon_shift_immediate)
FP(SQSHL_si, neon_shift_immediate)
FP(UQSHL_si, neon_shift_immediate)
FP(SQSHLU_si, neon_shift_immediate)
FP(SQSHRN_si, neon_shift_immediate)
FP(UQSHRN_si, neon_shift_immediate)
FP(SQSHRUN_si, neon_shift_immediate)
FP(SQRSHRN_si, neon_shift_immediate)
FP(UQRSHRN_si, neon_shift_immediate)
FP(SQRSHRUN_si, neon_shift_immediate)

FP(FCVTXN_s, neon_precision)
FP(FCVTN_v, neon_precision)
FP(FCVTXN_v, neon_precision)
FP(FCVTL_v, neon_precision)

FP_HSD(FCMGT0_s, neon_fp_misc)
FP_HSD(FCMGE0_s, neon_fp_misc)
FP_HSD(FCMEQ0_s, neon_fp_misc)
FP_HSD(FCMLE0_s, neon_fp_misc)
FP_HSD(FCMLT0_s, neon_fp_misc)
FP_HSD(FRECPE_s, neon_fp_misc)
FP_HSD(FRECPX_s, neon_fp_misc)
FP_HSD(FRSQRTE_s, neon_fp_misc)
FP_HSD(SCVTF_f, neon_fp_misc)
FP_HSD(UCVTF_f, neon_fp_misc)
FP_HSD(FCVTNS_f, neon_fp_misc)
FP_HSD(FCVTNU_f, neon_fp_misc)
FP_HSD(FCVTPS_f, neon_fp_misc)
FP_HSD(FCVTPU_f, neon_fp_misc)
FP_HSD(FCVTMS_f, neon_fp_misc)
FP_HSD(FCVTMU_f, neon_fp_misc)
FP_HSD(FCVTZS_f, neon_fp_misc)
FP_HSD(FCVTZU_f, neon_fp_misc)
FP_HSD(FCVTAS_f, neon_fp_misc)
FP_HSD(FCVTAU_f, neon_fp_misc)
FP_HSD(FABS_v, neon_fp_misc)
FP_HSD(FNEG_v, neon_fp_misc)
FP_HSD(FSQRT_v, neon_fp_misc)
FP_HSD(FRINTN_v, neon_fp_misc)
FP_HSD(FRINTM_v, neon_fp_misc)
FP_HSD(FRINTP_v, neon_fp_misc)
FP_HSD(FRINTZ_v, neon_fp_misc)
FP_HSD(FRINTA_v, neon_fp_misc)
FP_HSD(FRINTX_v, neon_fp_misc)
FP_HSD(FRINTI_v, neon_fp_misc)
FP_HSD(SCVTF_vi, neon_fp_misc)
FP_HSD(UCVTF_vi, neon_fp_misc)
FP_HSD(FCVTNS_vi, neon_fp_misc)
FP_HSD(FCVTNU_vi, neon_fp_misc)
FP_HSD(FCVTPS_vi, neon_fp_misc)
FP_HSD(FCVTPU_vi, neon_fp_misc)
FP_HSD(FCVTMS_vi, neon_fp_misc)
FP_HSD(FCVTMU_vi, neon_fp_misc)
FP_HSD(FCVTZS_vi, neon_fp_misc)
FP_HSD(FCVTZU_vi, neon_fp_misc)
FP_HSD(FCVTAS_vi, neon_fp_misc)
FP_HSD(FCVTAU_vi, neon_fp_misc)
FP_HSD(FCMGT0_v, neon_fp_misc)
FP_HSD(FCMGE0_v, neon_fp_misc)
FP_HSD(FCMEQ0_v, neon_fp_misc)
FP_HSD(FCMLE0_v, neon_fp_misc)
FP_HSD(FCMLT0_v, neon_fp_misc)
FP_HSD(FRECPE_v, neon_fp_misc)
FP_HSD(FRSQRTE_v, neon_fp_misc)
FP(URECPE_v, neon_fp_misc)
FP(URSQRTE_v, neon_fp_misc)
FP_HSD(SCVTF_vf, neon_fp_misc)
FP_HSD(UCVTF_vf, neon_fp_misc)
FP_HSD(FCVTZS_vf, neon_fp_misc)
FP_HSD(FCVTZU_vf, neon_fp_misc)
