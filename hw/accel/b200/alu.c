/* SM100 scalar, uniform and warp arithmetic. */
#include "qemu/osdep.h"
#include <math.h>
#include "sass.h"
#include "capture.h"

static bool special(B200* s, unsigned sr, unsigned lane, uint64_t* v) {
    Grid* g = &s->grid;
    unsigned t = s->warp_id * LANES + lane;
    switch (sr) {
    case 0:
        *v = lane;
        break;
    /* ptxas extracts the warp count and SM-local warp ID at bit 8.
     * Slots are striped across SMs. Resident CTAs on the same SM
     * occupy disjoint ranges of warp IDs. */
    case 2:
        *v = (THREADS_PER_SM / LANES) << 8;
        break; /* SR_VIRTCFG */
    case 3:    /* SR_VIRTID */
        *v = ((s->cta->slot / GB100_SMS) * g->shape.warps + s->warp_id) << 8;
        break;
    case 0x21:
        *v = t % g->shape.block[0];
        break;
    case 0x22:
        *v = t / g->shape.block[0] % g->shape.block[1];
        break;
    case 0x23:
        *v = t / (g->shape.block[0] * g->shape.block[1]);
        break;
    case 0x25 ... 0x27:
        *v = s->cta->id[sr - 0x25];
        break;
    case 0x61: /* SR_CIRCULARQUEUEENTRYINDEX */
    case 0x29: /* SR_CirQueueIncrMinusOne */
        if (!s->context.queue_entries) {
            return unsupported(s);
        }
        *v = sr == 0x61 ? s->context.queue_index : s->context.queue_entries - 1;
        break;
    case 0x32:
        *v = g->shared_size;
        break; /* SR_SMEMSZ */
    /* These masks describe all lanes, independent of the active mask. */
    case 0x38:
        *v = 1u << lane;
        break; /* SR_EQMASK */
    case 0x39:
        *v = (1u << lane) - 1;
        break; /* SR_LTMASK */
    case 0x3a:
        *v = UINT32_MAX >> (31 - lane);
        break; /* SR_LEMASK */
    case 0x3b:
        *v = ~(UINT32_MAX >> (31 - lane));
        break; /* SR_GTMASK */
    case 0x3c:
        *v = UINT32_MAX << lane;
        break; /* SR_GEMASK */
    /* Functional shader clock in issue steps within this launch. */
    case 0x50:
        *v = s->parent.cmd.steps;
        break;
    case 0x51:
        *v = s->parent.cmd.steps >> 32;
        break;
    case 0x52:
    case 0x53:
        b200_capture_abort(s, "global timer");
        *v = b200_elapsed_ns(s->parent.machine) >> (sr == 0x53 ? 32 : 0);
        break;
    case 0x43:
        *v = s->cta->slot % GB100_SMS;
        break; /* SR_VIRTUALSMID */
    case 0xff:
        *v = 0;
        break; /* SRZ */
    case 0x2e:
        *v = s->context.local_window >> 32;
        break;
    case 0x2f:
        *v = s->context.shared_window >> 32;
        break;
    case 0x88:
        *v = s->cta->rank;
        break;
    /* ptxas indexes the cluster table at CB0[0x2a0 - SR_CgaSize * 0xa0]. */
    case 0x8a:
        *v = g->preferred_cluster;
        break;
    default:
        return unsupported(s);
    }
    return true;
}

static uint32_t extend_bits(uint32_t value, unsigned count, uint64_t flags) {
    if (flags & 0x800) {
        count &= 31;
    }
    if (count == 0 || count >= 32) {
        return count ? value : 0;
    }
    return flags & 0x200 ? (uint32_t)sextract32(value, 0, count) : extract32(value, 0, count);
}

static uint32_t find_leading(uint32_t value, uint64_t flags) {
    /* Signed FLO finds the highest bit different from the sign bit. */
    if ((flags & 0x200) && (int32_t)value < 0) {
        value = ~value;
    }
    return !value ? UINT32_MAX : flags & 0x400 ? clz32(value)
                                               : 31 - clz32(value);
}

/* Both vector and uniform shifts concatenate the same two words.
 * Left shifts return the high word, right shifts return the low word. */
static uint32_t shift64(uint32_t lo, uint32_t count, uint32_t hi, bool left, bool sign) {
    uint64_t words = ((uint64_t)hi << 32) | lo;
    if (left) {
        return count >= 64 ? 0 : (words << count) >> 32;
    }
    if (sign) {
        return (int64_t)words >> MIN(count, 63u);
    }
    return count >= 64 ? 0 : words >> count;
}

/* The U32 funnel shift clamps the count to 32 or wraps it at 32.
 * Direction and the selected result word are independent. */
static uint32_t shift32(uint32_t lo, uint32_t count, uint32_t hi, uint64_t flags) {
    unsigned n = flags & 0x800 ? count & 31 : MIN(count, 32u);
    uint64_t words = (uint64_t)hi << 32 | lo;
    words = flags & 0x1000 ? words >> n : words << n;
    return flags & 0x10000 ? words >> 32 : words;
}

static uint32_t fp_operand(uint32_t x, unsigned flags) {
    if (flags & 2) {
        x &= 0x7fffffff;
    }
    return x ^ ((flags & 1) << 31);
}

/* The B slot can hold a register, a literal or a uniform register.
 * In forms 2 and 7 the last argument uses B and the middle one uses C. */
static inline bool b_is_immediate(unsigned form) {
    return form == 2 || form == 4;
}

static inline bool b_is_uniform(unsigned form) {
    return form == 6 || form == 7;
}

static inline bool bc_swapped(unsigned form) {
    return form == 2 || form == 7;
}

static inline uint32_t source_b(const Warp* w, const SassInsn* insn, unsigned lane) {
    if (b_is_immediate(insn->form)) {
        return insn->lo >> 32;
    }
    return b_is_uniform(insn->form) ? uniform(w, insn->b) : reg(w, insn->b, lane);
}

/* Normalize the negation and absolute value bits to A's encoding. */
static unsigned fp_b_flags(uint64_t lo) {
    return (lo >> 63) | ((lo >> 61) & 2);
}

static unsigned fp_c_flags(uint64_t hi) {
    return ((hi >> 11) & 1) | ((hi >> 9) & 2);
}

/* FP16 and FP32 arithmetic and comparisons share the FTZ control bit. */
static float_status fp_control(const B200* s, uint64_t y) {
    float_status fp = s->fp;
    set_flush_inputs_to_zero(y & (1 << 16), &fp);
    set_flush_to_zero(y & (1 << 16), &fp);
    return fp;
}

/* An immediate occupies all 32 bits, including the modifier positions. */
static uint32_t fp_src_b(uint32_t b, const SassInsn* insn) {
    return b_is_immediate(insn->form) ? b : fp_operand(b, fp_b_flags(insn->lo));
}

/* MUFU takes turns. Reduce the phase before scaling it to radians. */
static uint32_t trig(uint32_t bits, bool cosine) {
    float arg, result;
    memcpy(&arg, &bits, sizeof(arg));
    double angle = remainder(arg, 1.0) * (2 * M_PI);
    result = cosine ? cos(angle) : sin(angle);
    memcpy(&bits, &result, sizeof(bits));
    return bits;
}

/* Packed operands can broadcast either half before applying abs/neg. */
static uint32_t half_pair(uint32_t v, unsigned select, unsigned sign) {
    if (select >= 2) {
        v = (uint16_t)(v >> (select == 3 ? 16 : 0)) * 0x10001u;
    }
    if (sign & 2) {
        v &= 0x7fff7fff;
    }
    return v ^ ((sign & 1) ? 0x80008000 : 0);
}

/* SAT clamps each rounded half to [0, 1] and maps NaNs to positive zero.
 * The bit patterns of nonnegative, non-NaN halves are ordered. */
static float16 saturate_half(float16 value, uint64_t flags) {
    if (!(flags & 0x2000)) {
        return value;
    }
    return float16_is_neg(value) || float16_is_any_nan(value) ? float16_zero : MIN(value, float16_one);
}

/* The integer and uniform datapaths use the same carry rules. In
 * particular -0 is ~0 + 1, so a negated zero still produces a carry. */
static uint64_t add3(uint64_t x, uint64_t y, uint32_t a, uint32_t b, uint32_t c,
                     bool carry, bool extra) {
    bool na = y & 0x100, nb = (x & 0xe00) != 0x800 && (x >> 63), nc = y & 0x800;
    unsigned add = y & 0x400 ? carry + extra : na + nb + nc;
    return (uint64_t)(na ? ~a : a) + (nb ? ~b : b) + (nc ? ~c : c) + add;
}

/* LEA and ULEA select the same shifted word. .HI.X consumes a carry
 * and interprets inverted operands as complements, just like IADD3.X. */
static uint64_t lea(uint64_t x, uint64_t y, uint32_t a, uint32_t b, uint32_t c, bool carry) {
    bool high = y & 0x10000, extend = y & 0x400;
    unsigned shift = extract64(y, 11, 5);
    if (high && !extend && (y & 0x100)) {
        a = -a;
    }
    if (y & 0x200) {
        c = (int32_t)a >> 31;
    }
    uint64_t pair = ((uint64_t)c << 32) | a;
    uint32_t word = (pair << shift) >> (high ? 32 : 0);
    bool neg_a = (y & 0x100) && (!high || extend);
    bool neg_b = (x & 0xe00) != 0x800 && (x >> 63);
    unsigned add = extend ? carry : neg_a + neg_b;
    return (uint64_t)(neg_a ? ~word : word) + (neg_b ? ~b : b) + add;
}

static bool compare_int(uint64_t y, uint32_t a, uint32_t b, bool low) {
    if (a == b && (y & 0x100)) {
        return low; /* .EX breaks ties with the low-word comparison. */
    }
    bool lt = y & 0x200 ? (int32_t)a < (int32_t)b : a < b;
    unsigned relation = a == b ? 2 : lt ? 1
                                        : 4;
    return (y >> 12) & relation;
}

/* Predicate logic is identical for one uniform bit and a mask of lanes. */
static uint32_t combine_pred(unsigned logic, uint32_t value, uint32_t enable) {
    switch (logic) {
    case 0:
        return value & enable;
    case 1:
        return value | enable;
    case 2:
        return value ^ enable;
    default:
        g_assert_not_reached();
    }
}

static uint32_t permute(uint32_t a, uint32_t control, uint32_t c, unsigned mode) {
    /* PTX 8.7 section 9.7.9.7. Map the two selector bits of each
     * specialized mode to the generic four-nibble byte control. */
    static const uint16_t selectors[][4] = {
        {0x3210, 0x4321, 0x5432, 0x6543}, /* F4E */
        {0x5670, 0x6701, 0x7012, 0x0123}, /* B4E */
        {0x0000, 0x1111, 0x2222, 0x3333}, /* RC8 */
        {0x3210, 0x3211, 0x3222, 0x3333}, /* ECL */
        {0x0000, 0x1110, 0x2210, 0x3210}, /* ECR */
        {0x1010, 0x3232, 0x1010, 0x3232}, /* RC16 */
    };
    if (mode) {
        control = selectors[mode - 1][control & 3];
    } else if ((uint16_t)control == 0xba98) {
        /* Replicate each source byte's sign into its own output byte. */
        return ((a >> 7) & 0x01010101u) * 0xff;
    }
    uint64_t value = ((uint64_t)c << 32) | a;
    uint32_t result = 0;
    for (unsigned j = 0; j < 4; j++, control >>= 4) {
        uint8_t byte = value >> (8 * (control & 7));
        if (control & 8) {
            byte = -(byte >> 7);
        }
        result |= (uint32_t)byte << (8 * j);
    }
    return result;
}

static uint32_t bit_mask(uint32_t start, uint32_t width) {
    return start >= 32 ? 0 : (uint32_t)(((UINT64_C(1) << MIN(width, 32u)) - 1) << start);
}

/* IMAD.WIDE, IMAD.HI and UIMAD.WIDE use the same carry convention.
 * Read the accumulator before committing either word of an aliased pair. */
static inline uint64_t wide_mad(uint64_t flags, uint32_t a, uint32_t b, uint64_t c,
                                bool carry_in, bool* carry_out) {
    uint64_t product = (flags & 0x200) ? (uint64_t)((int64_t)(int32_t)a * (int32_t)b) : (uint64_t)a * b;
    uint64_t sum = product + c;
    bool extra = (flags & 0x400) && carry_in;
    *carry_out = sum < c || (extra && sum == UINT64_MAX);
    return sum + extra;
}

bool b200_uniform_op(B200* s, Warp* w, uint32_t mask, SassOp op) {
    uint64_t x = s->lo, y = s->hi;
    unsigned dst = extract64(x, 16, 8), ra = extract64(x, 24, 8);
    uint32_t a = uniform(w, ra), c = uniform(w, y);
    uint32_t b = (x & 0xe00) == 0x800 ? x >> 32 : uniform(w, x >> 32);
    unsigned pd = extract64(y, 17, 3);
    uint64_t v = 0;
    switch (op) {
    case OP_UMOV:
        v = b;
        break;
    case OP_S2UR:
        if (!special(s, (y >> 8) & 255, ctz32(mask), &v)) {
            return false;
        }
        break;
    case OP_UIADD3:
        v = add3(x, y, a, b, c, upred(w, y >> 23), upred(w, y >> 13));
        set_upred(w, pd, (v >> 32) >= 1);
        set_upred(w, extract64(y, 20, 3), (v >> 32) >= 2);
        break;
    case OP_UISETP: {
        bool yes = compare_int(y, a, b, upred(w, y >> 4));
        bool enable = upred(w, y >> 23);
        unsigned logic = extract64(y, 10, 2);
        set_upred(w, pd, combine_pred(logic, yes, enable));
        set_upred(w, extract64(y, 20, 3), combine_pred(logic, !yes, enable));
        return true;
    }
    case OP_UP2UR: {
        unsigned shift = extract64(y, 12, 2) * 8;
        v = (a & ~(b << shift)) | ((w->upred & b & 127) << shift);
        break;
    }
    case OP_UR2UP: {
        unsigned shift = extract64(y, 12, 2) * 8;
        b &= 127;
        w->upred = (w->upred & ~b) | ((a >> shift) & b);
        return true;
    }
    case OP_REG_ALLOC:
        /* Each lane already owns all its registers. No CTA can block
         * waiting for another warp to relinquish its register budget. */
        set_upred(w, pd, true);
        return true;
    case OP_UPRMT:
        v = permute(a, b, c, 0);
        break;
    case OP_UASHR:
        v = (int32_t)c >> MIN(b, 31u);
        break;
    case OP_USEL:
        v = upred(w, y >> 23) ? a : b;
        break;
    case OP_USHF64L:
    case OP_USHF64:
        v = shift64(a, b, c, op == OP_USHF64L, !(y & 0x200));
        break;
    case OP_UIMAD_WIDE: {
        if (dst >= 254) {
            return unsupported(s);
        }
        bool carry;
        v = wide_mad(y, a, b, upair(w, y), upred(w, y >> 23), &carry);
        set_upred(w, pd, carry);
        put_u(w, dst + 1, v >> 32);
        break;
    }
    case OP_UIMAD:
        if ((x & 0xe00) == 0x400) {
            b = c;
            c = x >> 32;
        }
        v = a * b + ((y & 0x800) ? -c : c);
        break;
    case OP_UIADD64:
        if (dst >= 254) {
            return unsupported(s);
        }
        v = upair(w, ra) + upair(w, y);
        v += (x & 0xe00) == 0x800 ? (uint64_t)(int64_t)(int32_t)b : upair(w, x >> 32);
        put_u(w, dst + 1, v >> 32);
        break;
    case OP_ULEA:
    case OP_ULEAHI:
        v = lea(x, y, a, b, c, upred(w, y >> 23));
        set_upred(w, pd, (v >> 32) & 1);
        break;
    case OP_ULOP3:
        v = lop3(a, b, c, y >> 8);
        set_upred(w, pd, v || upred(w, y >> 23));
        break;
    case OP_UPLOP3: {
        unsigned idx = (upred(w, y >> 23) << 2) |
                       (upred(w, y >> 13) << 1) | upred(w, y >> 4);
        uint8_t table = ((y >> 5) & 0xf8) | (y & 7);
        set_upred(w, pd, (table >> idx) & 1);
        set_upred(w, extract64(y, 20, 3), (dst >> idx) & 1);
        return true;
    }
    case OP_USHF64HI:
        v = shift64(a, c, x >> 32, true, false);
        break;
    case OP_USHF:
        v = shift32(a, b, c, y);
        break;
    case OP_USGXT:
        v = extend_bits(a, b, y);
        break;
    case OP_UBREV:
        v = revbit32(b);
        break;
    case OP_UBMSK:
        v = bit_mask(a, b);
        break;
    case OP_UPOPC:
        v = ctpop32(b);
        break;
    case OP_UFLO:
        v = find_leading(b, y);
        break;
    default:
        return unsupported(s);
    }
    put_u(w, dst, v);
    return true;
}

/* Adding zero implements the plain VIMNMX form. A carry from the
 * low halfword never participates in the high halfword comparison. */
static uint32_t minmax16(uint32_t a, uint32_t b, uint32_t c, bool sign, bool maximum) {
    uint32_t result = 0;
    for (unsigned j = 0; j < 32; j += 16) {
        uint16_t sum = (a >> j) + (b >> j), bound = c >> j;
        uint32_t value = minmax(sign ? (int16_t)sum : sum, sign ? (int16_t)bound : bound,
                                sign, maximum);
        result |= (value & 0xffff) << j;
    }
    return result;
}

/* The modifiers apply independently to each source, including NaNs
 * and values that would round to an infinity in the destination. */
static uint16_t pack_half(float32 value, uint64_t flags, float_status* fp) {
    bool bf = flags & 0x1000;
    if (float32_is_any_nan(value)) {
        return 0x7fff;
    }
    if ((flags & 0x800) && float32_is_neg(value)) {
        return 0;
    }
    uint16_t result = bf ? float32_to_bfloat16(value, fp) : float32_to_float16(value, true, fp);
    if ((flags & 0x2000) && (result & 0x7fff) == (bf ? 0x7f80 : 0x7c00)) {
        return result - 1;
    }
    return result;
}

/* F2FP.TF32 uses nearest-even or truncation. Carry out of the
 * retained mantissa can round a finite input to infinity. */
static uint32_t pack_tf32(float32 value, uint64_t flags) {
    if (float32_is_any_nan(value)) {
        return 0x7fffe000;
    }
    if ((flags & 0x800) && float32_is_neg(value)) {
        return 0;
    }
    if (!(flags & 0x18000)) {
        value += 0xfff + ((value >> 13) & 1);
    }
    value &= ~0x1fffu;
    if ((flags & 0x2000) && float32_is_infinity(value)) {
        value -= 0x2000;
    }
    return value;
}

/* Clamp in the signed S32 source domain, then retain the field bits. */
static uint32_t saturate_field(int32_t value, unsigned width, bool sign) {
    int32_t mask = (1 << width) - 1;
    int32_t low = sign ? -(1 << (width - 1)) : 0;
    return MIN(MAX(value, low), low + mask) & mask;
}

/* The four truth bits of a floating comparison are LT, EQ, GT and unordered. */
static bool fp_test(uint64_t y, FloatRelation relation) {
    unsigned flag = relation == float_relation_less ? 1 : relation == float_relation_equal ? 2
                                                      : relation == float_relation_greater ? 4
                                                                                           : 8;
    return (y >> 12) & flag;
}

/* The second result is usually the complement, except for packed
 * comparisons (high half) and double MIN/MAX (both operands NaN). */
static void compare_pred(Warp* w, const SassInsn* insn, uint32_t mask,
                         uint32_t first, uint32_t second, uint32_t enable) {
    uint64_t y = insn->hi;
    unsigned logic = extract64(y, insn->op == OP_HSETP ? 5 : 10, 2);
    set_pred(w, extract64(y, 20, 3), mask, combine_pred(logic, second, enable));
    set_pred(w, extract64(y, 17, 3), mask, combine_pred(logic, first, enable));
}

static uint64_t fp64_operand(uint64_t value, unsigned flags) {
    return (uint32_t)value | (uint64_t)fp_operand(value >> 32, flags) << 32;
}

/* Immediate doubles store their high word. In the swapped DFMA forms
 * the last source is the addend and register C is the second factor. */
bool b200_fp64_op(B200* s, Warp* w, uint32_t mask, const SassInsn* insn) {
    uint64_t x = insn->lo, y = insn->hi;
    unsigned dst = insn->dst, ra = insn->a, rb = insn->b, rc = insn->c;
    unsigned form = insn->form;
    bool compare = insn->op == OP_DSETP;
    bool imm = b_is_immediate(form);
    bool via_u = b_is_uniform(form);
    bool use_c = insn->op == OP_DFMA || (insn->op == OP_DADD && form == 1);
    if ((!compare && dst >= 254) || ra == 254 || (use_c && rc == 254) ||
        (!imm && !(insn->op == OP_DADD && form == 1) && rb == 254)) {
        return unsupported(s);
    }
    uint32_t yes = 0, both_nan = 0;
    float_status fp = s->fp;
    if (!compare) {
        set_float_rounding_mode(extract64(y, 14, 2), &fp);
    }
    unsigned relation = extract64(y, 12, 4);
    FOR_LANES(i, mask) {
        uint64_t a = fp64_operand(pair(w, ra, i), y >> 8);
        uint64_t b = imm ? x & UINT64_C(0xffffffff00000000) : fp64_operand(via_u ? upair(w, rb) : pair(w, rb, i), fp_b_flags(x));
        uint64_t c = use_c ? fp64_operand(pair(w, rc, i), fp_c_flags(y)) : 0;
        uint64_t value;
        switch (insn->op) {
        case OP_DMUL:
            value = float64_mul(a, b, &fp);
            break;
        case OP_DADD:
            value = float64_add(a, use_c ? c : b, &fp);
            break;
        case OP_DFMA:
            value = bc_swapped(form) ? float64_muladd(a, c, b, 0, &fp) : float64_muladd(a, b, c, 0, &fp);
            break;
        case OP_DSETP:
            if (relation == 0 || relation == 15) {
                /* The MIN/MAX sequence selects one source and quiets a
                 * double NaN with the second output predicate. */
                value = relation ? float64_maxnum(a, b, &fp) : float64_minnum(a, b, &fp);
                yes |= (uint32_t)(value == a) << i;
                both_nan |= (uint32_t)(float64_is_any_nan(a) && float64_is_any_nan(b)) << i;
            } else {
                yes |= (uint32_t)fp_test(y, float64_compare_quiet(a, b, &fp)) << i;
            }
            continue;
        default:
            return unsupported(s);
        }
        put(w, dst, i, value);
        put(w, dst + 1, i, value >> 32);
    }
    if (compare) {
        uint32_t second = relation == 0 || relation == 15 ? both_nan : ~yes;
        compare_pred(w, insn, mask, yes, second, pred(w, y >> 23));
    }
    return true;
}

/* Width codes 0..3 are log2(bytes). On the floating side code 4
 * denotes BF16. For integer results the same bit selects NaN-to-zero. */
bool b200_convert(B200* s, Warp* w, uint32_t mask, const SassInsn* insn) {
    uint64_t x = insn->lo, y = insn->hi;
    bool bf_input = y & 0x400000;
    unsigned src = bf_input ? 1 : extract64(y, 20, 2);
    unsigned dst = extract64(y, 11, insn->op == OP_F2I ? 2 : 3);
    unsigned r = insn->dst, b = insn->b;
    bool integer = insn->op == OP_I2F;
    bool immediate = insn->form == 4;
    if ((!immediate && src == 3 && b == 254) || (dst == 3 && r >= 254)) {
        return unsupported(s);
    }
    /* Common S32 -> F32 accumulator conversions need no rounding
     * when every lane is representable. Keep the general path for
     * wide or masked inputs and for non-register operands. */
    if (integer && src == 2 && dst == 2 && (y & 0x400) && mask == UINT32_MAX &&
        insn->form == 1 && r != 255) {
        unsigned range = 0;
        for (unsigned i = 0; i < LANES; i++) {
            range |= w->r[b][i] + (1u << 24);
        }
        if (!(range >> 25)) {
            for (unsigned i = 0; i < LANES; i++) {
                float exact = (int32_t)w->r[b][i];
                memcpy(&w->r[r][i], &exact, sizeof(exact));
            }
            return true;
        }
    }
    float_status fp = fp_control(s, y);
    set_float_rounding_mode(extract64(y, 14, 2), &fp);
    FOR_LANES(i, mask) {
        uint64_t v = src == 3 && !immediate ? (insn->form == 6 ? upair(w, b) : pair(w, b, i)) : source_b(w, insn, i);
        uint64_t result;
        if (src < 2) {
            unsigned shift = extract64(x, 60, 2) * (8u << src);
            v = extract64(v, shift, 8u << src);
        }
        if (integer) {
            bool sign = y & 0x400;
            /* Inline integers use 32 bits even for a 64-bit source. */
            int64_t sv = sextract64(v, 0, immediate ? 32 : 8u << src);
            if (dst == 4) {
                result = sign ? int64_to_bfloat16(sv, &fp) : uint64_to_bfloat16(v, &fp);
            } else if (dst == 3) {
                result = sign ? int64_to_float64(sv, &fp) : uint64_to_float64(v, &fp);
            } else if (dst == 2) {
                result = sign ? int64_to_float32(sv, &fp) : uint64_to_float32(v, &fp);
            } else {
                result = sign ? int64_to_float16(sv, &fp) : uint64_to_float16(v, &fp);
            }
        } else {
            unsigned sign_bit = (8u << src) - 1;
            /* FP64 immediates encode the high word. In every immediate
             * form the modifier positions belong to the literal. */
            if (immediate && src == 3) {
                v <<= 32;
            }
            if (!immediate && (x & (UINT64_C(1) << 62))) {
                v &= ~(UINT64_C(1) << sign_bit);
            }
            if (!immediate && (x >> 63)) {
                v ^= UINT64_C(1) << sign_bit;
            }
            if (insn->op == OP_FRND) {
                result = src == 3 ? float64_round_to_int(v, &fp) : src == 2 ? float32_round_to_int(v, &fp)
                                                                            : float16_round_to_int(v, &fp);
            } else if (insn->op == OP_F2F) {
                if (dst == 4) {
                    result = src == 3 ? float64_to_bfloat16(v, &fp) : float32_to_bfloat16(v, &fp);
                } else if (dst == 3) {
                    result = src == 1 ? float16_to_float64(v, true, &fp) : float32_to_float64(v, &fp);
                } else if (dst == 2) {
                    result = float64_to_float32(v, &fp);
                } else {
                    result = src == 3 ? float64_to_float16(v, true, &fp) : float32_to_float16(v, true, &fp);
                }
            } else {
                float64 f = src == 3 ? v : src == 2 ? float32_to_float64(v, &fp)
                                       : bf_input   ? bfloat16_to_float64(v, &fp)
                                                    : float16_to_float64(v, true, &fp);
                bool sign = y & 0x100;
                if (float64_is_any_nan(f)) {
                    result = y & 0x2000 ? 0 : UINT64_C(1) << ((8u << dst) - 1);
                } else if (dst == 3) {
                    result = sign ? (uint64_t)float64_to_int64(f, &fp) : float64_to_uint64(f, &fp);
                } else if (dst == 2) {
                    result = sign ? (uint32_t)float64_to_int32(f, &fp) : float64_to_uint32(f, &fp);
                } else if (dst == 1) {
                    result = sign ? (uint16_t)float64_to_int16(f, &fp) : float64_to_uint16(f, &fp);
                } else {
                    result = saturate_field(float64_to_int32(f, &fp), 8, sign);
                }
                if (sign && dst < 2) {
                    result = sextract32(result, 0, 8u << dst);
                }
            }
        }
        put(w, r, i, result);
        if (dst == 3) {
            put(w, r + 1, i, result >> 32);
        }
    }
    return true;
}

/* A warp executes the same expression with register or broadcast inputs.
 * Select it when filling the instruction cache. Never cache predicate bits
 * or register values. The dense and masked paths use the same operation. */
static inline uint32_t dot_product(uint32_t a, uint32_t b, uint32_t c, uint64_t flags,
                                   unsigned width) {
    /* DP4A uses four byte pairs. DP2A uses two halfwords and
     * selects the low or high byte pair of B. */
    int sa = flags & 0x200 ? 1 << (width - 1) : 0;
    int sb = flags & 0x400 ? 128 : 0;
    uint32_t value = flags & 0x800 ? -c : c;
    if (width == 16 && (flags & 0x2000)) {
        b >>= 16;
    }
    for (unsigned j = 0; j < 32 / width; j++) {
        int left = ((int)extract32(a, j * width, width) ^ sa) - sa;
        int right = ((uint8_t)(b >> (j * 8)) ^ sb) - sb;
        value += left * right;
    }
    return value;
}

static inline uint64_t integer_result(SassOp op, const SassInsn* insn,
                                      uint32_t a, uint32_t b, uint32_t c,
                                      bool carry, bool extra) {
    uint64_t x = insn->lo, y = insn->hi;
    switch (op) {
    case OP_SEL:
        /* Integer SEL encodes zero modifiers in both source positions. */
        return carry ? fp_operand(a, y >> 8) : fp_src_b(b, insn);
    case OP_PRMT:
    case OP_SHF: {
        bool swap = bc_swapped(insn->form);
        uint32_t control = swap ? c : b, high = swap ? b : c;
        return op == OP_PRMT ? permute(a, control, high, extract64(y, 8, 3)) : shift32(a, control, high, y);
    }
    case OP_IMAD: {
        /* Only the low word is kept, so both signs use modular arithmetic. */
        if (bc_swapped(insn->form)) {
            uint32_t addend = b;
            b = c;
            c = addend;
        }
        if (insn->form == 7 ? x >> 63 : y & 0x800) {
            c = (y & 0x400) ? ~c : -c;
        }
        return a * b + c + ((y & 0x400) && carry);
    }
    case OP_DP4A:
        return dot_product(a, b, c, y, 8);
    case OP_DP2A:
        return dot_product(a, b, c, y, 16);
    case OP_LOP3:
        return lop3(a, b, c, y >> 8);
    case OP_LEA:
        return lea(x, y, a, b, c, carry);
    case OP_IADD3:
        return add3(x, y, a, b, c, carry, extra);
    default:
        g_assert_not_reached();
    }
}

/* An immediate or uniform operand is read once. Keep that choice
 * outside the loop so register-only forms can use contiguous rows. */
static inline QEMU_ALWAYS_INLINE void integer_row(SassOp op, const SassInsn* insn, uint32_t* out,
                                                  const uint32_t* a, const uint32_t* b, const uint32_t* c,
                                                  uint32_t scalar, uint32_t carry, uint32_t extra) {
    for (unsigned i = 0; i < LANES; i++) {
        out[i] = integer_result(op, insn, a[i], b ? b[i] : scalar, c[i],
                                (carry >> i) & 1, (extra >> i) & 1);
    }
}

static inline QEMU_ALWAYS_INLINE bool integer_warp(Warp* w, uint32_t mask, const SassInsn* insn, SassOp op) {
    uint64_t y = insn->hi;
    unsigned dst = insn->dst;
    bool writes_pred = op == OP_IADD3 || op == OP_LEA || op == OP_LOP3;
    unsigned pd = writes_pred ? extract64(y, 17, 3) : 7;
    unsigned pe = op == OP_IADD3 ? extract64(y, 20, 3) : 7;
    uint32_t carry = pred(w, y >> 23), extra = pred(w, y >> 13);
    const uint32_t *a = w->r[insn->a], *b = w->r[insn->b], *c = w->r[insn->c];
    bool broadcast = b_is_immediate(insn->form) || b_is_uniform(insn->form);
    uint32_t scalar = broadcast ? source_b(w, insn, 0) : 0;
    if (mask == UINT32_MAX && pd == 7 && pe == 7 && dst != 255) {
        if (broadcast) {
            integer_row(op, insn, w->r[dst], a, NULL, c, scalar, carry, extra);
        } else {
            integer_row(op, insn, w->r[dst], a, b, c, 0, carry, extra);
        }
        return true;
    }

    uint32_t first = 0, second = 0;
    FOR_LANES(i, mask) {
        uint32_t bit = 1u << i;
        uint64_t value = integer_result(op, insn, a[i], broadcast ? scalar : b[i], c[i],
                                        carry & bit, extra & bit);
        put(w, dst, i, value);
        if (op == OP_LOP3) {
            first |= value ? bit : 0;
        } else if (op == OP_LEA) {
            first |= (value >> 32 & 1) ? bit : 0;
        } else if (op == OP_IADD3) {
            first |= value >> 32 ? bit : 0;
            second |= value >> 33 ? bit : 0;
        }
    }
    if (op == OP_LOP3) {
        first = y & 0x10000 ? first & carry : first | carry;
    }
    set_pred(w, pe, mask, second);
    set_pred(w, pd, mask, first);
    return true;
}

/* Resolve register forms and carry sources once per issue. Aliased
 * pairs are read completely before either result word is written. */
static inline QEMU_ALWAYS_INLINE bool multiply_warp(B200* s, Warp* w, uint32_t mask, const SassInsn* insn, SassOp op) {
    uint64_t y = insn->hi;
    unsigned dst = insn->dst, ra = insn->a, rb = insn->b, rc = insn->c;
    unsigned form = insn->form, pd = extract64(y, 17, 3);
    uint32_t carry = pred(w, y >> 23), outp = 0;
    if (op == OP_IMAD_WIDE && dst >= 254) {
        return unsupported(s);
    }
    FOR_LANES(i, mask) {
        uint32_t a = reg(w, ra, i);
        uint32_t b = form == 7 ? reg(w, rc, i) : source_b(w, insn, i);
        uint64_t c = form == 7 ? upair(w, rb) : pair(w, rc, i);
        bool overflow;
        uint64_t value = wide_mad(y, a, b, c, carry & (1u << i), &overflow);
        outp |= (uint32_t)overflow << i;
        if (op == OP_IMAD_WIDE) {
            put(w, dst + 1, i, value >> 32);
        }
        put(w, dst, i, op == OP_IMAD_WIDE ? value : value >> 32);
    }
    set_pred(w, pd, mask, outp);
    return true;
}

static bool warp_compare(B200* s, Warp* w, uint32_t mask, const SassInsn* insn) {
    uint64_t y = insn->hi;
    unsigned ra = insn->a;
    uint32_t outp = 0, carry = pred(w, y >> 23);
    uint32_t low = pred(w, y >> 4);
    FOR_LANES(i, mask) {
        bool yes = compare_int(y, reg(w, ra, i), source_b(w, insn, i), low & (1u << i));
        outp |= (uint32_t)yes << i;
    }
    compare_pred(w, insn, mask, outp, ~outp, carry);
    return true;
}

static inline QEMU_ALWAYS_INLINE bool float_warp(B200* s, Warp* w, uint32_t mask, const SassInsn* insn, SassOp op) {
    uint64_t x = insn->lo, y = insn->hi;
    unsigned form = insn->form;
    float_status fp = fp_control(s, y);
    set_float_rounding_mode(extract64(y, 14, 2), &fp);
    /* Register FFMA without operand modifiers or saturation. Keep
     * rounding and FTZ in the same SoftFloat call as the masked path. */
    if (op == OP_FFMA && mask == UINT32_MAX && form == 1 &&
        !(y & 0x2f00) && !(x >> 62) && insn->dst != 255) {
        const uint32_t *a = w->r[insn->a], *b = w->r[insn->b], *c = w->r[insn->c];
        uint32_t* dst = w->r[insn->dst];
        for (unsigned i = 0; i < LANES; i++) {
            dst[i] = float32_muladd(a[i], b[i], c[i], 0, &fp);
        }
        return true;
    }
    FOR_LANES(i, mask) {
        uint32_t a = reg(w, insn->a, i), c = reg(w, insn->c, i);
        uint32_t b = source_b(w, insn, i), v;
        if (op == OP_FHADD || op == OP_FHFMA) {
            bool bf16 = y & (1 << 18);
            a = b200_half(a >> (y & (1 << 19) ? 16 : 0), bf16, &fp);
            if (op == OP_FHFMA) {
                b = b200_half(b >> (y & (1 << 20) ? 16 : 0), bf16, &fp);
            }
        }
        a = fp_operand(a, y >> 8);
        b = fp_src_b(b, insn);
        c = fp_operand(c, fp_c_flags(y));
        if (op == OP_FFMA && bc_swapped(form)) {
            v = float32_muladd(a, c, b, 0, &fp);
        } else {
            unsigned scale = extract64(y, 20, 3);
            if (op == OP_FMUL && scale != 4) {
                v = float32_muladd_scalbn(a, b, 0, (int)scale - 4,
                                          float_muladd_suppress_add_product_zero, &fp);
            } else {
                v = op == OP_FFMA || op == OP_FHFMA ? float32_muladd(a, b, c, 0, &fp) : op == OP_FMUL ? float32_mul(a, b, &fp)
                                                                                                      : float32_add(a, b, &fp);
            }
        }
        if (y & 0x2000) {
            v = float32_maxnum(v, float32_zero, &fp);
            v = float32_minnum(v, float32_one, &fp);
        }
        put(w, insn->dst, i, v);
    }
    return true;
}

/* The decoder caches handlers, never operand values or lane masks. */
static bool warp_special(B200* s, Warp* w, uint32_t mask, const SassInsn* insn) {
    unsigned dst = insn->dst;
    uint64_t y = insn->hi;
    bool wide = insn->op == OP_CS2R && (y & (1u << 16));
    if (wide && dst >= 254) {
        return unsupported(s);
    }
    unsigned sr = extract64(y, 8, 8);
    bool thread_id = sr >= 0x21 && sr <= 0x23;
    uint64_t value = 0;
    if ((sr >= 0x38 && sr <= 0x3c) || (thread_id && s->grid.shape.block[0] % LANES)) {
        FOR_LANES(i, mask) {
            if (!special(s, sr, i, &value)) {
                return false;
            }
            put(w, dst, i, value);
        }
    } else {
        /* A warp within a row has invariant Y and Z and linear X. */
        if (!special(s, sr, 0, &value)) {
            return false;
        }
        if (sr == 0 || sr == 0x21) {
            FOR_LANES(i, mask) {
                put(w, dst, i, value + i);
            }
        } else {
            broadcast(w, dst, mask, value);
        }
    }
    if (wide) {
        broadcast(w, dst + 1, mask, value >> 32);
    }
    return true;
}

static bool warp_move(B200* s, Warp* w, uint32_t mask, const SassInsn* insn) {
    if (insn->form == 4 || insn->form == 6) {
        broadcast(w, insn->dst, mask, source_b(w, insn, 0));
    } else {
        FOR_LANES(i, mask) {
            put(w, insn->dst, i, source_b(w, insn, i));
        }
    }
    return true;
}

static bool warp_half_add(B200* s, Warp* w, uint32_t mask, const SassInsn* insn) {
    unsigned ra = insn->a;
    uint64_t x = insn->lo, y = insn->hi;
    FOR_LANES(i, mask) {
        uint32_t a = reg(w, ra, i), b = source_b(w, insn, i);
        unsigned sa = extract64(y, 10, 2), sb = extract64(x, 60, 2);
        if (sb != 1) {
            b = b200_widen_half(b >> (sb == 3 ? 16 : 0), &s->fp);
        }
        b = fp_operand(b, fp_b_flags(x));
        if (ra == 255 && float32_is_normal(b)) {
            put(w, insn->dst, i, b); /* HADD2.F32 with a zero addend is a conversion. */
            continue;
        }
        if (sa != 1) {
            a = b200_widen_half(a >> (sa == 3 ? 16 : 0), &s->fp);
        }
        put(w, insn->dst, i, float32_add(fp_operand(a, y >> 8), b, &s->fp));
    }
    return true;
}

/* Keep a constant opcode in each hot handler so the compiler can
 * specialize the arithmetic. Use the same list to populate dispatch. */
#define WARP_OPS(X)        \
    X(IADD3, INTEGER)      \
    X(LEA, INTEGER)        \
    X(LOP3, INTEGER)       \
    X(DP4A, INTEGER)       \
    X(DP2A, INTEGER)       \
    X(SEL, INTEGER)        \
    X(PRMT, INTEGER)       \
    X(SHF, INTEGER)        \
    X(IMAD, INTEGER)       \
    X(IMAD_WIDE, MULTIPLY) \
    X(IMAD_HI, MULTIPLY)   \
    X(FADD, FLOAT)         \
    X(FMUL, FLOAT)         \
    X(FFMA, FLOAT)         \
    X(FHADD, FLOAT)        \
    X(FHFMA, FLOAT)        \
    X(LDC, CONSTANT)       \
    X(LDS, MEMORY)         \
    X(STS, MEMORY)         \
    X(LDG, MEMORY)         \
    X(STG, MEMORY)

#define INTEGER(op) integer_warp(w, mask, insn, op)
#define MULTIPLY(op) multiply_warp(s, w, mask, insn, op)
#define FLOAT(op) float_warp(s, w, mask, insn, op)
#define CONSTANT(op) b200_constant(s, w, mask, false)
#define MEMORY(op) b200_memory(s, w, mask, op)
#define DEFINE_WARP(name, fn)                                                        \
    static bool warp_##name(B200* s, Warp* w, uint32_t mask, const SassInsn* insn) { \
        return fn(OP_##name);                                                        \
    }
WARP_OPS(DEFINE_WARP)
#undef DEFINE_WARP
#undef INTEGER
#undef MULTIPLY
#undef FLOAT
#undef CONSTANT
#undef MEMORY

WarpOp* b200_warp_op(SassOp op) {
    static WarpOp* const handlers[OP_COUNT] = {
#define REGISTER_WARP(name, fn) [OP_##name] = warp_##name,
        WARP_OPS(REGISTER_WARP)
#undef REGISTER_WARP
#undef WARP_OPS
            [OP_LEAHI] = warp_LEA,
        [OP_LEASX] = warp_LEA,
        [OP_ISETP] = warp_compare,
        [OP_S2R] = warp_special,
        [OP_CS2R] = warp_special,
        [OP_MOV] = warp_move,
        [OP_HADD_F32] = warp_half_add,
    };
    return handlers[op];
}

/* Packed FP32 operands may be ordered, swapped, or scalar broadcasts. */
static uint32_t pair_element(Warp* w, unsigned r, unsigned lane, unsigned mode, unsigned j,
                             bool via_uniform) {
    if (mode != 2 && r != 255) {
        r += mode ^ j;
    }
    return via_uniform ? uniform(w, r) : reg(w, r, lane);
}

/* UE8M0 represents magnitudes 2^-127 through 2^127. The minimum
 * is itself a subnormal FP32 value, and code 255 is reserved for NaN. */
static uint8_t pack_scale(float32 value, bool upward, bool saturate) {
    unsigned mag = float32_abs(value);
    unsigned exp = mag >> 23;
    if (upward && mag > 0x00400000 && exp < 255 && (mag & 0x7fffff)) {
        exp++;
    }
    return saturate && exp == 255 && !float32_is_any_nan(value) ? 254 : exp;
}

static bfloat16 unpack_scale(uint8_t code) {
    return code == 255 ? 0x7fff : code ? code << 7
                                       : 0x0040;
}

/* MUFU uses the same arithmetic for scalar and narrow inputs.
 * The two seed operations RCP64H and RSQ64H have separate semantics. */
static float32 special_math(SassOp op, float32 b, float_status* fp) {
    switch (op) {
    case OP_SQRT:
        return float32_sqrt(b, fp);
    case OP_SIN:
    case OP_COS:
        return trig(b, op == OP_COS);
    case OP_LG2:
        return float32_log2(b, fp);
    case OP_RCP:
        return float32_div(float32_one, b, fp);
    case OP_RSQ:
        return float32_div(float32_one, float32_sqrt(b, fp), fp);
    case OP_TANH: {
        float arg;
        memcpy(&arg, &b, sizeof(arg));
        arg = tanhf(arg);
        memcpy(&b, &arg, sizeof(b));
        return b;
    }
    case OP_EX2: {
        /* Evaluate the approximation in double precision. SoftFloat
         * handles exceptional inputs and the final FP32 rounding. */
        if (!float32_is_zero_or_normal(b)) {
            return float32_exp2(b, fp);
        }
        float arg;
        memcpy(&arg, &b, sizeof(arg));
        if (arg >= 128) {
            return float32_infinity;
        }
        if (arg <= -150) {
            return float32_zero;
        }
        double result = exp2(arg);
        float64 bits;
        memcpy(&bits, &result, sizeof(bits));
        return float64_to_float32(bits, fp);
    }
    default:
        g_assert_not_reached();
    }
}

/* QADD4, QMUL4 and QFMA4 have a different format numbering from
 * Tensor Core descriptors. The decoder admits only defined pairs. */
static float32 quad_element(uint32_t word, unsigned i, unsigned format,
                            unsigned select, float_status* fp) {
    static const uint8_t types[] = {
        [0] = E5M2,
        [1] = E4M3,
        [3] = E3M2,
        [4] = E2M3,
        [5] = E2M1,
    };
    uint8_t value = word >> (i * (select == 6 ? 4 : 8));
    if (format == 7) {
        return (uint32_t)unpack_scale(value) << 16;
    }
    return b200_expand_float(value, types[format], fp);
}

static uint32_t quad_arithmetic(B200* s, const SassInsn* insn, uint32_t a, uint32_t b, uint32_t c) {
    uint64_t x = insn->lo, y = insn->hi;
    unsigned dst = y & (1 << 24) ? E4M3 : E5M2;
    unsigned fmt = dst == E4M3 ? FLOAT8_E4M3 : FLOAT8_E5M2;
    bool saturate = y & (1 << 26);
    /* Preserve a sticky bit until the single final rounding to FP8. */
    float_status fp = s->fp;
    set_float_rounding_mode(float_round_to_odd, &fp);
    uint32_t result = 0;
    for (unsigned i = 0; i < 4; ++i) {
        float32 lhs = quad_element(a, i, extract64(y, 13, 3), extract64(y, 10, 3), &fp);
        float32 v;
        if (insn->op == OP_QADD4) {
            float32 rhs = b200_expand_float(c >> (8 * i), dst, &fp);
            v = y & (1 << 20) ? float32_sub(lhs, rhs, &fp) : float32_add(lhs, rhs, &fp);
        } else {
            float32 rhs = quad_element(b, i, extract64(y, 16, 3), extract64(x, 59, 3), &fp);
            if (insn->op == OP_QMUL4) {
                v = float32_mul(lhs, rhs, &fp);
            } else {
                float32 addend = b200_expand_float(c >> (8 * i), dst, &fp);
                v = float32_muladd(lhs, rhs, addend, 0, &fp);
            }
        }
        uint8_t out = float32_is_any_nan(v) ? 0x7f : float32_to_float8(v, fmt, 0, saturate, &s->fp);
        result |= (uint32_t)out << (8 * i);
    }
    return result;
}

bool b200_scalar(B200* s, Warp* w, uint32_t mask, const SassInsn* insn) {
    SassOp op = insn->op;
    uint64_t x = insn->lo, y = insn->hi;
    unsigned dst = insn->dst, ra = insn->a, rb = insn->b, rc = insn->c;
    unsigned form = insn->form;
    unsigned pc = extract64(y, 23, 4);
    uint32_t carry = pred(w, pc);
    uint32_t outp = 0, oute = 0;
    /* These operations do not consume lane predicates. RZ, immediate
     * and uniform sources give the same result for all active lanes. */
    bool splat = (op == OP_HFMA2 || op == OP_BFMA2) &&
                 ra == 255 && rc == 255 && (form != 1 || rb == 255);
    FOR_LANES(i, splat ? 1u : mask) {
        uint32_t bit = 1u << i;
        uint32_t a = reg(w, ra, i), c = reg(w, rc, i);
        uint32_t b = source_b(w, insn, i);
        uint32_t v;
        switch (op) {
        case OP_P2R: {
            unsigned shift = extract64(y, 12, 2) * 8;
            uint32_t bits = 0;
            for (unsigned j = 0; j < 7; j++) {
                bits |= !!(w->pred[j] & bit) << j;
            }
            v = (a & ~(b << shift)) | ((bits & b) << shift);
            break;
        }
        case OP_R2P:
            a >>= extract64(y, 12, 2) * 8;
            for (unsigned j = 0; j < 7; j++) {
                if (b & (1u << j)) {
                    set_pred(w, j, bit, (a & (1u << j)) ? bit : 0);
                }
            }
            continue;
        case OP_VIADDMNMX:
            if (bc_swapped(form)) {
                uint32_t limit = b;
                b = y & 0x800 ? -c : c;
                c = limit;
            } else if (form != 4 && (x >> 63)) {
                b = -b;
            }
            v = y & 0x200 ? minmax16(a, b, c, y & 0x100, !(carry & bit)) : minmax(a + b, c, y & 0x100, !(carry & bit));
            if ((y & 0x1000) && (int32_t)v < 0) {
                v = 0;
            }
            break;
        case OP_FMNMX:
        case OP_FMNMX3:
        case OP_FSET:
        case OP_FSETP: {
            float_status fp = fp_control(s, y);
            a = fp_operand(a, y >> 8);
            b = fp_src_b(b, insn);
            if (op != OP_FSETP && op != OP_FSET) {
                int flags = (y & 0x20000 ? 0 : float_minmax_isnum) |
                            (carry & bit ? float_minmax_ismin : 0);
                v = float32_minmax(a, b, &fp, flags);
                if ((y & 0x20000) && float32_is_any_nan(v)) {
                    v = 0x7fffffff;
                }
                if (op == OP_FMNMX3) {
                    v = float32_minmax(v, fp_operand(c, fp_c_flags(y)), &fp, flags);
                }
                break;
            }
            bool yes = fp_test(y, float32_compare_quiet(a, b, &fp));
            if (op == OP_FSET) {
                v = combine_pred(extract64(y, 10, 2), yes, !!(carry & bit)) ? float32_one : float32_zero;
                break;
            }
            outp |= yes ? bit : 0;
            continue;
        }
        case OP_FLO:
            v = find_leading(b, y);
            break;
        case OP_POPC:
            v = ctpop32(b);
            break;
        case OP_PLOP_SIGN: {
            unsigned index = (a >> 31) * 4 + (b >> 31) * 2 + (c >> 31);
            outp |= (y >> (8 + index)) & 1 ? bit : 0;
            oute |= (dst >> index) & 1 ? bit : 0;
            continue;
        }
        case OP_VIADD:
            if (y & 0x200) {
                /* Add the two halfwords without a carry between them. */
                v = (a & 0xffff0000) + (b & 0xffff0000) + (uint16_t)(a + b);
            } else {
                v = a + (form != 4 && (x >> 63) ? -b : b);
            }
            break;
        case OP_VIMNMX:
        case OP_VIMNMX3: {
            bool maximum = !(carry & bit);
            v = y & 0x200 ? minmax16(a, 0, b, y & 0x100, maximum) : minmax(a, b, y & 0x100, maximum);
            if (op == OP_VIMNMX3) {
                v = y & 0x200 ? minmax16(v, 0, c, y & 0x100, maximum) : minmax(v, c, y & 0x100, maximum);
            }
            if ((y & 0x1000) && (int32_t)v < 0) {
                v = 0;
            }
            break;
        }
        case OP_QADD4:
        case OP_QMUL4:
        case OP_QFMA4:
            v = quad_arithmetic(s, insn, a, b, c);
            break;
        case OP_I2I:
            v = saturate_field(b, y & 0x2000 ? 16 : 8, y & 0x1000);
            break;
        case OP_I2IP:
        case OP_F2IP: {
            static const uint8_t widths[] = {8, 16, 2, 4};
            unsigned width = 8;
            bool sign = y & 0x1000;
            if (op == OP_I2IP) {
                width = widths[extract64(y, 13, 2)];
            } else { /* F2IP.F32.NTZ */
                float_status fp = s->fp;
                set_float_rounding_mode(extract64(y, 14, 2), &fp);
                a = float32_is_any_nan(a) ? 0 : float32_to_int32(a, &fp);
                b = float32_is_any_nan(b) ? 0 : float32_to_int32(b, &fp);
            }
            if (width == 8 && (y & 0x100)) { /* C.H1 */
                c >>= 16;
            }
            /* Append A then B. Two shifts also discard C for 16-bit fields. */
            v = (c << width) | saturate_field(a, width, sign);
            v = (v << width) | saturate_field(b, width, sign);
            break;
        }
        case OP_IABS:
            v = (int32_t)b < 0 ? -b : b;
            break;
        case OP_BREV:
            v = revbit32(b);
            break;
        case OP_BMSK:
            v = bit_mask(a, b);
            break;
        case OP_VABSDIFF: {
            if (form == 2) {
                uint32_t addend = b;
                b = c;
                c = addend;
            }
            bool lt = y & 0x200 ? (int32_t)a < (int32_t)b : a < b;
            v = (lt ? b - a : a - b) + c;
            break;
        }
        case OP_SGXT:
            v = extend_bits(a, b, y);
            break;
        case OP_TF32:
            v = pack_tf32(b, y);
            break;
        case OP_PACK_SCALE: {
            bool upward = !(y & 0x8000), saturate = y & 0x2000;
            if (y & 0x200) {
                a = b & 0xffff0000;
                b <<= 16;
            }
            v = (c << 16) | (pack_scale(a, upward, saturate) << 8) |
                pack_scale(b, upward, saturate);
            break;
        }
        case OP_UNPACK_SCALE:
            v = ((uint32_t)unpack_scale(b >> 8) << 16) | unpack_scale(b);
            break;
        case OP_QUANTIZE: {
            unsigned mode = extract64(y, 21, 3);
            unsigned type = mode == 1 ? E2M1 : mode == 3 ? (y & 0x1000 ? E3M2 : E2M3)
                                                         : (y & 0x1000 ? E4M3 : E5M2);
            unsigned width = type == E2M1 ? 4 : 8;
            bool relu = y & 0x800;
            if (y & 0x200) {
                a = b200_widen_half(b >> 16, &s->fp);
                b = b200_widen_half(b, &s->fp);
            }
            v = b200_quantize_float(b, type, relu, &s->fp);
            v |= b200_quantize_float(a, type, relu, &s->fp) << width;
            v |= c << (2 * width);
            break;
        }
        case OP_DEQUANTIZE: {
            /* E2M1 has four pairs per word, FP6 and FP8 have two. */
            b >>= ((y >> 24) & 1) * 16 + ((y >> 8) & 1) * 8;
            unsigned mode = extract64(y, 9, 2);
            unsigned type = y & 0x40000 ? (mode == 1 ? E2M1 : mode == 2 ? E2M3
                                                                        : E3M2)
                                        : (mode == 2 ? E5M2 : E4M3);
            unsigned width = type == E2M1 ? 4 : 8;
            float32 lo = b200_expand_float(b, type, &s->fp);
            float32 hi = b200_expand_float(b >> width, type, &s->fp);
            v = pack_half(lo, y & 0x800, &s->fp) |
                (uint32_t)pack_half(hi, y & 0x800, &s->fp) << 16;
            break;
        }
        case OP_PACK: {
            float_status fp = s->fp;
            if (y & 0x18000) {
                set_float_rounding_mode(float_round_to_zero, &fp);
            }
            v = (uint32_t)pack_half(a, y, &fp) << 16;
            v |= pack_half(b, y, &fp);
            break;
        }
        case OP_SQRT:
        case OP_TANH:
        case OP_EX2:
        case OP_LG2:
        case OP_RCP:
        case OP_RSQ:
        case OP_SIN:
        case OP_COS: {
            unsigned kind = extract64(y, 8, 2);
            if (kind) {
                b = b200_half(b >> (x & (UINT64_C(1) << 60) ? 16 : 0), kind == 2, &s->fp);
            }
            v = special_math(op, fp_src_b(b, insn), &s->fp);
            if (kind) {
                v = pack_half(v, kind == 2 ? 0x1000 : 0, &s->fp);
            }
            break;
        }
        case OP_HADD2:
        case OP_BADD2:
        case OP_BMUL2:
        case OP_VHMNMX:
        case OP_HSET2:
        case OP_HSETP:
        case OP_HMUL2:
        case OP_HMNMX2: {
            unsigned sa = extract64(y, 10, 2), sb = extract64(x, 60, 2);
            if (sa == 1 || (form != 2 && form != 4 && sb == 1)) {
                return unsupported(s);
            }
            /* XORSIGN uses the signs after broadcast but before taking
             * the absolute values for the magnitude comparison. */
            bool xor_sign = op == OP_HMNMX2 && (y & (1u << 18));
            a = half_pair(a, sa, xor_sign ? 0 : y >> 8);
            if (form != 2 && form != 4) {
                b = half_pair(b, sb, xor_sign ? 0 : fp_b_flags(x));
            }
            if (op == OP_VHMNMX) {
                unsigned sc = extract64(y, 12, 2);
                if (sc == 1) {
                    return unsupported(s);
                }
                c = half_pair(c, sc, (y >> 20 & 1) | (y >> 18 & 2));
            }
            float_status fp = fp_control(s, y);
            if (op == OP_HSETP || op == OP_HSET2) {
                FloatRelation low, high;
                if (y & 2) {
                    low = bfloat16_compare_quiet(a, b, &fp);
                    high = bfloat16_compare_quiet(a >> 16, b >> 16, &fp);
                } else {
                    low = float16_compare_quiet(a, b, &fp);
                    high = float16_compare_quiet(a >> 16, b >> 16, &fp);
                }
                if (op == OP_HSET2) {
                    /* Combine both comparisons with the same predicate.
                     * BF selects floating 1.0 instead of an integer mask. */
                    unsigned pass = fp_test(y, low) | (fp_test(y, high) << 1);
                    pass = combine_pred(extract64(y, 5, 2), pass, carry & bit ? 3 : 0);
                    uint32_t yes = y & 0x80 ? (y & 2 ? 0x3f80 : 0x3c00) : 0xffff;
                    v = (pass & 1 ? yes : 0) | (pass & 2 ? yes << 16 : 0);
                    break;
                }
                outp |= fp_test(y, low) ? bit : 0;
                oute |= fp_test(y, high) ? bit : 0;
                continue;
            }
            v = 0;
            for (unsigned j = 0; j < 32; j += 16) {
                float16 l = a >> j, r = b >> j;
                uint16_t h;
                switch (op) {
                case OP_HADD2:
                    h = saturate_half(float16_add(l, r, &fp), y);
                    break;
                case OP_HMUL2:
                    h = saturate_half(float16_mul(l, r, &fp), y);
                    break;
                case OP_BADD2:
                    h = bfloat16_add(l, r, &fp);
                    break;
                case OP_BMUL2:
                    h = bfloat16_mul(l, r, &fp);
                    break;
                default: {
                    bool bf16 = y & (1 << 21);
                    uint16_t sign = 0;
                    if (xor_sign) {
                        sign = (l ^ r) & 0x8000;
                        l &= 0x7fff;
                        r &= 0x7fff;
                    }
                    int flags = (y & 0x20000 ? 0 : float_minmax_isnumber) |
                                (carry & bit ? float_minmax_ismin : 0);
                    h = bf16 ? bfloat16_minmax(l, r, &fp, flags) : float16_minmax(l, r, &fp, flags);
                    if (op == OP_VHMNMX) {
                        h = bf16 ? bfloat16_minmax(h, c >> j, &fp, flags) : float16_minmax(h, c >> j, &fp, flags);
                    }
                    if (bf16 ? bfloat16_is_any_nan(h) : float16_is_any_nan(h)) {
                        h = 0x7fff;
                    } else {
                        h |= sign;
                    }
                    break;
                }
                }
                v |= (uint32_t)h << j;
            }
            break;
        }
        case OP_BFMA2:
        case OP_HFMA2: {
            unsigned sa = extract64(y, 10, 2);
            unsigned sb = form == 1 || form == 6 ? extract64(x, 60, 2) : 0;
            unsigned sc = extract64(y, 17, 2);
            if (sa == 1 || sb == 1 || sc == 1 || (y & (1u << 22))) {
                return unsupported(s);
            }
            a = half_pair(a, sa, y >> 8);
            c = half_pair(c, sc, (y >> 20 & 1) | (y >> 18 & 2));
            if (form == 2) {
                b = c;
                c = x >> 32;
            } else if (form == 1 || form == 6) {
                b = half_pair(b, sb, fp_b_flags(x));
            }
            /* HFMA2.OOB sets both bits 12 and 16, with no FTZ. */
            float_status fp = y & 0x1000 ? s->fp : fp_control(s, y);
            v = 0;
            for (unsigned j = 0; j < 32; j += 16) {
                uint16_t l = a >> j, r = b >> j, add = c >> j;
                uint16_t h;
                bool bf16 = op == OP_BFMA2;
                uint16_t oob = bf16 ? B200_OOB_BF16 : B200_OOB_F16;
                if ((y & 0x1000) && (l == oob || r == oob || add == oob)) {
                    h = 0;
                } else {
                    h = bf16 ? bfloat16_muladd(l, r, add, 0, &fp) : saturate_half(float16_muladd(l, r, add, 0, &fp), y);
                    if (y & 0x8000) {
                        bool nan = bf16 ? bfloat16_is_any_nan(h) : float16_is_any_nan(h);
                        h = nan ? 0x7fff : h & 0x8000 ? 0
                                                      : h;
                    }
                }
                v |= (uint32_t)h << j;
            }
            break;
        }
        case OP_FADD2:
        case OP_FMUL2:
        case OP_FFMA2: {
            bool fused = op == OP_FFMA2;
            /* The addend can occupy either B or C. Selectors follow
             * its arithmetic role, sign modifiers follow the slot. */
            bool swapped = fused && bc_swapped(form);
            unsigned sa = extract64(y, 17, 2);
            unsigned sb = extract64(y, op == OP_FADD2 || swapped ? 20 : 23, 2);
            unsigned sc = extract64(y, swapped ? 23 : 20, 2);
            bool immediate = b_is_immediate(form);
            bool via_uniform = b_is_uniform(form);
            if (dst >= 254 || sa == 3 || sb == 3 || (immediate && sb != 2) ||
                (sa != 2 && ra == 254) || (sb != 2 && rb == 254) ||
                (fused && (sc == 3 || (sc != 2 && rc == 254)))) {
                return unsupported(s);
            }
            float_status fp = fp_control(s, y);
            set_float_rounding_mode(extract64(y, 14, 2), &fp);
            uint32_t result[2];
            for (unsigned j = 0; j < 2; j++) {
                uint32_t u = fp_operand(pair_element(w, ra, i, sa, j, false), y >> 8);
                uint32_t v = immediate ? b : fp_operand(pair_element(w, rb, i, sb, j, via_uniform), fp_b_flags(x));
                /* .NP toggles just the high component, independently
                 * of the ordinary negation applied to both words. */
                uint32_t neg_add = j && (y & (1u << 22)) ? 0x80000000 : 0;
                if (j && (y & (1u << 19))) {
                    u ^= 0x80000000;
                }
                if (fused) {
                    uint32_t z = fp_operand(pair_element(w, rc, i, sc, j, false), fp_c_flags(y));
                    uint32_t addend = (swapped ? v : z) ^ neg_add;
                    result[j] = float32_muladd(u, swapped ? z : v, addend, 0, &fp);
                } else if (op == OP_FADD2) {
                    result[j] = float32_add(u, v ^ neg_add, &fp);
                } else {
                    result[j] = float32_mul(u, v, &fp);
                }
            }
            v = result[0];
            put(w, dst + 1, i, result[1]);
            break;
        }
        case OP_RCP64H:
        case OP_RSQ64H: {
            /* The compiler refines this high-word seed using DFMAs. */
            float_status fp = s->fp;
            set_flush_inputs_to_zero(true, &fp);
            set_flush_to_zero(true, &fp);
            uint64_t operand = (uint64_t)fp_src_b(b, insn) << 32;
            if (op == OP_RSQ64H) {
                operand = float64_sqrt(operand, &fp);
            }
            v = float64_div(float64_one, operand, &fp) >> 32;
            break;
        }
        case OP_ASHR:
            v = (int32_t)c >> MIN(b, 31u);
            break;
        case OP_SHF64:
        case OP_SHF64HI:
            v = shift64(a, form == 2 ? c : b, form == 2 ? b : c, op == OP_SHF64HI,
                        !(y & 0x200));
            break;
        default:
            return unsupported(s);
        }
        if (splat) {
            broadcast(w, dst, mask, v);
        } else {
            put(w, dst, i, v);
        }
    }
    if (op == OP_FSETP || op == OP_HSETP) {
        compare_pred(w, insn, mask, outp, op == OP_FSETP ? ~outp : oute, carry);
    } else if (op == OP_PLOP_SIGN) {
        set_pred(w, extract64(y, 17, 3), mask, outp);
        set_pred(w, extract64(y, 20, 3), mask, oute);
    }
    return true;
}
