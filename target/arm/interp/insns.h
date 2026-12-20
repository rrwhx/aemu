#ifndef AEMU_ARM_INTERP_INSNS_H
#define AEMU_ARM_INTERP_INSNS_H

#include "exec/gpr.h"
#include "cpu.h"
#include "exec/insn-ops.h"
#include <string.h>

typedef struct DisasContext {
    CPUState* cpu;
    DecodedInsn* fill;
    uint64_t next_pc;
    uint32_t insn;
    unsigned btype;
    bool trap_fp;
    bool exception_taken, preserve_btype;
} DisasContext;

#include "trans_a64.h"

/* The A64 decoder offers overlapping candidates in priority order. Only
 * the first candidate can fill this slot. A declined replay is skipped. */
static inline bool dispatch_decoded(DisasContext* ctx, DecodedInsnReplay replay,
                                    const void* args, size_t size) {
    DecodedInsn* slot = ctx->fill;
    if (slot) {
        ctx->fill = NULL;
        if (decoded_insn_tried(slot, ctx->insn, replay)) {
            return false;
        }
    }
    bool handled = replay(ctx, args);
    if (slot && handled && !ctx->trap_fp && !ctx->exception_taken) {
        decoded_insn_fill(slot, ctx->insn, replay, args, size);
    }
    return handled;
}

#define A64_HANDLER(name)                                                         \
    static inline bool run_##name(DisasContext* ctx, arg_##name* p);              \
    DECODE_REPLAY(replay_##name, arg_##name, run_##name)                          \
    bool trans_##name(DisasContext* ctx, arg_##name* p) {                         \
        _Static_assert(sizeof(*p) <= DECODE_CACHE_OPERAND_BYTES, "A64 operands"); \
        return dispatch_decoded(ctx, replay_##name, sizeof(*p) ? p : NULL,        \
                                sizeof(*p));                                      \
    }                                                                             \
    static inline bool run_##name(DisasContext* ctx, arg_##name* p)

#define TRANS(name, expr) \
    A64_HANDLER(name) {   \
        (void)ctx;        \
        (void)p;          \
        return (expr);    \
    }

#define N_FLAG (1ULL << 31)
#define Z_FLAG (1ULL << 30)
#define C_FLAG (1ULL << 29)
#define V_FLAG (1ULL << 28)
#define NZCV (N_FLAG | Z_FLAG | C_FLAG | V_FLAG)

#define dc_isar_feature(name, ctx) cpu_isar_feature(name, cpu_env((ctx)->cpu))

static inline uint64_t ones(unsigned bits) {
    /* Shift-and-insert instructions can preserve an empty field. */
    return bits == 64 ? UINT64_MAX : (UINT64_C(1) << bits) - 1;
}

static inline bool a64_decode_logical_mask(unsigned dbm, unsigned bits, uint64_t* mask) {
    unsigned imms = dbm & 63, immr = (dbm >> 6) & 63;
    unsigned pattern = ((dbm >> 12) << 6) | (~imms & 63);
    if (pattern < 2) {
        return false;
    }
    unsigned size = 1U << (31 - __builtin_clz(pattern));
    unsigned count = (imms & (size - 1)) + 1;
    if (count == size || size > bits) {
        return false;
    }
    unsigned rotate = immr & (size - 1);
    uint64_t imm = ones(count);
    if (rotate) {
        imm = ((imm >> rotate) | (imm << (size - rotate))) & ones(size);
    }
    for (unsigned width = size; width < bits; width *= 2) {
        imm |= imm << width;
    }
    *mask = imm;
    return true;
}

/* Register 31 names SP for address bases and selected arithmetic operands.
 * Everywhere else it reads as zero and discards writes. */
static inline uint64_t reg_sp(const CPUArchState* a, unsigned r) {
    return interp_gpr_read(a->x, r);
}

static inline uint64_t reg(const CPUArchState* a, unsigned r) {
    return r == 31 ? 0 : reg_sp(a, r);
}

static inline void putreg_sp(CPUArchState* a, unsigned r, uint64_t value, unsigned bits) {
    interp_gpr_write(a->x, r, bits == 32 ? (uint32_t)value : value);
}

static inline void putreg(CPUArchState* a, unsigned r, uint64_t value, unsigned bits) {
    if (r != 31) {
        putreg_sp(a, r, value, bits);
    }
}

static inline uint64_t get_nzcv(const CPUArchState* a) {
    return a->pstate & NZCV;
}

static inline void update_nzcv(CPUArchState* a, uint64_t mask, uint64_t flags) {
    a->pstate = (a->pstate & ~mask) | (flags & mask);
}

static inline void set_nzcv(CPUArchState* a, uint64_t flags) {
    update_nzcv(a, NZCV, flags);
}

/* Vn aliases the low 128 bits of Zn. A destination may also be an input.
 * The instruction decides which lanes to preserve or clear. */
static inline const uint64_t* vreg(const CPUArchState* a, unsigned r) {
    return a->v[r];
}

static inline uint64_t* vreg_dest(CPUArchState* a, unsigned r) {
    return a->v[r];
}

static inline const uint64_t* preg(const CPUArchState* a, unsigned r) {
    return a->sve_p[r];
}

static inline uint64_t* preg_dest(CPUArchState* a, unsigned r) {
    return a->sve_p[r];
}

static inline uint64_t lane(const uint64_t v[2], unsigned n, unsigned bits) {
    unsigned pos = n * bits;
    return (v[pos / 64] >> (pos % 64)) & ones(bits);
}

static inline void set_lane(uint64_t v[2], unsigned n, unsigned bits, uint64_t x) {
    unsigned word = n * bits / 64, shift = n * bits % 64;
    uint64_t mask = ones(bits) << shift;
    v[word] = (v[word] & ~mask) | (x << shift & mask);
}

static inline void a64_clear_v_upper(CPUArchState* a, uint64_t* v) {
    unsigned vl = a64_vector_length(a);
    if (vl > 16) {
        memset(v + 2, 0, vl - 16);
    }
}

static inline void a64_write_v(CPUArchState* a, unsigned r, uint64_t low, uint64_t high) {
    uint64_t* dst = vreg_dest(a, r);
    dst[0] = low;
    dst[1] = high;
    a64_clear_v_upper(a, dst);
}

static inline int64_t sext(uint64_t v, unsigned bits) {
    return insn_sext(v, bits);
}

static inline uint64_t aarch64_int_dot_product(uint64_t n, uint64_t m, unsigned terms,
                                               unsigned bits, bool unsigned_n, bool unsigned_m) {
    uint64_t mask = ones(bits), sum = 0;
    for (unsigned i = 0; i < terms; i++) {
        uint64_t x = n & mask, y = m & mask;
        int64_t left = unsigned_n ? (int64_t)x : sext(x, bits);
        int64_t right = unsigned_m ? (int64_t)y : sext(y, bits);
        sum += left * right;
        n >>= bits;
        m >>= bits;
    }
    return sum;
}

static inline uint64_t aarch64_int_minmax(uint64_t n, uint64_t m, unsigned bits,
                                          bool uns, bool minimum) {
    bool less = uns ? n < m : sext(n, bits) < sext(m, bits);
    return less == minimum ? n : m;
}

static inline uint64_t aarch64_saturate(CPUArchState* a, __int128 value, unsigned bits, bool uns) {
    __int128 top = (__int128)1 << (bits - !uns);
    __int128 bottom = uns ? 0 : -top;
    if (value >= top || value < bottom) {
        if (a) {
            a->fpsr |= 1U << 27;
        }
        return value < bottom ? (uint64_t)bottom : (uint64_t)(top - 1);
    }
    return value;
}

static inline uint64_t aarch64_saturating_mul_high(CPUArchState* a, int64_t n, int64_t m,
                                                   int64_t acc, unsigned bits,
                                                   bool round, bool subtract) {
    __int128 scale = (__int128)1 << (bits - 1);
    __int128 product = (__int128)n * m;
    __int128 sum = acc * scale + (subtract ? -product : product);
    sum += round ? scale / 2 : 0;
    return aarch64_saturate(a, sum >> (bits - 1), bits, false);
}

uint64_t aarch64_int_shift(CPUArchState* a, __int128 value, int64_t amount,
                           unsigned bits, bool uns, bool round, bool saturate);

typedef enum A64NarrowMode {
    A64_NARROW_WRAP,
    A64_NARROW_SIGNED,
    A64_NARROW_UNSIGNED,
    A64_NARROW_SIGNED_TO_UNSIGNED,
} A64NarrowMode;

uint64_t aarch64_narrow_lane(uint64_t input, unsigned src_bits, unsigned dst_bits,
                             unsigned shift, bool round, A64NarrowMode mode);
void a64_aes_round(uint64_t d[2], const uint64_t key[2], bool inverse, bool mix);
void a64_sm4_round(uint64_t d[2], const uint64_t n[2], const uint64_t m[2], bool keys);
void aarch64_int_dot(uint64_t* dst, const uint64_t* n, const uint64_t* m,
                     unsigned bytes, unsigned bits, unsigned terms, int index,
                     bool unsigned_n, bool unsigned_m);
void aarch64_luti(uint64_t* dst, const uint64_t* table, const uint64_t* table_high,
                  const uint64_t* indices, unsigned bits, unsigned entry_bits, unsigned index_bits,
                  unsigned count, unsigned index);

static inline bool aarch64_complex_subtract(unsigned rotation, bool imaginary) {
    return ((rotation & 2) != 0) ^ ((rotation & 1) && !imaginary);
}

static inline bool condition(const CPUArchState* env, unsigned cond) {
    uint64_t flags = get_nzcv(env);
    bool negative = flags & N_FLAG, zero = flags & Z_FLAG;
    bool carry = flags & C_FLAG, overflow = flags & V_FLAG;
    bool result;
    switch (cond >> 1) {
    case 0:
        result = zero;
        break;
    case 1:
        result = carry;
        break;
    case 2:
        result = negative;
        break;
    case 3:
        result = overflow;
        break;
    case 4:
        result = carry && !zero;
        break;
    case 5:
        result = negative == overflow;
        break;
    case 6:
        result = negative == overflow && !zero;
        break;
    default:
        return true;
    }
    return result ^ (cond & 1);
}

/* Check allocation before reporting a disabled FP/AdvSIMD access. */
static inline bool fp_traps(DisasContext* ctx) {
    if (INTERP_USER_ONLY) {
        return false;
    }
    unsigned fpen = cpu_env(ctx->cpu)->cpacr >> 20 & 3;
    ctx->trap_fp = !(fpen & 1) || (fpen != 3 && !(cpu_env(ctx->cpu)->pstate & 12));
    return ctx->trap_fp;
}

uint64_t a64_pac_pointer(CPUState* cpu, uint64_t ptr, uint64_t modifier, unsigned key, bool auth);
#ifdef CONFIG_USER_ONLY
bool a64_gcs_sys(DisasContext* ctx, unsigned op, unsigned rt);
void a64_gcs_branch(DisasContext* ctx, uint64_t target, bool link);
#else
static inline void a64_gcs_branch(DisasContext* ctx, uint64_t target, bool link) {
}
#endif
void a64_branch_btype(DisasContext* ctx, unsigned rn, bool link);
bool a64_atomic_normal_memory(CPUState* cpu, uint64_t addr, MMUAccessType access);
bool a64_guarded_page(CPUState* cpu, uint64_t addr);
uint64_t a64_atomic_address(DisasContext* ctx, unsigned rn, int offset,
                            unsigned size, bool store, bool ordered);
void a64_check_sp(CPUState* cpu, unsigned rn);
_Noreturn void a64_user_alignment_fault(CPUState* cpu, uint64_t va);
_Noreturn void a64_alignment_fault(CPUState* cpu, uint64_t va, bool store, bool sp);
bool a64_ordered(DisasContext* ctx, unsigned rn, unsigned rt, int offset,
                 unsigned size, bool load, bool sign, bool ext);
bool a64_execute_sve(CPUState* cpu, uint32_t insn);
bool a64_execute_sme(DisasContext* ctx, uint32_t insn);
bool a64_sme_traps(DisasContext* ctx, unsigned state, bool zt);
bool a64_sme_requires_fa64(uint32_t insn);

typedef struct A64PredicateCounter {
    unsigned bytes;
    unsigned esz;
    bool invert;
} A64PredicateCounter;

A64PredicateCounter a64_read_predicate_counter(const CPUArchState* a, unsigned rn);
void a64_check_vector_store(CPUState* cpu, uint64_t addr, unsigned size);
void a64_load_vector_element(CPUState* cpu, uint64_t* out, unsigned i,
                             unsigned esz, unsigned size, bool sign, uint64_t addr);
void a64_store_vector_element(CPUState* cpu, const uint64_t* src, unsigned i,
                              unsigned esz, unsigned size, uint64_t addr);

static inline bool a64_predicate_active(const uint64_t* p, unsigned byte) {
    return (p[byte / 64] >> (byte % 64)) & 1;
}
#ifdef CONFIG_USER_ONLY
bool a64_user_exclusive(DisasContext* ctx, arg_stxr* p, bool load, bool pair);
#endif

#endif
