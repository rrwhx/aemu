/* AArch64 integer and privileged instruction interpreter. */
#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "exec/stats.h"
#include "qemu/emu-utils.h"
#include "qemu/bitops.h"
#include "exec/interp-runtime.h"
#include "insns.h"
#include "timer.h"
#include "hw/core/interp-machine.h"
#include "linux-user/interp.h"
#include <limits.h>
#include <stdlib.h>
#ifdef CONFIG_USER_ONLY
#include "linux-user/mmap.h"
#include <sys/mman.h>
#endif
#include <sys/random.h>

/* The decoder rejects out-of-range immediate shifts. Register amounts
 * are reduced modulo the operand width by the variable shift handler. */
static inline uint64_t shift(uint64_t value, unsigned op, unsigned amount, unsigned bits) {
    if (!amount) {
        return bits == 32 ? (uint32_t)value : value;
    }
    switch (op) {
    case 0:
        return bits == 32 ? (uint32_t)value << amount : value << amount;
    case 1:
        return bits == 32 ? (uint32_t)value >> amount : value >> amount;
    case 2:
        return bits == 32 ? (int32_t)value >> amount : (int64_t)value >> amount;
    default:
        return insn_ror(value, amount, bits);
    }
}

static uint64_t extend(uint64_t v, unsigned mode) {
    unsigned width = 8 << (mode & 3);
    return mode & 4 ? (uint64_t)sext(v, width) : v & ones(width);
}

static void nz(CPUArchState* a, uint64_t v, unsigned bits) {
    v &= ones(bits);
    set_nzcv(a, (v >> (bits - 1) ? N_FLAG : 0) | (!v ? Z_FLAG : 0));
}

static uint64_t add(CPUArchState* a, uint64_t x, uint64_t y, unsigned carry, unsigned bits, bool flags) {
    uint64_t result = x + y + carry;
    if (bits == 32) {
        x = (uint32_t)x;
        result = (uint32_t)result;
    }
    if (flags) {
        uint64_t sign = UINT64_C(1) << (bits - 1);
        bool carry_out = carry ? result <= x : result < x;
        bool overflow = (~(x ^ y) & (x ^ result) & sign) != 0;
        set_nzcv(a, ((result & sign) ? N_FLAG : 0) |
                        (result == 0 ? Z_FLAG : 0) | (carry_out ? C_FLAG : 0) |
                        (overflow ? V_FLAG : 0));
    }
    return result;
}

static uint64_t logic(CPUArchState* a, uint64_t x, uint64_t y, unsigned op, unsigned bits) {
    switch (op) {
    case 1:
        return x | y;
    case 2:
        return x ^ y;
    case 3:
        nz(a, x & y, bits);
        break;
    }
    return x & y;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
/* Field transforms used by the upstream A64 decodetree formats. */
#define FIELD_TRANSFORM(name, expr)                    \
    static inline int name(DisasContext* ctx, int x) { \
        return (expr);                                 \
    }

FIELD_TRANSFORM(plus_1, x + 1)
FIELD_TRANSFORM(plus_2, x + 2)
FIELD_TRANSFORM(xor_2, x ^ 2)
FIELD_TRANSFORM(times_4, x * 4)
FIELD_TRANSFORM(times_8, x * 8)
FIELD_TRANSFORM(shl_12, x << 12)
FIELD_TRANSFORM(rsub_8, 8 - x)
FIELD_TRANSFORM(rsub_16, 16 - x)
FIELD_TRANSFORM(rsub_32, 32 - x)
FIELD_TRANSFORM(rsub_64, 64 - x)
FIELD_TRANSFORM(scale_by_log2_tag_granule, x * 16)
FIELD_TRANSFORM(uimm_scaled, (x >> 3) << (x & 7))
#undef FIELD_TRANSFORM

/* Keep the full decoder out of the cache-hit loop, including under LTO. */
static bool decode_a64(DisasContext*, uint32_t) __attribute__((noinline));
#include "trans_a64.c.inc"
#pragma GCC diagnostic pop

/* FEAT_MTE at ID_AA64PFR1_EL1.MTE == 1 implements EL0 instructions
 * with allocation tag access disabled. Bits 63:60 are preserved. */
#define A64_ALLOCATION_TAG (UINT64_C(15) << 56)

static bool addsub_tag(DisasContext* ctx, arg_rri_tag* p, bool sub) {
    if (!dc_isar_feature(aa64_mte_insns, ctx)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    int offset = p->uimm6 * 16;
    putreg_sp(a, p->rd, (reg_sp(a, p->rn) + (sub ? -offset : offset)) & ~A64_ALLOCATION_TAG, 64);
    return true;
}

TRANS(ADDG_i, addsub_tag(ctx, p, false))
TRANS(SUBG_i, addsub_tag(ctx, p, true))

static bool subtract_pointers(DisasContext* ctx, arg_rrr* p, bool flags) {
    if (!dc_isar_feature(aa64_mte_insns, ctx)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    uint64_t n = sext(reg_sp(a, p->rn), 56), m = sext(reg_sp(a, p->rm), 56);
    putreg(a, p->rd, add(a, n, ~m, 1, 64, flags), 64);
    return true;
}

TRANS(SUBP, subtract_pointers(ctx, p, false))
TRANS(SUBPS, subtract_pointers(ctx, p, true))

A64_HANDLER(IRG) {
    if (!dc_isar_feature(aa64_mte_insns, ctx)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    putreg_sp(a, p->rd, reg_sp(a, p->rn) & ~A64_ALLOCATION_TAG, 64);
    return true;
}

A64_HANDLER(GMI) {
    if (!dc_isar_feature(aa64_mte_insns, ctx)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned tag = (reg_sp(a, p->rn) >> 56) & 15;
    putreg(a, p->rd, reg(a, p->rm) | (1U << tag), 64);
    return true;
}

static bool pc_relative(DisasContext* ctx, arg_ri* p, bool page) {
    uint64_t pc = cpu_env(ctx->cpu)->pc;
    int64_t off = p->imm;
    uint64_t addr = page ? (pc & ~UINT64_C(4095)) + off * 4096 : pc + off;
    putreg(cpu_env(ctx->cpu), p->rd, addr, 64);
    return true;
}

TRANS(ADR, pc_relative(ctx, p, false))
TRANS(ADRP, pc_relative(ctx, p, true))

static bool addsub_imm(DisasContext* ctx, arg_rri_sf* p, unsigned op) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = 32U << p->sf;
    uint64_t result;
    uint64_t imm = p->imm;
    result = add(a, reg_sp(a, p->rn), op & 2 ? ~imm : imm, op >> 1, bits, op & 1);
    if (!(op & 1)) {
        putreg_sp(a, p->rd, result, bits);
    } else {
        putreg(a, p->rd, result, bits);
    }
    return true;
}

TRANS(ADD_i, addsub_imm(ctx, p, 0))
TRANS(ADDS_i, addsub_imm(ctx, p, 1))
TRANS(SUB_i, addsub_imm(ctx, p, 2))
TRANS(SUBS_i, addsub_imm(ctx, p, 3))

typedef struct A64LogicalImm {
    uint64_t mask;
    unsigned rd, rn, bits, op;
} A64LogicalImm;

static bool apply_logical_imm(DisasContext* ctx, A64LogicalImm* p) {
    CPUArchState* a = cpu_env(ctx->cpu);
    uint64_t result = logic(a, reg(a, p->rn), p->mask, p->op, p->bits);
    if (p->op == 3) {
        putreg(a, p->rd, result, p->bits);
    } else {
        putreg_sp(a, p->rd, result, p->bits);
    }
    return true;
}

DECODE_REPLAY(replay_logical_imm, A64LogicalImm, apply_logical_imm)

static bool decode_logical_imm(DisasContext* ctx, arg_rri_log* p, unsigned op) {
    unsigned bits = 32U << p->sf;
    uint64_t imm;
    if (!a64_decode_logical_mask(p->dbm, bits, &imm)) {
        ctx->fill = NULL;
        return false;
    }
    A64LogicalImm args = {imm, p->rd, p->rn, bits, op};
    _Static_assert(sizeof(args) <= DECODE_CACHE_OPERAND_BYTES, "A64 logical immediate");
    return dispatch_decoded(ctx, replay_logical_imm, &args, sizeof(args));
}

#define LOGICAL_IMM(name, op)                             \
    bool trans_##name(DisasContext* ctx, arg_##name* p) { \
        return decode_logical_imm(ctx, p, op);            \
    }
LOGICAL_IMM(AND_i, 0)
LOGICAL_IMM(ORR_i, 1)
LOGICAL_IMM(EOR_i, 2)
LOGICAL_IMM(ANDS_i, 3)
#undef LOGICAL_IMM

static bool move_wide(DisasContext* ctx, arg_movw* p, unsigned op) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = 32U << p->sf;
    uint64_t result;
    unsigned pos = p->hw * 16;
    uint64_t imm = (uint64_t)p->imm << pos;
    if (op == 3) {
        imm |= reg(a, p->rd) & ~(UINT64_C(0xffff) << pos);
    }
    result = op == 0 ? ~imm : imm;
    putreg(a, p->rd, result, bits);
    return true;
}

TRANS(MOVN, move_wide(ctx, p, 0))
TRANS(MOVZ, move_wide(ctx, p, 2))
TRANS(MOVK, move_wide(ctx, p, 3))

static bool bitfield(DisasContext* ctx, arg_bitfield* p, unsigned op) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = 32U << p->sf;
    uint64_t x = reg(a, p->rn);
    uint64_t result;
    unsigned pos = p->imms < p->immr ? bits - p->immr : 0;
    unsigned width = p->imms < p->immr ? p->imms + 1 : p->imms - p->immr + 1;
    uint64_t field = (p->imms < p->immr ? x : x >> p->immr) & ones(width);
    result = (op == 0 ? (uint64_t)sext(field, width) : field) << pos;
    if (op == 1) {
        result |= reg(a, p->rd) & ~(ones(width) << pos);
    }
    putreg(a, p->rd, result, bits);
    return true;
}

TRANS(SBFM, bitfield(ctx, p, 0))
TRANS(BFM, bitfield(ctx, p, 1))
TRANS(UBFM, bitfield(ctx, p, 2))

A64_HANDLER(EXTR) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = 32U << p->sf;
    uint64_t x = reg(a, p->rn);
    uint64_t low = reg(a, p->rm) & ones(bits);
    uint64_t value = p->imm ? (x << (bits - p->imm)) | (low >> p->imm) : low;
    putreg(a, p->rd, value, bits);
    return true;
}

static bool logical_shift(DisasContext* ctx, arg_logic_shift* p, unsigned op) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = 32U << p->sf;
    if ((unsigned)p->sa >= bits) {
        return false;
    }
    uint64_t x = reg(a, p->rn);
    uint64_t y = shift(reg(a, p->rm), p->st, p->sa, bits);
    uint64_t result = logic(a, x, p->n ? ~y : y, op, bits);
    putreg(a, p->rd, result, bits);
    return true;
}

TRANS(AND_r, logical_shift(ctx, p, 0))
TRANS(ORR_r, logical_shift(ctx, p, 1))
TRANS(EOR_r, logical_shift(ctx, p, 2))
TRANS(ANDS_r, logical_shift(ctx, p, 3))

static bool addsub_reg(DisasContext* ctx, unsigned sf, unsigned rd, unsigned rn, uint64_t y,
                       unsigned op, bool use_sp) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = 32U << sf;
    uint64_t x = use_sp ? reg_sp(a, rn) : reg(a, rn);
    uint64_t result = add(a, x, op & 2 ? ~y : y, op >> 1, bits, op & 1);
    if (use_sp && !(op & 1)) {
        putreg_sp(a, rd, result, bits);
    } else {
        putreg(a, rd, result, bits);
    }
    return true;
}

static inline QEMU_ALWAYS_INLINE bool addsub_shift(DisasContext* ctx, arg_addsub_shift* p,
                                                   unsigned op) {
    unsigned bits = 32U << p->sf;
    if ((unsigned)p->sa >= bits || p->st == 3) {
        return false;
    }
    uint64_t y = shift(reg(cpu_env(ctx->cpu), p->rm), p->st, p->sa, bits);
    return addsub_reg(ctx, p->sf, p->rd, p->rn, y, op, false);
}

static bool addsub_ext(DisasContext* ctx, arg_addsub_ext* p, unsigned op) {
    if (p->sa > 4) {
        return false;
    }
    uint64_t y = extend(reg(cpu_env(ctx->cpu), p->rm), p->st) << p->sa;
    return addsub_reg(ctx, p->sf, p->rd, p->rn, y, op, true);
}

TRANS(ADD_r, addsub_shift(ctx, p, 0))
TRANS(ADDS_r, addsub_shift(ctx, p, 1))
TRANS(SUB_r, addsub_shift(ctx, p, 2))
TRANS(SUBS_r, addsub_shift(ctx, p, 3))
TRANS(ADD_ext, addsub_ext(ctx, p, 0))
TRANS(ADDS_ext, addsub_ext(ctx, p, 1))
TRANS(SUB_ext, addsub_ext(ctx, p, 2))
TRANS(SUBS_ext, addsub_ext(ctx, p, 3))

static bool carry(DisasContext* ctx, arg_rrr_sf* p, unsigned op) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = 32U << p->sf;
    uint64_t x = reg(a, p->rn);
    uint64_t y = reg(a, p->rm);
    uint64_t result = add(a, x, op & 2 ? ~y : y, !!(get_nzcv(a) & C_FLAG), bits, op & 1);
    putreg(a, p->rd, result, bits);
    return true;
}

TRANS(ADC, carry(ctx, p, 0))
TRANS(ADCS, carry(ctx, p, 1))
TRANS(SBC, carry(ctx, p, 2))
TRANS(SBCS, carry(ctx, p, 3))

A64_HANDLER(CCMP) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = 32U << p->sf;
    if (condition(a, p->cond)) {
        uint64_t x = reg(a, p->rn);
        uint64_t y = p->imm ? (unsigned)p->y : reg(a, p->y);
        add(a, x, p->op ? ~y : y, p->op, bits, true);
    } else {
        set_nzcv(a, (uint64_t)p->nzcv << 28);
    }
    return true;
}

A64_HANDLER(CSEL) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = 32U << p->sf;
    uint64_t x = reg(a, p->rn);
    uint64_t y = reg(a, p->rm);
    uint64_t result;
    if (p->else_inv) {
        y = ~y;
    }
    result = condition(a, p->cond) ? x : y + p->else_inc;
    putreg(a, p->rd, result, bits);
    return true;
}

static bool divide_reg(DisasContext* ctx, arg_rrr_sf* p, bool signed_div) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = 32U << p->sf;
    uint64_t x = reg(a, p->rn) & ones(bits), y = reg(a, p->rm) & ones(bits);
    uint64_t result = 0;
    if (y) {
        if (!signed_div) {
            result = x / y;
        } else if (y == ones(bits)) {
            result = -x; /* Also handles INT_MIN / -1. */
        } else {
            result = sext(x, bits) / sext(y, bits);
        }
    }
    putreg(a, p->rd, result, bits);
    return true;
}

static bool shift_reg(DisasContext* ctx, arg_rrr_sf* p, unsigned op) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bits = 32U << p->sf;
    unsigned amt = reg(a, p->rm) & (bits - 1);
    putreg(a, p->rd, shift(reg(a, p->rn), op, amt, bits), bits);
    return true;
}
TRANS(UDIV, divide_reg(ctx, p, false))
TRANS(SDIV, divide_reg(ctx, p, true))
TRANS(LSLV, shift_reg(ctx, p, 0))
TRANS(LSRV, shift_reg(ctx, p, 1))
TRANS(ASRV, shift_reg(ctx, p, 2))
TRANS(RORV, shift_reg(ctx, p, 3))

#define TRANS_UNARY(name, width, expr)       \
    A64_HANDLER(name) {                      \
        CPUArchState* a = cpu_env(ctx->cpu); \
        uint64_t x = reg(a, p->rn);          \
        putreg(a, p->rd, (expr), (width));   \
        return true;                         \
    }

TRANS_UNARY(RBIT, 32U << p->sf, p->sf ? revbit64(x) : revbit32(x))
TRANS_UNARY(REV16, 32U << p->sf,
            ((x & UINT64_C(0x00ff00ff00ff00ff)) << 8) | ((x >> 8) & UINT64_C(0x00ff00ff00ff00ff)))
TRANS_UNARY(REV32, 32U << p->sf,
            ((uint64_t)__builtin_bswap32(x >> 32) << 32) | __builtin_bswap32(x))
TRANS_UNARY(REV64, 64, __builtin_bswap64(x))
TRANS_UNARY(CLZ, 32U << p->sf, p->sf ? clz64(x) : clz32(x))
TRANS_UNARY(CLS, 32U << p->sf, p->sf ? clrsb64(x) : clrsb32(x))
#undef TRANS_UNARY

static bool multiply_add(DisasContext* ctx, arg_rrrr* p, unsigned bits, bool widen,
                         bool signed_mul, bool sub) {
    CPUArchState* a = cpu_env(ctx->cpu);
    uint64_t x = reg(a, p->rn), y = reg(a, p->rm);
    if (widen) {
        x = signed_mul ? (uint64_t)(int64_t)(int32_t)x : (uint32_t)x;
        y = signed_mul ? (uint64_t)(int64_t)(int32_t)y : (uint32_t)y;
    }
    uint64_t acc = reg(a, p->ra);
    putreg(a, p->rd, sub ? acc - x * y : acc + x * y, bits);
    return true;
}

static bool multiply_high(DisasContext* ctx, arg_rrr* p, bool signed_mul) {
    CPUArchState* a = cpu_env(ctx->cpu);
    uint64_t x = reg(a, p->rn), y = reg(a, p->rm);
    uint64_t high = signed_mul ? insn_mulh(x, y) : insn_mulhu(x, y);
    putreg(a, p->rd, high, 64);
    return true;
}

TRANS(MADD_w, multiply_add(ctx, p, 32, false, false, false))
TRANS(MSUB_w, multiply_add(ctx, p, 32, false, false, true))
TRANS(MADD_x, multiply_add(ctx, p, 64, false, false, false))
TRANS(MSUB_x, multiply_add(ctx, p, 64, false, false, true))
TRANS(SMADDL, multiply_add(ctx, p, 64, true, true, false))
TRANS(SMSUBL, multiply_add(ctx, p, 64, true, true, true))
TRANS(UMADDL, multiply_add(ctx, p, 64, true, false, false))
TRANS(UMSUBL, multiply_add(ctx, p, 64, true, false, true))
TRANS(SMULH, multiply_high(ctx, p, true))
TRANS(UMULH, multiply_high(ctx, p, false))

static _Noreturn void a64_user_fault(CPUState* cpu, int sig, int code,
                                     uint64_t address, unsigned ec) {
#ifdef CONFIG_USER_ONLY
    cpu_user_fault(cpu, sig, (LinuxUserFault){
                                 .address = address,
                                 .code = code,
                                 .trap = (ec << 26) | (1U << 25),
                             });
#else
    cpu_user_signal(cpu, sig);
#endif
}

_Noreturn void a64_user_alignment_fault(CPUState* cpu, uint64_t va) {
    if (interp_is_core(cpu)) {
        interp_core_exception(cpu, AEMU_CORE_EXCEPTION_SIGNAL, SIGBUS, AEMU_CORE_ADDRESS_VIRTUAL, va);
    }
    a64_user_fault(cpu, SIGBUS, BUS_ADRALN, va, 0x26);
}

_Noreturn void a64_alignment_fault(CPUState* cpu, uint64_t va, bool store, bool sp) {
    if (INTERP_USER_ONLY) {
        a64_user_alignment_fault(cpu, va);
    }
    if (sp) {
        aarch64_exception(cpu, 0x26, 0, va);
    } else {
        unsigned ec = (cpu_env(cpu)->pstate & 12) ? 0x25 : 0x24;
        aarch64_exception(cpu, ec, 0x21 | (store ? 1U << 6 : 0), va);
    }
}

void a64_check_sp(CPUState* cpu, unsigned rn) {
    /* Alignment validation is not a second register operand. */
    if (rn == 31 && (cpu_env(cpu)->x[31] & 15)) {
        unsigned bit = (cpu_env(cpu)->pstate & 12) ? 3 : 4; /* SCTLR.SA / SA0 */
        if (INTERP_USER_ONLY || (cpu_env(cpu)->sctlr & (1U << bit))) {
            a64_alignment_fault(cpu, cpu_env(cpu)->x[31], false, true);
        }
    }
}

static void check_data_alignment(CPUState* cpu, uint64_t addr, unsigned size, bool store) {
    if (!INTERP_USER_ONLY && (cpu_env(cpu)->sctlr & 2) && (addr & (size - 1))) {
        a64_alignment_fault(cpu, addr, store, false);
    }
}

typedef struct RegValue {
    uint64_t low, high;
} RegValue;

static RegValue read_value(CPUState* cpu, uint64_t addr, unsigned size) {
    check_data_alignment(cpu, addr, size, false);
    if (size == 16) {
        uint64_t words[2];
        interp_load_words(cpu, addr, words, size);
        return (RegValue){.low = words[0], .high = words[1]};
    }
    return (RegValue){.low = cpu_ld(cpu, addr, size)};
}

static RegValue load_integer_pair(CPUState* cpu, uint64_t addr, unsigned size) {
    uint64_t words[2];
    interp_load_words(cpu, addr, words, 2 * size);
    if (size == 4) {
        return (RegValue){.low = (uint32_t)words[0], .high = words[0] >> 32};
    }
    return (RegValue){.low = words[0], .high = words[1]};
}

static void store_integer_pair(CPUState* cpu, uint64_t addr, unsigned size,
                               uint64_t first, uint64_t second) {
    if (size == 4) {
        cpu_st(cpu, addr, 8, (uint32_t)first | (second << 32));
    } else {
        const uint64_t words[] = {first, second};
        interp_store_words(cpu, addr, words, 2 * size);
    }
}

static void write_loaded(CPUArchState* a, unsigned rt, RegValue value, unsigned size, bool vector,
                         bool sign, unsigned bits) {
    if (vector) {
        a64_write_v(a, rt, value.low, value.high);
    } else {
        putreg(a, rt, sign ? (uint64_t)sext(value.low, size * 8) : value.low, bits);
    }
}

static inline QEMU_ALWAYS_INLINE void transfer(CPUState* cpu, unsigned rt, uint64_t addr,
                                               unsigned size, bool load, bool vector, bool sign,
                                               unsigned bits) {
    CPUArchState* a = cpu_env(cpu);
    if (load) {
        write_loaded(a, rt, read_value(cpu, addr, size), size, vector, sign, bits);
        return;
    }
    check_data_alignment(cpu, addr, size, true);
    if (vector && size == 16) {
        interp_store_words(cpu, addr, vreg(a, rt), size);
    } else {
        cpu_st(cpu, addr, size, vector ? vreg(a, rt)[0] : reg(a, rt));
    }
}

static void structure_writeback(CPUArchState* a, unsigned rn, unsigned rm, bool post, uint64_t end) {
    if (post) {
        putreg_sp(a, rn, rm == 31 ? end : reg_sp(a, rn) + reg(a, rm), 64);
    }
}

static bool structure_mult(DisasContext* ctx, arg_ldst_mult* p, bool load) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if ((!p->p && p->rm) || (p->selem > 1 && p->sz == 3 && !p->q)) {
        return false;
    }
    if (fp_traps(ctx)) {
        return true;
    }
    unsigned size = 1U << p->sz, lanes = (8U << p->q) / size;
    uint64_t addr = reg_sp(a, p->rn);
    a64_check_sp(cpu, p->rn);
    check_data_alignment(cpu, addr, size, !load);
    for (int r = 0; r < p->rpt; r++) {
        for (unsigned n = 0; n < lanes; n++) {
            for (int f = 0; f < p->selem; f++) {
                unsigned vr = (p->rt + r + f) % 32;
                if (load) {
                    uint64_t* v = vreg_dest(a, vr);
                    set_lane(v, n, size * 8, cpu_ld(cpu, addr, size));
                    if (!p->q) {
                        v[1] = 0;
                    }
                    if (n == 0) {
                        a64_clear_v_upper(a, v);
                    }
                } else {
                    cpu_st(cpu, addr, size, lane(vreg(a, vr), n, size * 8));
                }
                addr += size;
            }
        }
    }
    structure_writeback(a, p->rn, p->rm, p->p, addr);
    return true;
}
TRANS(ST_mult, structure_mult(ctx, p, false))
TRANS(LD_mult, structure_mult(ctx, p, true))

static bool structure_single(DisasContext* ctx, arg_ldst_single* p, bool load) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (!p->p && p->rm) {
        return false;
    }
    if (fp_traps(ctx)) {
        return true;
    }
    unsigned size = 1U << p->scale;
    uint64_t addr = reg_sp(a, p->rn);
    a64_check_sp(cpu, p->rn);
    check_data_alignment(cpu, addr, size, !load);
    for (int f = 0; f < p->selem; f++, addr += size) {
        unsigned vr = (p->rt + f) % 32;
        if (load) {
            uint64_t* v = vreg_dest(a, vr);
            set_lane(v, p->index, size * 8, cpu_ld(cpu, addr, size));
        } else {
            cpu_st(cpu, addr, size, lane(vreg(a, vr), p->index, size * 8));
        }
    }
    structure_writeback(a, p->rn, p->rm, p->p, addr);
    return true;
}
TRANS(ST_single, structure_single(ctx, p, false))
TRANS(LD_single, structure_single(ctx, p, true))

A64_HANDLER(LD_single_repl) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (!p->p && p->rm) {
        return false;
    }
    if (fp_traps(ctx)) {
        return true;
    }
    unsigned size = 1U << p->scale, lanes = (8U << p->q) / size;
    uint64_t addr = reg_sp(a, p->rn);
    a64_check_sp(cpu, p->rn);
    check_data_alignment(cpu, addr, size, false);
    for (int f = 0; f < p->selem; f++, addr += size) {
        uint64_t* v = vreg_dest(a, (p->rt + f) % 32);
        uint64_t x = cpu_ld(cpu, addr, size);
        for (unsigned n = 0; n < lanes; n++) {
            set_lane(v, n, size * 8, x);
        }
        if (!p->q) {
            v[1] = 0;
        }
        a64_clear_v_upper(a, v);
    }
    structure_writeback(a, p->rn, p->rm, p->p, addr);
    return true;
}

static bool load_literal(DisasContext* ctx, arg_ldlit* p, bool vector) {
    CPUState* cpu = ctx->cpu;
    if (vector && fp_traps(ctx)) {
        return true;
    }
    transfer(cpu, p->rt, cpu_env(cpu)->pc + p->imm, 1U << p->sz, true, vector, p->sign, 64);
    return true;
}
TRANS(LD_lit, load_literal(ctx, p, false))
TRANS(LD_lit_v, load_literal(ctx, p, true))

static bool ldst_pair(DisasContext* ctx, arg_ldstpair* p, bool load, bool vector) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (vector && fp_traps(ctx)) {
        return true;
    }
    unsigned size = 1U << p->sz;
    uint64_t base = reg_sp(a, p->rn), updated = base + (int64_t)p->imm * size;
    uint64_t addr = p->p ? base : updated;
    a64_check_sp(cpu, p->rn);
    if (load) {
        /* Publish neither register until both reads have succeeded. */
        RegValue first, second;
        if (vector) {
            first = read_value(cpu, addr, size);
            second = read_value(cpu, addr + size, size);
        } else {
            check_data_alignment(cpu, addr, size, false);
            RegValue values = load_integer_pair(cpu, addr, size);
            first = (RegValue){.low = values.low};
            second = (RegValue){.low = values.high};
        }
        write_loaded(a, p->rt, first, size, vector, p->sign, 64);
        write_loaded(a, p->rt2, second, size, vector, p->sign, 64);
    } else if (vector) {
        transfer(cpu, p->rt, addr, size, false, vector, false, 64);
        transfer(cpu, p->rt2, addr + size, size, false, vector, false, 64);
    } else {
        check_data_alignment(cpu, addr, size, true);
        store_integer_pair(cpu, addr, size, reg(a, p->rt), reg(a, p->rt2));
    }
    if (p->w) {
        putreg_sp(a, p->rn, updated, 64);
    }
    return true;
}
TRANS(LDP, ldst_pair(ctx, p, true, false))
TRANS(STP, ldst_pair(ctx, p, false, false))
TRANS(LDP_v, ldst_pair(ctx, p, true, true))
TRANS(STP_v, ldst_pair(ctx, p, false, true))

enum {
    LDST_IMM_POST = 1,
    LDST_IMM_WRITEBACK = 2,
    LDST_IMM_SIGN_EXTEND = 4,
    LDST_IMM_WORD_RESULT = 8,
    LDST_IMM_UNPRIV = 16,
};

typedef struct ScalarLdstImm {
    int32_t imm;
    uint8_t rn, rt, size, flags;
} ScalarLdstImm;

static inline bool scalar_ldst_imm(DisasContext* ctx, const ScalarLdstImm* p, bool load) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    uint64_t base = reg_sp(a, p->rn), updated = base + p->imm;
    uint64_t addr = (p->flags & LDST_IMM_POST) ? base : updated;
    a64_check_sp(cpu, p->rn);
    check_data_alignment(cpu, addr, p->size, !load);
#ifndef CONFIG_USER_ONLY
    a->unpriv_access = (p->flags & LDST_IMM_UNPRIV) && !(a->pstate & A64_PSTATE_UAO);
#endif
    if (load) {
        uint64_t value = cpu_ld(cpu, addr, p->size);
        if (p->flags & LDST_IMM_SIGN_EXTEND) {
            value = sext(value, 8 * p->size);
        }
        putreg(a, p->rt, value, (p->flags & LDST_IMM_WORD_RESULT) ? 32 : 64);
    } else {
        cpu_st(cpu, addr, p->size, reg(a, p->rt));
    }
#ifndef CONFIG_USER_ONLY
    a->unpriv_access = false;
#endif
    if (p->flags & LDST_IMM_WRITEBACK) {
        putreg_sp(a, p->rn, updated, 64);
    }
    return true;
}

static bool replay_ldr_imm(void* opaque, const void* data) {
    ScalarLdstImm p;
    decoded_insn_copy(&p, data, sizeof(p));
    return scalar_ldst_imm(opaque, &p, true);
}

static bool replay_str_imm(void* opaque, const void* data) {
    ScalarLdstImm p;
    decoded_insn_copy(&p, data, sizeof(p));
    return scalar_ldst_imm(opaque, &p, false);
}

static bool decode_scalar_ldst_imm(DisasContext* ctx, const arg_ldst_imm* p, DecodedInsnReplay replay) {
    ScalarLdstImm op = {
        .imm = p->imm,
        .rn = p->rn,
        .rt = p->rt,
        .size = 1U << p->sz,
        .flags = (p->p ? LDST_IMM_POST : 0) | (p->w ? LDST_IMM_WRITEBACK : 0) |
                 (p->unpriv ? LDST_IMM_UNPRIV : 0) | (p->sign ? LDST_IMM_SIGN_EXTEND : 0) |
                 (p->ext ? LDST_IMM_WORD_RESULT : 0),
    };
    return dispatch_decoded(ctx, replay, &op, sizeof(op));
}

bool trans_LDR_i(DisasContext* ctx, arg_ldst_imm* p) {
    return decode_scalar_ldst_imm(ctx, p, replay_ldr_imm);
}

bool trans_STR_i(DisasContext* ctx, arg_ldst_imm* p) {
    return decode_scalar_ldst_imm(ctx, p, replay_str_imm);
}

static inline QEMU_ALWAYS_INLINE bool vector_ldst_imm(DisasContext* ctx, arg_ldst_imm* p, bool load) {
    CPUState* cpu = ctx->cpu;
    if (fp_traps(ctx)) {
        return true;
    }
    uint64_t base = reg_sp(cpu_env(cpu), p->rn), updated = base + p->imm;
    a64_check_sp(cpu, p->rn);
    transfer(cpu, p->rt, p->p ? base : updated, 1U << p->sz, load, true, p->sign,
             p->ext ? 32 : 64);
    if (p->w) {
        putreg_sp(cpu_env(cpu), p->rn, updated, 64);
    }
    return true;
}
TRANS(LDR_v_i, vector_ldst_imm(ctx, p, true))
TRANS(STR_v_i, vector_ldst_imm(ctx, p, false))

static inline QEMU_ALWAYS_INLINE bool ldst_reg(DisasContext* ctx, arg_ldst* p, bool load,
                                               bool vector) {
    CPUState* cpu = ctx->cpu;
    if (!(p->opt & 2)) {
        return false;
    }
    if (vector && fp_traps(ctx)) {
        return true;
    }
    uint64_t offset = extend(reg(cpu_env(cpu), p->rm), p->opt);
    if (p->s) {
        offset <<= p->sz;
    }
    a64_check_sp(cpu, p->rn);
    transfer(cpu, p->rt, reg_sp(cpu_env(cpu), p->rn) + offset, 1U << p->sz, load, vector, p->sign,
             p->ext ? 32 : 64);
    return true;
}
TRANS(LDR, ldst_reg(ctx, p, true, false))
TRANS(STR, ldst_reg(ctx, p, false, false))
TRANS(LDR_v, ldst_reg(ctx, p, true, true))
TRANS(STR_v, ldst_reg(ctx, p, false, true))

static bool ldst_ordered(DisasContext* ctx, arg_stlr* p, bool load) {
    if (!p->lasr && !dc_isar_feature(aa64_lor, ctx)) {
        return false;
    } /* STLLR and LDLAR require FEAT_LOR. */
    return a64_ordered(ctx, p->rn, p->rt, 0, 1U << p->sz, load, false, false);
}
TRANS(LDAR, ldst_ordered(ctx, p, true))
TRANS(STLR, ldst_ordered(ctx, p, false))

static bool ldst_excl(DisasContext* ctx, arg_stxr* p, bool load, bool pair) {
#ifdef CONFIG_USER_ONLY
    return a64_user_exclusive(ctx, p, load, pair);
#else
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    unsigned size = 1U << p->sz, total = size << pair;
    uint64_t addr = a64_atomic_address(ctx, p->rn, 0, total, !load, false);
    if (load) {
        RegValue data = pair ? load_integer_pair(cpu, addr, size)
                             : (RegValue){.low = cpu_ld(cpu, addr, size)};
        putreg(a, p->rt, data.low, 64);
        if (pair) {
            putreg(a, p->rt2, data.high, 64);
        }
        interp_plugin_atomic(addr, total, AEMU_ATOMIC_LR, true);
        a->exclusive = addr;
        a->exclusive_size = total;
        a->exclusive_data[0] = data.low;
        a->exclusive_data[1] = data.high;
    } else {
        bool match = a->exclusive == addr && a->exclusive_size == (int)total;
        if (match) {
            RegValue data = pair ? load_integer_pair(cpu, addr, size)
                                 : (RegValue){.low = cpu_ld(cpu, addr, size)};
            match = data.low == a->exclusive_data[0] &&
                    (!pair || data.high == a->exclusive_data[1]);
        }
        if (match) {
            if (pair) {
                store_integer_pair(cpu, addr, size, reg(a, p->rt), reg(a, p->rt2));
            } else {
                cpu_st(cpu, addr, size, reg(a, p->rt));
            }
        }
        interp_plugin_atomic(addr, total, AEMU_ATOMIC_SC, match);
        putreg(a, p->rs, !match, 32);
        a->exclusive_size = 0;
    }
    return true;
#endif
}
TRANS(LDXR, ldst_excl(ctx, p, true, false))
TRANS(STXR, ldst_excl(ctx, p, false, false))
TRANS(LDXP, ldst_excl(ctx, p, true, true))
TRANS(STXP, ldst_excl(ctx, p, false, true))

static void set_pstate(CPUArchState* a, uint64_t pstate) {
    if ((a->pstate ^ pstate) & 1) {
        if (a->pstate & 1) {
            a->sp_el1 = reg_sp(a, 31);
            putreg_sp(a, 31, a->sp_el0, 64);
        } else {
            a->sp_el0 = reg_sp(a, 31);
            putreg_sp(a, 31, a->sp_el1, 64);
        }
    }
    a->pstate = pstate;
}

static uint64_t enter_exception(CPUState* cpu, unsigned offset, uint64_t return_pc) {
    CPUArchState* a = cpu_env(cpu);
    uint64_t vector = a->vbar + offset;
    if (!(a->pstate & 12)) {
        vector += 0x400; /* lower EL, AArch64 */
    } else if (a->pstate & 1) {
        vector += 0x200; /* current EL with SP_ELx */
    }
    qemu_log_mask(CPU_LOG_INT, "%s pc=0x%" PRIx64 " EL%u vector=0x%" PRIx64 " elr=0x%" PRIx64 " esr=0x%" PRIx64 " far=0x%" PRIx64 "\n",
                  offset ? "irq" : "exception", cpu_env(cpu)->pc, (unsigned)(a->pstate >> 2) & 3,
                  vector, return_pc, offset ? 0 : a->esr, offset ? 0 : a->far);
    a->spsr = a->pstate;
    a->elr = return_pc;
    a->exclusive_size = 0;
    uint64_t pan = a->pstate & A64_PSTATE_PAN;
#ifndef CONFIG_USER_ONLY
    a->unpriv_access = false;
    if (cpu_isar_feature(aa64_pan, a) && !(a->sctlr & (1U << 23))) { /* SCTLR.SPAN */
        pan = A64_PSTATE_PAN;
    }
#endif
    uint64_t ssbs = cpu_isar_feature(aa64_ssbs, a) && (a->sctlr & BIT_ULL(44)) ? A64_PSTATE_SSBS : 0;
    set_pstate(a, get_nzcv(a) | pan | ssbs | 0x3c5);
    return vector;
}

#ifndef CONFIG_USER_ONLY
bool interp_cpu_can_wake(CPUState* cpu) {
    return cpu->runtime.external_irq;
}

bool interp_cpu_deliver_irq(CPUState* cpu) {
    if (cpu_env(cpu)->pstate & (1 << 7)) {
        return false;
    }
    interp_commit_pc(cpu, enter_exception(cpu, 0x80, cpu_env(cpu)->pc));
    return true;
}
#endif

static uint64_t synchronous_exception_target(CPUState* cpu, unsigned ec, uint32_t iss, uint64_t far,
                                             uint64_t return_pc) {
    cpu_env(cpu)->esr = ((uint64_t)ec << 26) | (1 << 25) | iss;
    cpu_env(cpu)->far = far;
#ifndef CONFIG_USER_ONLY
    if (interp_is_core(cpu)) {
        bool has_far = (ec >= 0x20 && ec <= 0x22) || (ec >= 0x24 && ec <= 0x26);
        interp_commit_pc(cpu, return_pc);
        interp_core_trap(cpu, cpu_env(cpu)->esr, has_far, far);
    }
#endif
    return enter_exception(cpu, 0, return_pc);
}

_Noreturn void aarch64_exception(CPUState* cpu, unsigned ec, uint32_t iss, uint64_t far) {
    cpu->exception_index = ec;
    cpu->exception_error = iss;
    cpu->exception_address = far;
    cpu_loop_exit(cpu);
}

void interp_cpu_deliver_exception(CPUState* cpu) {
    uint64_t vector = synchronous_exception_target(cpu, cpu->exception_index, cpu->exception_error,
                                                   cpu->exception_address, interp_current_pc(cpu));
    interp_commit_pc(cpu, vector);
}

/* The architectural 16-bit instruction encoding of a system register. */
#define SYS(op0, op1, crn, crm, op2) \
    (((op0) << 14) | ((op1) << 11) | ((crn) << 7) | ((crm) << 3) | (op2))

static bool sysreg(CPUState* cpu, uint32_t i) {
    CPUArchState* a = cpu_env(cpu);
    unsigned id = i >> 5 & 0xffff, rt = i & 31;
    bool read = i >> 21 & 1;
    uint64_t val = read ? 0 : reg(a, rt), *slot = NULL;
    switch (id) {
    case SYS(3, 0, 2, 1, 0)... SYS(3, 0, 2, 1, 3):
    case SYS(3, 0, 2, 2, 0)... SYS(3, 0, 2, 2, 3):
    case SYS(3, 0, 2, 3, 0)... SYS(3, 0, 2, 3, 1): {
        if (!cpu_isar_feature(aa64_pauth, a) || !(a->pstate & 12)) {
            return false;
        }
        unsigned key = 2 * (((id >> 3) & 15) - 1) + ((id >> 1) & 1);
        slot = id & 1 ? &a->pac_keys[key].hi : &a->pac_keys[key].lo;
        break;
    }
    case SYS(3, 0, 4, 2, 3):   /* PAN */
    case SYS(3, 0, 4, 2, 4): { /* UAO */
        bool pan = id == SYS(3, 0, 4, 2, 3);
        uint64_t bit = pan ? A64_PSTATE_PAN : A64_PSTATE_UAO;
        if (!(pan ? cpu_isar_feature(aa64_pan, a) : cpu_isar_feature(aa64_uao, a))) {
            return false;
        }
        if (!read) {
            a->pstate = (a->pstate & ~bit) | (val & bit);
        }
        val = a->pstate & bit;
        break;
    }
    case SYS(3, 3, 0, 0, 1):
        val = a->cfg.model->ctr;
        break;               /* CTR */
    case SYS(3, 3, 0, 0, 7): /* DCZID, 64-byte block and EL0 permission */
        val = 4;
        if (!INTERP_USER_ONLY && !(a->pstate & 12) && !(a->sctlr & (1U << 14))) {
            val |= 16;
        }
        break;
#ifndef CONFIG_USER_ONLY
    case SYS(3, 1, 0, 0, 0): {
        const A64CPUInfo* info = a->cfg.model;
        val = a->csselr < ARRAY_SIZE(info->ccsidr) ? info->ccsidr[a->csselr] : 0;
        break; /* CCSIDR */
    }
    case SYS(3, 1, 0, 0, 1):
        val = a->cfg.model->clidr;
        break; /* CLIDR */
    case SYS(3, 1, 0, 0, 7):
        val = 0;
        break; /* AIDR */
    case SYS(3, 2, 0, 0, 0):
        if (!read) {
            a->csselr = val & 15;
        }
        val = a->csselr;
        break; /* CSSELR */
#endif
    case SYS(3, 0, 1, 0, 0):
        slot = &a->sctlr;
        break;
    case SYS(3, 0, 1, 0, 2):
        slot = &a->cpacr;
        break;
    case SYS(3, 0, 2, 0, 0):
        slot = &a->ttbr0;
        break;
    case SYS(3, 0, 2, 0, 1):
        slot = &a->ttbr1;
        break;
    case SYS(3, 0, 2, 0, 2):
        slot = &a->tcr;
        break;
    case SYS(3, 0, 4, 0, 0):
        slot = &a->spsr;
        break;
    case SYS(3, 0, 4, 0, 1):
        slot = &a->elr;
        break;
    case SYS(3, 0, 4, 1, 0):
        slot = &a->sp_el0;
        break;
    case SYS(3, 0, 4, 2, 0):
        if (!read) {
            set_pstate(a, (a->pstate & ~1ULL) | (val & 1));
        }
        val = a->pstate & 1;
        break;
    case SYS(3, 0, 4, 2, 2):
        val = a->pstate & 12;
        break; /* CurrentEL */
    case SYS(3, 0, 5, 2, 0):
        slot = &a->esr;
        break;
    case SYS(3, 0, 6, 0, 0):
        slot = &a->far;
        break;
    case SYS(3, 0, 10, 2, 0):
        slot = &a->mair;
        break;
    case SYS(3, 0, 12, 0, 0):
        slot = &a->vbar;
        break;
    case SYS(3, 0, 13, 0, 1):
        slot = &a->contextidr;
        break;
    case SYS(3, 0, 13, 0, 4):
        slot = &a->tpidr_el1;
        break;
    case SYS(3, 3, 13, 0, 2):
        slot = &a->tpidr_el0;
        break;
    case SYS(3, 3, 13, 0, 3):
        slot = &a->tpidrro_el0;
        break;
    case SYS(3, 0, 14, 1, 0):
        slot = &a->cntkctl;
        break;
    case SYS(3, 3, 14, 0, 0):
        val = AARCH64_COUNTER_HZ;
        break; /* CNTFRQ */
    case SYS(3, 3, 14, 0, 1):
    case SYS(3, 3, 14, 0, 2):
        val = interp_clock_read(cpu);
        break;
    case SYS(3, 3, 14, 2, 2):
    case SYS(3, 3, 14, 3, 2):
        slot = &a->cval[id >> 3 & 1];
        break;
    case SYS(3, 3, 14, 2, 0):
    case SYS(3, 3, 14, 3, 0): {
        uint64_t* compare = &a->cval[id >> 3 & 1];
        uint64_t now = interp_clock_read(cpu);
        if (!read) {
            *compare = now + (int32_t)val;
            interp_timer_changed(cpu);
        }
        val = (uint32_t)(*compare - now);
        break;
    }
    case SYS(3, 3, 14, 2, 1):
    case SYS(3, 3, 14, 3, 1): {
        unsigned timer = id >> 3 & 1;
        if (!read) {
            a->ctl[timer] = val & (ARM_TIMER_ENABLE | ARM_TIMER_IMASK);
            interp_timer_changed(cpu);
        }
        val = a->ctl[timer];
        if (arm_timer_sample(a, timer, interp_clock_read(cpu)).asserted) {
            val |= ARM_TIMER_ISTATUS;
        }
        break;
    }
    case SYS(3, 3, 4, 2, 0): /* NZCV */
        if (!read) {
            set_nzcv(a, val);
        }
        val = get_nzcv(a);
        break;
    case SYS(3, 3, 4, 2, 1): /* DAIF */
        if (!read) {
            a->pstate = (a->pstate & ~0x3c0ULL) | (val & 0x3c0);
        }
        val = a->pstate & 0x3c0;
        break;
    case SYS(3, 3, 4, 2, 5): /* DIT */
        if (!cpu_isar_feature(aa64_dit, a)) {
            return false;
        }
        if (!read) {
            a->pstate = (a->pstate & ~A64_PSTATE_DIT) | (val & A64_PSTATE_DIT);
        }
        val = a->pstate & A64_PSTATE_DIT;
        break;
    case SYS(3, 3, 4, 2, 6): /* SSBS */
        if (!cpu_isar_feature(aa64_ssbs2, a)) {
            return false;
        }
        if (!read) {
            a->pstate = (a->pstate & ~A64_PSTATE_SSBS) | (val & A64_PSTATE_SSBS);
        }
        val = a->pstate & A64_PSTATE_SSBS;
        break;
    case SYS(3, 3, 2, 4, 0): /* RNDR */
    case SYS(3, 3, 2, 4, 1): /* RNDRRS */
        if (!read || !cpu_isar_feature(aa64_rng, a)) {
            return false;
        }
        if (getrandom(&val, sizeof(val), GRND_NONBLOCK) == sizeof(val)) {
            set_nzcv(a, 0);
        } else {
            set_nzcv(a, Z_FLAG);
            val = 0;
        }
        break;
    case SYS(3, 3, 4, 4, 0):
        if (!read) {
            a->fpcr = val & a64_fpcr_mask(a);
        }
        val = a->fpcr;
        break;
    case SYS(3, 3, 4, 4, 1):
        if (!read) {
            a->fpsr = val & A64_FPSR_WRITABLE;
        }
        val = a->fpsr;
        break;
    case SYS(3, 3, 4, 4, 2): /* FPMR */
        if (!cpu_isar_feature(aa64_f8cvt, a)) {
            return false;
        }
        slot = &a->fpmr;
        break;
    /* The zero BRPs/WRPs fields in ID_AA64DFR0_EL1 encode one pair
     * each. Let EL1 reset those slots, keeping debug disabled (RAZ/WI). */
    case SYS(2, 0, 0, 0, 4):  /* DBGBVR0_EL1 */
    case SYS(2, 0, 0, 0, 5):  /* DBGBCR0_EL1 */
    case SYS(2, 0, 0, 0, 6):  /* DBGWVR0_EL1 */
    case SYS(2, 0, 0, 0, 7):  /* DBGWCR0_EL1 */
    case SYS(2, 0, 0, 2, 2):  /* MDSCR */
    case SYS(2, 0, 1, 0, 4):  /* OSLAR */
    case SYS(2, 0, 1, 1, 4):  /* OSLSR */
    case SYS(2, 0, 1, 3, 4):  /* OSDLR */
    case SYS(3, 0, 1, 0, 1):  /* ACTLR */
    case SYS(3, 3, 9, 12, 0): /* PMCR */
    case SYS(3, 3, 9, 14, 0): /* PMUSERENR */
        val = 0;
        break;
    default:
        if (!read || !a64_read_id(a, id, A64_ID_SYSTEM, &val)) {
            return false;
        }
    }
    if (slot) {
        if (!read) {
            *slot = val;
            if (slot == &a->cval[0] || slot == &a->cval[1]) {
                interp_timer_changed(cpu);
            }
            if (slot == &a->sctlr || slot == &a->tcr || slot == &a->ttbr0 || slot == &a->ttbr1) {
                interp_tlb_flush(cpu);
            }
        }
        val = *slot;
    }
    if (read) {
        putreg(a, rt, val, 64);
    }
    return true;
}

static bool take_insn_exception(DisasContext* ctx, unsigned ec, uint32_t iss) {
    /* SVC returns past the instruction. Other synchronous traps retry it. */
    if (ec != 0x15) {
        aarch64_exception(ctx->cpu, ec, iss, 0);
    }
    ctx->next_pc = synchronous_exception_target(ctx->cpu, ec, iss, 0, ctx->next_pc);
    INTERP_COUNT(ctx->cpu, exceptions);
    ctx->exception_taken = true;
    return true;
}

static bool system_register_trap(DisasContext* ctx, uint32_t i) {
    qemu_log_mask(LOG_UNIMP, "system register trap pc=0x%" PRIx64 " insn=0x%08x\n",
                  cpu_env(ctx->cpu)->pc, i);
    if (INTERP_USER_ONLY) {
        a64_user_fault(ctx->cpu, SIGILL, ILL_ILLOPC, cpu_env(ctx->cpu)->pc, 0x18);
    }
    unsigned op0 = i >> 19 & 3, op1 = i >> 16 & 7, op2 = i >> 5 & 7;
    unsigned crn = i >> 12 & 15, crm = i >> 8 & 15, rt = i & 31;
    uint32_t iss =
        op0 << 20 | op2 << 17 | op1 << 14 | crn << 10 | rt << 5 | crm << 1 | (i >> 21 & 1);
    return take_insn_exception(ctx, 0x18, iss);
}

static bool branch_imm(DisasContext* ctx, arg_i* p, bool link) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (link) {
        a64_gcs_branch(ctx, ctx->next_pc, true);
        putreg(a, 30, ctx->next_pc, 64);
    }
    ctx->next_pc = cpu_env(cpu)->pc + p->imm;
    return true;
}

TRANS(B, branch_imm(ctx, p, false))
TRANS(BL, branch_imm(ctx, p, true))

A64_HANDLER(B_cond) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (p->c && !dc_isar_feature(aa64_hbc, ctx)) {
        return false;
    }
    if (condition(a, p->cond)) {
        ctx->next_pc = cpu_env(cpu)->pc + p->imm;
    }
    return true;
}

A64_HANDLER(CBZ) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    bool nz = (reg(a, p->rt) & ones(32U << p->sf)) != 0;
    if (nz == p->nz) {
        ctx->next_pc = cpu_env(cpu)->pc + p->imm;
    }
    return true;
}

A64_HANDLER(TBZ) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (((reg(a, p->rt) >> p->bitpos) & 1) == (unsigned)p->nz) {
        ctx->next_pc = cpu_env(cpu)->pc + p->imm;
    }
    return true;
}

#ifdef CONFIG_USER_ONLY
bool a64_guarded_page(CPUState* cpu, uint64_t addr) {
    return linux_user_lookup(cpu, aarch64_untag_user(addr), 1, LINUX_USER_PROT_BTI) != NULL;
}
#endif

void a64_branch_btype(DisasContext* ctx, unsigned rn, bool link) {
    if (dc_isar_feature(aa64_bti, ctx)) {
        unsigned type = link ? 2 : (rn == 16 || rn == 17 || !a64_guarded_page(ctx->cpu, cpu_env(ctx->cpu)->pc)) ? 1
                                                                                                                : 3;
        CPUArchState* a = cpu_env(ctx->cpu);
        a->pstate = (a->pstate & ~A64_PSTATE_BTYPE) | (type << 10);
        ctx->preserve_btype = true;
    }
}

/* BTI landing rules follow Arm's BTypeCompatible pseudocode. */
static bool bti_compatible(uint32_t word, unsigned type, bool bt) {
    switch (word) {
    case 0xd503233f:
    case 0xd503237f: /* PACIASP/PACIBSP */
        return !bt || type != 3;
    case 0xd503245f:
        return type != 3; /* BTI c */
    case 0xd503249f:
        return type != 2; /* BTI j */
    case 0xd50324df:
        return true; /* BTI jc */
    default:
        return (word & 0xffe0001f) == 0xd4200000 || (word & 0xffe0001f) == 0xd4400000;
    }
}

static bool branch_reg(DisasContext* ctx, arg_r* p, bool link, bool ret) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    uint64_t dest = reg(a, p->rn);
    if (link || ret) {
        a64_gcs_branch(ctx, link ? ctx->next_pc : dest, link);
    }
    if (!ret) {
        a64_branch_btype(ctx, p->rn, link);
    }
    if (link) {
        putreg(a, 30, ctx->next_pc, 64);
    }
    ctx->next_pc = INTERP_USER_ONLY ? aarch64_untag_user(dest) : dest;
    return true;
}

TRANS(BR, branch_reg(ctx, p, false, false))
TRANS(BLR, branch_reg(ctx, p, true, false))
TRANS(RET, branch_reg(ctx, p, false, true))

static bool at_el1(const CPUState* cpu) {
    return !INTERP_USER_ONLY && (cpu_env(cpu)->pstate & 12) != 0;
}

static bool exception_return(DisasContext* ctx, int key) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (!at_el1(cpu)) {
        return false;
    }
    ctx->next_pc = key < 0 ? a->elr : a64_pac_pointer(cpu, a->elr, reg_sp(a, 31), key, true);
    a->exclusive_size = 0;
    set_pstate(a, a->spsr);
    ctx->preserve_btype = true;
    return true;
}

TRANS(ERET, exception_return(ctx, -1))
TRANS(ERETA, dc_isar_feature(aa64_pauth, ctx) && exception_return(ctx, p->m))

A64_HANDLER(SVC) {
#ifdef CONFIG_USER_ONLY
    CPUState* cpu = ctx->cpu;
    cpu_env(cpu)->exclusive_size = 0;
    if (cpu_env(cpu)->svcr & A64_SVCR_SM) {
        a64_set_svcr(cpu_env(cpu), 0, A64_SVCR_SM);
    }
    ctx->next_pc = linux_user_syscall(cpu, LINUX_SYSCALL_NATIVE, ctx->next_pc);
    return true;
#else
    INTERP_COUNT(ctx->cpu, syscalls);
    return take_insn_exception(ctx, 0x15, p->imm);
#endif
}

A64_HANDLER(BRK) {
    CPUState* cpu = ctx->cpu;
    if (INTERP_USER_ONLY) {
        a64_user_fault(cpu, SIGTRAP, TRAP_BRKPT, cpu_env(cpu)->pc, 0x3c);
    }
    return take_insn_exception(ctx, 0x3c, p->imm);
}

static bool psci(DisasContext* ctx, arg_i* p) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (p->imm || !at_el1(cpu)) {
        return false;
    }
    /* PSCI 0.2 firmware calls, single CPU. */
    switch ((uint32_t)reg(a, 0)) {
    case 0x84000000:
        putreg(a, 0, 2, 64);
        break;
    case 0x84000008:
#ifndef CONFIG_USER_ONLY
        if (!interp_is_core(cpu)) {
            interp_request_shutdown(interp_cpu_machine(cpu));
            break;
        }
#endif
        interp_exit(cpu, 0);
    default:
        putreg(a, 0, UINT64_MAX, 64);
        break; /* NOT_SUPPORTED */
    }
    return true;
}

TRANS(HVC, psci(ctx, p))
TRANS(SMC, psci(ctx, p))

static bool sve_access_traps(DisasContext* ctx) {
    if (INTERP_USER_ONLY) {
        return false;
    }
    unsigned zen = (cpu_env(ctx->cpu)->cpacr >> 16) & 3;
    if (!(zen & 1) || (zen != 3 && !at_el1(ctx->cpu))) {
        return take_insn_exception(ctx, 0x19, 0);
    }
    return fp_traps(ctx);
}

static bool sme_access_traps(DisasContext* ctx) {
    unsigned smen = (cpu_env(ctx->cpu)->cpacr >> 24) & 3;
    return !INTERP_USER_ONLY && (!(smen & 1) || (smen != 3 && !at_el1(ctx->cpu))) &&
           take_insn_exception(ctx, 0x1d, 0);
}

bool a64_sme_traps(DisasContext* ctx, unsigned state, bool zt) {
    CPUArchState* a = cpu_env(ctx->cpu);
    if (INTERP_USER_ONLY) {
        return false; /* EL0 decoder handles disabled streaming or ZA state. */
    }
    if (sme_access_traps(ctx) || fp_traps(ctx)) {
        return true;
    }
    if ((state & A64_SVCR_SM) && !(a->svcr & A64_SVCR_SM)) {
        return take_insn_exception(ctx, 0x1d, 2);
    }
    if ((state & A64_SVCR_ZA) && !(a->svcr & A64_SVCR_ZA)) {
        return take_insn_exception(ctx, 0x1d, 3);
    }
    return zt && !(a->smcr & (1U << 30)) && take_insn_exception(ctx, 0x1d, 4);
}

static bool system_register(DisasContext* ctx) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    uint32_t i = ctx->insn;
    if ((i & 0xffdfffc0) == 0xd51b4400 && fp_traps(ctx)) { /* FPSR or FPCR */
        return true;
    }
#ifndef CONFIG_USER_ONLY
    if (at_el1(cpu) && ((i >> 5) & 0xffff) == SYS(3, 0, 1, 2, 0)) { /* ZCR_EL1 */
        if (!a->sve_vl) {
            return false;
        }
        if (!sve_access_traps(ctx)) {
            if (i & (1U << 21)) {
                putreg(a, i & 31, a->zcr_el1, 64);
            } else {
                a->zcr_el1 = reg(a, i & 31) & 15;
                a64_sve_set_vl(a, 16 * (a->zcr_el1 + 1));
            }
        }
        return true;
    }
#endif
    unsigned id = (i >> 5) & 0xffff;
    bool read = i & (1U << 21);
#ifdef CONFIG_USER_ONLY
    if (id == SYS(3, 3, 2, 5, 1) && read && dc_isar_feature(aa64_gcs, ctx)) {
        putreg(a, i & 31, a->gcspr, 64);
        return true;
    }
#endif
    if (id == SYS(3, 3, 4, 2, 7) && dc_isar_feature(aa64_mte_insns, ctx)) {
        if (read) {
            putreg(a, i & 31, 0, 64); /* TCO is RAZ/WI without allocation tag access. */
        }
        return true;
    }
    if (a->sme_vl) {
        uint64_t value;
        switch (id) {
        case SYS(3, 0, 1, 2, 6): /* SMCR_EL1 */
            if (!at_el1(cpu)) {
                return false;
            }
            if (sme_access_traps(ctx)) {
                return true;
            }
            if (!read) {
                value = reg(a, i & 31);
                a64_sme_set_vl(a, 16 * ((value & 15) + 1));
                a->smcr = value & ((1U << 30) | (a->sve_vl ? 1U << 31 : 0) | 15);
            }
            value = a->smcr;
            break;
        case SYS(3, 1, 0, 0, 6): /* SMIDR_EL1 */
        case SYS(3, 0, 1, 2, 4): /* SMPRI_EL1, priority scheduling unsupported */
            if (!at_el1(cpu) || (!read && id == SYS(3, 1, 0, 0, 6))) {
                return false;
            }
            value = 0;
            break;
        case SYS(3, 3, 4, 2, 2): /* SVCR */
            if (sme_access_traps(ctx)) {
                return true;
            }
            if (!read) {
                a64_set_svcr(a, reg(a, i & 31), A64_SVCR_SM | A64_SVCR_ZA);
            }
            value = a->svcr;
            break;
        case SYS(3, 3, 13, 0, 5): /* TPIDR2_EL0 */
            if (!at_el1(cpu) && !INTERP_USER_ONLY && !(a->sctlr & BIT_ULL(60))) {
                return system_register_trap(ctx, i);
            }
            if (!read) {
                a->tpidr2_el0 = reg(a, i & 31);
            }
            value = a->tpidr2_el0;
            break;
        default:
            goto other_register;
        }
        if (read) {
            putreg(a, i & 31, value, 64);
        }
        return true;
    }
other_register:
    if (!at_el1(cpu)) {
#ifdef CONFIG_USER_ONLY
        uint64_t value;
        if (read && a64_read_id(a, id, A64_ID_LINUX, &value)) {
            putreg(a, i & 31, value, 64);
            return true;
        }
#endif
        switch (id) {
        case SYS(3, 3, 13, 0, 2): /* TPIDR_EL0 */
        case SYS(3, 3, 4, 2, 0):  /* NZCV */
        case SYS(3, 3, 4, 2, 5):  /* DIT */
        case SYS(3, 3, 4, 2, 6):  /* SSBS */
        case SYS(3, 3, 2, 4, 0):  /* RNDR */
        case SYS(3, 3, 2, 4, 1):  /* RNDRRS */
        case SYS(3, 3, 4, 4, 0):  /* FPCR */
        case SYS(3, 3, 4, 4, 1):  /* FPSR */
        case SYS(3, 3, 4, 4, 2):  /* FPMR */
            break;
        case SYS(3, 3, 4, 2, 1): /* DAIF, SCTLR_EL1.UMA */
            if (!INTERP_USER_ONLY && (a->sctlr & (1U << 9))) {
                break;
            }
            return system_register_trap(ctx, i);
        case SYS(3, 3, 0, 0, 1): /* CTR_EL0 */
            if (read && !INTERP_USER_ONLY && !(a->sctlr & (1U << 15))) {
                return system_register_trap(ctx, i);
            }
            /* fall through */
        case SYS(3, 3, 0, 0, 7):  /* DCZID_EL0 */
        case SYS(3, 3, 13, 0, 3): /* TPIDRRO_EL0 */
            if (read) {
                break;
            }
            return false;
        case SYS(3, 3, 14, 0, 0): /* CNTFRQ_EL0 */
            if (read && (INTERP_USER_ONLY || (a->cntkctl & 3))) {
                break;
            }
            return read && system_register_trap(ctx, i);
        case SYS(3, 3, 14, 0, 1): /* CNTPCT_EL0 */
            if (read && !INTERP_USER_ONLY && (a->cntkctl & 1)) {
                break;
            }
            return read && system_register_trap(ctx, i);
        case SYS(3, 3, 14, 0, 2): /* CNTVCT_EL0 */
            if (read && (INTERP_USER_ONLY || (a->cntkctl & 2))) {
                break;
            }
            return read && system_register_trap(ctx, i);
        default:
            return false;
        }
    }
    return sysreg(cpu, i);
}

/* Unknown HINT immediates fall through to NOP in the upstream overlap group. */
TRANS(NOP, true)
TRANS(YIELD, true)
TRANS(WFE, true)
TRANS(SEV, true)
TRANS(SEVL, true)

A64_HANDLER(WFI) {
    CPUState* cpu = ctx->cpu;
    if (!INTERP_USER_ONLY && (cpu_env(cpu)->pstate & 12)) {
        cpu->runtime.halted = true;
    }
    return true;
}

A64_HANDLER(CLREX) {
    (void)p;
    cpu_env(ctx->cpu)->exclusive_size = 0;
    return true;
}

TRANS(ISB, true)

A64_HANDLER(DSB_DMB) {
    /* Guest memory may be shared with other host processes. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return true;
}

A64_HANDLER(MSR_i_DAIFSET) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    uint32_t i = ctx->insn;
    if (!at_el1(cpu) && (INTERP_USER_ONLY || !(a->sctlr & (1U << 9)))) {
        return system_register_trap(ctx, i);
    }
    a->pstate |= (uint64_t)p->imm << 6; /* DAIFSet */
    return true;
}

A64_HANDLER(MSR_i_DAIFCLEAR) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    uint32_t i = ctx->insn;
    if (!at_el1(cpu) && (INTERP_USER_ONLY || !(a->sctlr & (1U << 9)))) {
        return system_register_trap(ctx, i);
    }
    a->pstate &= ~((uint64_t)p->imm << 6); /* DAIFClr */
    return true;
}

static bool write_pstate_bit(DisasContext* ctx, unsigned imm, bool enabled, uint64_t bit) {
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!enabled || !at_el1(ctx->cpu)) {
        return false;
    }
    a->pstate = (a->pstate & ~bit) | ((imm & 1) ? bit : 0);
    return true;
}
TRANS(MSR_i_PAN, write_pstate_bit(ctx, p->imm, dc_isar_feature(aa64_pan, ctx), A64_PSTATE_PAN))
TRANS(MSR_i_UAO, write_pstate_bit(ctx, p->imm, dc_isar_feature(aa64_uao, ctx), A64_PSTATE_UAO))

A64_HANDLER(MSR_i_SPSEL) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (!at_el1(cpu)) {
        return false;
    }
    set_pstate(a, (a->pstate & ~1ULL) | (p->imm & 1)); /* SPSel */
    return true;
}

A64_HANDLER(MSR_i_SVCR) {
    CPUArchState* a = cpu_env(ctx->cpu);
    if (a->sme_vl && p->mask) {
        if (a64_sme_traps(ctx, 0, false)) {
            return true;
        }
        a64_set_svcr(a, p->imm ? p->mask : 0, p->mask);
        return true;
    }
    return false;
}

static void probe_tag_granule(CPUState* cpu, uint64_t addr, bool store) {
#ifdef CONFIG_USER_ONLY
    linux_user_access(cpu, aarch64_untag_user(addr), 16, store ? PROT_WRITE : PROT_READ);
#else
    /* Tag-only accesses check translation without reading or writing a device. */
    interp_data_address(cpu, addr, 16, store ? MMU_DATA_STORE : MMU_DATA_LOAD);
#endif
}

static bool transfer_tag(DisasContext* ctx, arg_ldst_tag* p, bool load, bool pair, bool zero) {
    if (!dc_isar_feature(aa64_mte_insns, ctx)) {
        return false;
    }
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    a64_check_sp(cpu, p->rn);
    uint64_t base = reg_sp(a, p->rn), addr = p->p ? base : base + p->imm;
    if (load) {
        probe_tag_granule(cpu, addr & ~UINT64_C(15), false);
        putreg(a, p->rt, reg(a, p->rt) & ~A64_ALLOCATION_TAG, 64);
    } else {
        if (addr & 15) {
            a64_alignment_fault(cpu, addr, true, false);
        }
        probe_tag_granule(cpu, addr, true);
        if (pair) {
            probe_tag_granule(cpu, addr + 16, true);
        }
        if (zero) {
            static const uint8_t zeros[32];
            interp_store_bytes(cpu, addr, zeros, pair ? 32 : 16);
        }
    }
    if (p->w) {
        putreg_sp(a, p->rn, base + p->imm, 64);
    }
    return true;
}

TRANS(LDG, transfer_tag(ctx, p, true, false, false))
TRANS(STG, transfer_tag(ctx, p, false, false, false))
TRANS(STZG, transfer_tag(ctx, p, false, false, true))
TRANS(ST2G, transfer_tag(ctx, p, false, true, false))
TRANS(STZ2G, transfer_tag(ctx, p, false, true, true))
TRANS(MSR_i_TCO, dc_isar_feature(aa64_mte_insns, ctx))

A64_HANDLER(STGP) {
    if (!dc_isar_feature(aa64_mte_insns, ctx)) {
        return false;
    }
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    a64_check_sp(cpu, p->rn);
    uint64_t base = reg_sp(a, p->rn), end = base + p->imm * 16, addr = p->p ? base : end;
    if (addr & 15) {
        a64_alignment_fault(cpu, addr, true, false);
    }
    store_integer_pair(cpu, addr, 8, reg(a, p->rt), reg(a, p->rt2));
    if (p->w) {
        putreg_sp(a, p->rn, end, 64);
    }
    return true;
}

static bool dc_zva(DisasContext* ctx) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    uint32_t i = ctx->insn;
    uint64_t x = reg(a, i & 31);
    if (!at_el1(cpu) && !INTERP_USER_ONLY && !(a->sctlr & (1U << 14))) {
        return system_register_trap(ctx, i);
    }
    uint64_t addr = x & ~63ULL; /* DC ZVA */
    static const uint8_t zero[64];
    interp_store_bytes(cpu, addr, zero, sizeof(zero));
    return true;
}

static bool cache_el0(DisasContext* ctx) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    uint32_t i = ctx->insn;
    /* DC CVAC/CVAU/CIVAC and IC IVAU. There are no instruction/data caches. */
    if (!at_el1(cpu) && !INTERP_USER_ONLY && !(a->sctlr & (1U << 26))) {
        return system_register_trap(ctx, i);
    }
    return true;
}

A64_HANDLER(SYS) {
    if (p->op0 >= 2) {
        return system_register(ctx);
    }
#ifdef CONFIG_USER_ONLY
    if (p->op0 == 1 && p->op1 == 3 && p->crn == 7 && p->crm == 7 && p->op2 <= 3 &&
        (p->op2 & 1) == p->l && dc_isar_feature(aa64_gcs, ctx)) {
        return a64_gcs_sys(ctx, p->op2, p->rt);
    }
#endif
    if (p->l) {
        return false;
    }
    if (p->op1 == 3 && p->crn == 7 && dc_isar_feature(aa64_mte_insns, ctx)) {
        if (p->crm == 4 && (p->op2 == 3 || p->op2 == 4)) { /* DC GVA / GZVA */
            if (p->op2 == 4) {
                return dc_zva(ctx);
            }
            CPUState* cpu = ctx->cpu;
            if (!INTERP_USER_ONLY && !at_el1(cpu) && !(cpu_env(cpu)->sctlr & (1U << 14))) {
                return system_register_trap(ctx, ctx->insn);
            }
            probe_tag_granule(cpu, reg(cpu_env(cpu), p->rt) & ~UINT64_C(15), true);
            return true;
        }
        if ((p->crm == 10 || p->crm == 12 || p->crm == 13 || p->crm == 14) &&
            (p->op2 == 3 || p->op2 == 5)) {
            return cache_el0(ctx);
        }
    }
    if (p->op1 == 3 && p->crn == 7 && p->op2 == 1) {
        switch (p->crm) {
        case 4:
            return dc_zva(ctx);
        case 12:   /* DC CVAP */
        case 13: { /* DC CVADP */
            if (!(p->crm == 12 ? dc_isar_feature(aa64_dcpop, ctx) : dc_isar_feature(aa64_dcpodp, ctx))) {
                return false;
            }
            CPUState* cpu = ctx->cpu;
            unsigned line_size = 4u << extract64(cpu_env(cpu)->cfg.model->ctr, 16, 4);
            uint64_t addr = reg(cpu_env(cpu), p->rt) & -(uint64_t)line_size;
#ifdef CONFIG_USER_ONLY
            linux_user_access(cpu, aarch64_untag_user(addr), line_size, PROT_READ);
#else
            if (!at_el1(cpu) && !(cpu_env(cpu)->sctlr & (1U << 26))) {
                return system_register_trap(ctx, ctx->insn);
            }
            interp_translate(cpu, addr, MMU_DATA_LOAD);
#endif
            return true;
        }
        case 5:
        case 10:
        case 11:
        case 14:
            return cache_el0(ctx);
        }
    }
    if (!at_el1(ctx->cpu)) {
        return false;
    }
    if (p->crn == 8) {
        interp_tlb_flush(ctx->cpu); /* Conservative full flush for TLBI operations. */
        return true;
    }
    return p->crn == 7;
}

#undef TRANS
#undef A64_HANDLER

static bool decode_word(void* opaque, uint32_t word, DecodedInsn* slot) {
    DisasContext* ctx = opaque;
    ctx->fill = slot;
    CPUState* cpu = ctx->cpu;
    /* SVE2.1 and SME2 multi-vector memory forms have their own prefix. */
    unsigned major = word >> 25;
    bool sve = (major & 15) == 2 || major == 0x50;
    bool sme = major == 2 || (major & 0x4f) == 0x40;
    if (cpu_env(cpu)->sme_vl && sme && a64_execute_sme(ctx, word)) {
        return true;
    }
    if (!sve) {
        return decode_a64(ctx, word);
    }
    if (cpu_env(cpu)->svcr & A64_SVCR_SM) {
        if (a64_sme_traps(ctx, A64_SVCR_SM, false)) {
            return true;
        }
    } else if (cpu_env(cpu)->sve_vl && sve_access_traps(ctx)) {
        return true;
    }
    return a64_execute_sve(cpu, word);
}

static _Noreturn void misaligned_fetch(CPUState* cpu, uint64_t pc) {
    if (INTERP_USER_ONLY) {
        a64_user_alignment_fault(cpu, pc);
    }
    aarch64_exception(cpu, 0x22, 0, pc);
}

static _Noreturn void illegal_word(CPUState* cpu, uint32_t insn) {
    qemu_log_mask(LOG_UNIMP | LOG_GUEST_ERROR,
                  "undefined pc=0x%" PRIx64 " insn=0x%08x\n", cpu_env(cpu)->pc, insn);
    if (INTERP_USER_ONLY) {
        a64_user_fault(cpu, SIGILL, ILL_ILLOPC, cpu_env(cpu)->pc, 0);
    }
    aarch64_exception(cpu, 0, 0, 0);
}

typedef DisasContext InterpInsnContext;

static inline DecodedInsn* record_word(CPUState* cpu, uint64_t pc, uint32_t bits) {
    return decoded_insn_slot(ARM_CPU(cpu)->decode_cache, pc);
}

static inline InterpInsnContext prepare_word(CPUState* cpu, uint32_t bits, uint64_t next_pc) {
    uint64_t pc = cpu_env(cpu)->pc;
    unsigned btype = (cpu_env(cpu)->pstate & A64_PSTATE_BTYPE) >> 10;
    if (btype && cpu_isar_feature(aa64_bti, cpu_env(cpu)) &&
        !bti_compatible(bits, btype, (cpu_env(cpu)->sctlr >> (at_el1(cpu) ? 36 : 35)) & 1) &&
        a64_guarded_page(cpu, pc)) {
        if (INTERP_USER_ONLY) {
            a64_user_fault(cpu, SIGILL, ILL_ILLOPC, pc, 0xd);
        }
        aarch64_exception(cpu, 0xd, btype, 0);
    }
    if (a64_streaming_without_fa64(cpu_env(cpu)) && a64_sme_requires_fa64(bits)) {
        if (INTERP_USER_ONLY) {
            a64_user_fault(cpu, SIGILL, ILL_ILLOPC, pc, 0x1d);
        }
        aarch64_exception(cpu, 0x1d, 1, 0);
    }
    return (InterpInsnContext){.cpu = cpu, .insn = bits, .next_pc = next_pc, .btype = btype};
}

static inline uint64_t finish_word(InterpInsnContext* ctx) {
    if (unlikely(ctx->trap_fp)) {
        aarch64_exception(ctx->cpu, 7, 0x01e00000, 0);
    }
    if (ctx->btype && !ctx->preserve_btype && !ctx->exception_taken) {
        cpu_env(ctx->cpu)->pstate &= ~A64_PSTATE_BTYPE;
    }
    return ctx->next_pc;
}

#include "accel/interp/word-step.c.inc"
