#include "qemu/osdep.h"
#include "sse2.h"
#include "x87.h"

/* Legacy and VEX encodings in the 0F floating-point and SIMD map. */
enum { REG = 32, MEM = 64, IMM = 128 };
static const uint8_t sse_form[256][4] = {
/* Legacy 0F map from QEMU tests/tcg/i386/x86.csv (MMX, SSE, SSE2).
 * Columns: no mandatory prefix, 66, F3, F2. Nonzero entries describe
 * the memory width and ModR/M or immediate constraints. */
    [0x10] = { 16, 16, 4, 8 },
    [0x11] = { 16, 16, 4, 8 },
    [0x12] = { 8, 8|MEM, 16, 8 },
    [0x13] = { 8|MEM, 8|MEM, 0, 0 },
    [0x14] = { 16, 16, 0, 0 },
    [0x15] = { 16, 16, 0, 0 },
    [0x16] = { 8, 8|MEM, 16, 0 },
    [0x17] = { 8|MEM, 8|MEM, 0, 0 },
    [0x28] = { 16, 16, 0, 0 },
    [0x29] = { 16, 16, 0, 0 },
    [0x2a] = { 8, 8, 4, 4 },
    [0x2b] = { 16|MEM, 16|MEM, 4|MEM, 8|MEM },
    [0x2c] = { 8, 16, 4, 8 },
    [0x2d] = { 8, 16, 4, 8 },
    [0x2e] = { 4, 8, 0, 0 },
    [0x2f] = { 4, 8, 0, 0 },
    [0x50] = { 1|REG, 1|REG, 0, 0 },
    [0x51] = { 16, 16, 4, 8 },
    [0x52] = { 16, 0, 4, 0 },
    [0x53] = { 16, 0, 4, 0 },
    [0x54] = { 16, 16, 0, 0 },
    [0x55] = { 16, 16, 0, 0 },
    [0x56] = { 16, 16, 0, 0 },
    [0x57] = { 16, 16, 0, 0 },
    [0x58] = { 16, 16, 4, 8 },
    [0x59] = { 16, 16, 4, 8 },
    [0x5a] = { 8, 16, 4, 8 },
    [0x5b] = { 16, 16, 16, 0 },
    [0x5c] = { 16, 16, 4, 8 },
    [0x5d] = { 16, 16, 4, 8 },
    [0x5e] = { 16, 16, 4, 8 },
    [0x5f] = { 16, 16, 4, 8 },
    [0x60] = { 4, 16, 0, 0 },
    [0x61] = { 4, 16, 0, 0 },
    [0x62] = { 4, 16, 0, 0 },
    [0x63] = { 8, 16, 0, 0 },
    [0x64] = { 8, 16, 0, 0 },
    [0x65] = { 8, 16, 0, 0 },
    [0x66] = { 8, 16, 0, 0 },
    [0x67] = { 8, 16, 0, 0 },
    [0x68] = { 8, 16, 0, 0 },
    [0x69] = { 8, 16, 0, 0 },
    [0x6a] = { 8, 16, 0, 0 },
    [0x6b] = { 8, 16, 0, 0 },
    [0x6c] = { 0, 16, 0, 0 },
    [0x6d] = { 0, 16, 0, 0 },
    [0x6e] = { 4, 4, 0, 0 },
    [0x6f] = { 8, 16, 16, 0 },
    [0x70] = { 8|IMM, 16|IMM, 16|IMM, 16|IMM },
    [0x71] = { 1|REG|IMM, 1|REG|IMM, 0, 0 },
    [0x72] = { 1|REG|IMM, 1|REG|IMM, 0, 0 },
    [0x73] = { 1|REG|IMM, 1|REG|IMM, 0, 0 },
    [0x74] = { 8, 16, 0, 0 },
    [0x75] = { 8, 16, 0, 0 },
    [0x76] = { 8, 16, 0, 0 },
    [0x78] = { 0, 1|REG|IMM, 0, 1|REG|IMM },
    [0x79] = { 0, 1|REG, 0, 1|REG },
    [0x7c] = { 0, 16, 0, 16 },
    [0x7d] = { 0, 16, 0, 16 },
    [0x7e] = { 4, 4, 8, 0 },
    [0x7f] = { 8, 16, 16, 0 },
    [0xc2] = { 16|IMM, 16|IMM, 4|IMM, 8|IMM },
    [0xc3] = { 4|MEM, 0, 0, 0 },
    [0xc4] = { 2|IMM, 2|IMM, 0, 0 },
    [0xc5] = { 1|REG|IMM, 1|REG|IMM, 0, 0 },
    [0xc6] = { 16|IMM, 16|IMM, 0, 0 },
    [0xd0] = { 0, 16, 0, 16 },
    [0xd1] = { 8, 16, 0, 0 },
    [0xd2] = { 8, 16, 0, 0 },
    [0xd3] = { 8, 16, 0, 0 },
    [0xd4] = { 8, 16, 0, 0 },
    [0xd5] = { 8, 16, 0, 0 },
    [0xd6] = { 0, 8, 1|REG, 1|REG },
    [0xd7] = { 1|REG, 1|REG, 0, 0 },
    [0xd8] = { 8, 16, 0, 0 },
    [0xd9] = { 8, 16, 0, 0 },
    [0xda] = { 8, 16, 0, 0 },
    [0xdb] = { 8, 16, 0, 0 },
    [0xdc] = { 8, 16, 0, 0 },
    [0xdd] = { 8, 16, 0, 0 },
    [0xde] = { 8, 16, 0, 0 },
    [0xdf] = { 8, 16, 0, 0 },
    [0xe0] = { 8, 16, 0, 0 },
    [0xe1] = { 8, 16, 0, 0 },
    [0xe2] = { 8, 16, 0, 0 },
    [0xe3] = { 8, 16, 0, 0 },
    [0xe4] = { 8, 16, 0, 0 },
    [0xe5] = { 8, 16, 0, 0 },
    [0xe6] = { 0, 16, 8, 16 },
    [0xe7] = { 8|MEM, 16|MEM, 0, 0 },
    [0xe8] = { 8, 16, 0, 0 },
    [0xe9] = { 8, 16, 0, 0 },
    [0xea] = { 8, 16, 0, 0 },
    [0xeb] = { 8, 16, 0, 0 },
    [0xec] = { 8, 16, 0, 0 },
    [0xed] = { 8, 16, 0, 0 },
    [0xee] = { 8, 16, 0, 0 },
    [0xef] = { 8, 16, 0, 0 },
    [0xf0] = { 0, 0, 0, 16|MEM },
    [0xf1] = { 8, 16, 0, 0 },
    [0xf2] = { 8, 16, 0, 0 },
    [0xf3] = { 8, 16, 0, 0 },
    [0xf4] = { 8, 16, 0, 0 },
    [0xf5] = { 8, 16, 0, 0 },
    [0xf6] = { 8, 16, 0, 0 },
    [0xf7] = { 1|REG, 1|REG, 0, 0 },
    [0xf8] = { 8, 16, 0, 0 },
    [0xf9] = { 8, 16, 0, 0 },
    [0xfa] = { 8, 16, 0, 0 },
    [0xfb] = { 8, 16, 0, 0 },
    [0xfc] = { 8, 16, 0, 0 },
    [0xfd] = { 8, 16, 0, 0 },
    [0xfe] = { 8, 16, 0, 0 },
};

X86Vector x86_simd_reg(const CPUArchState *a, unsigned reg, bool mmx)
{
    if (!mmx)
        return *x86_vec(a, reg);
    return (X86Vector){.q = {x86_fp(a, reg & 7).low}};
}

void x86_simd_write(CPUArchState *a, unsigned reg, bool mmx, const X86Vector *value,
                    unsigned vex_width)
{
    if (mmx) {
        *x86_fp_dest(a, reg & 7) = make_floatx80(0xffff, value->q[0]);
    } else {
        X86Vector *dst = x86_vec_dest(a, reg);
        /* Constant sizes let the host compiler inline the common XMM
         * and YMM writes. Legacy SSE preserves the upper lanes. */
        switch (vex_width) {
        case 0:
            memcpy(dst->b, value->b, 16);
            break;
        case 16:
            memcpy(dst->b, value->b, 16);
            memset(dst->b + 16, 0, sizeof(dst->b) - 16);
            break;
        case 32:
            memcpy(dst->b, value->b, 32);
            memset(dst->b + 32, 0, sizeof(dst->b) - 32);
            break;
        default:
            memcpy(dst->b, value->b, vex_width);
            memset(dst->b + vex_width, 0, sizeof(dst->b) - vex_width);
            break;
        }
    }
}

static X86Vector load_vector(CPUState *cpu, uint64_t ea, unsigned n, unsigned alignment)
{
    X86Vector v = {0};
    if (alignment && (ea & (alignment - 1))) {
        x86_fault(cpu, 13, 0);
    }
    if (n > 8) {
        interp_load_words(cpu, ea, v.q, n);
    } else {
        v.q[0] = cpu_ld(cpu, ea, n);
    }
    return v;
}

static void store_vector(CPUState *cpu, uint64_t ea, unsigned n, const X86Vector *v, unsigned alignment)
{
    if (alignment && (ea & (alignment - 1))) {
        x86_fault(cpu, 13, 0);
    }
    if (n > 8) {
        interp_store_words(cpu, ea, v->q, n);
    } else {
        cpu_st(cpu, ea, n, v->q[0]);
    }
}

X86Vector x86_simd_load(DisasContext *d, Operand rm, unsigned n, bool mmx, unsigned alignment)
{
    return rm.mem ? load_vector(d->cpu, x86_operand_address(d, rm), n, alignment)
                  : x86_simd_reg(cpu_env(d->cpu), rm.reg, mmx);
}

void x86_simd_store(DisasContext *d, Operand rm, unsigned n, X86Vector v, unsigned alignment)
{
    store_vector(d->cpu, x86_operand_address(d, rm), n, &v, alignment);
}

static void check_sse(CPUState *cpu, bool mmx)
{
    CPUArchState *a = cpu_env(cpu);
    if ((a->cr[0] & 4) || (!mmx && !(a->cr[4] & 0x200))) {
        x86_undefined_instruction(cpu);
    }
    if (a->cr[0] & 8) {
        x86_fault(cpu, 7, 0);
    }
}

void x86_avx_check(CPUState *cpu)
{
    const CPUArchState *a = cpu_env(cpu);

    if (!x86_has(a, X86_FEAT_AVX) || !(a->cr[4] & X86_CR4_OSXSAVE) ||
        (a->xcr0 & X86_XSTATE_AVX) != X86_XSTATE_AVX || (a->cr[0] & 4)) {
        x86_undefined_instruction(cpu);
    }
    if (a->cr[0] & 8) {
        x86_fault(cpu, 7, 0);
    }
}

void x86_mmx_enter(CPUArchState *a)
{
    fp_set_top(a, 0);
    a->fp_valid = 0xff;
}

bool x86_is_sse_opcode(unsigned op)
{
    const uint8_t *forms = sse_form[op];
    return forms[0] || forms[1] || forms[2] || forms[3];
}

/* For VEX encodings, unused vvvv bits are reserved. Some scalar moves use
 * vvvv for the preserved source lanes only in the register form. */
static bool vex_has_source(unsigned op, bool scalar, bool mem, unsigned pp)
{
    switch (op) {
    case 0x10: case 0x11:
        return scalar && !mem;
    case 0x12: case 0x16:
        return pp < X86_PREFIX_F3;
    case 0x51: case 0x52: case 0x53: case 0x5a:
        return scalar;
    case 0x13: case 0x17: case 0x28: case 0x29: case 0x2b: case 0x2c:
    case 0x2d: case 0x2e: case 0x2f: case 0x50: case 0x5b: case 0x6e:
    case 0x6f: case 0x70: case 0x7e: case 0x7f: case 0xc5: case 0xd6:
    case 0xd7: case 0xe6: case 0xe7: case 0xf0: case 0xf7:
        return false;
    default:
        return true;
    }
}

static bool vex_width_128(unsigned op, bool scalar, unsigned pp)
{
    switch (op) {
    case 0x10: case 0x11:
        return scalar;
    case 0x12: case 0x16:
        return pp < X86_PREFIX_F3;
    case 0x13: case 0x17: case 0x2a: case 0x2c: case 0x2d: case 0x2e:
    case 0x2f: case 0x6e: case 0x7e: case 0xc4: case 0xc5: case 0xd6:
    case 0xf7:
        return true;
    case 0x51: case 0x52: case 0x53: case 0x58: case 0x59: case 0x5a:
    case 0x5c: case 0x5d: case 0x5e: case 0x5f: case 0xc2:
        return scalar;
    default:
        return false;
    }
}

static unsigned simd_alignment(unsigned op, unsigned pp, unsigned n, bool vex)
{
    bool unaligned = op == 0x10 || op == 0x11 || op == 0xf0 ||
                     ((op == 0x6f || op == 0x7f) && pp == X86_PREFIX_F3);
    bool aligned_move = op == 0x28 || op == 0x29 || op == 0x2b ||
                        op == 0x6f || op == 0x7f || op == 0xe7;
    return !unaligned && n >= 16 && (!vex || aligned_move) ? n : 0;
}

static void zero_vectors(CPUArchState *a, bool all)
{
    unsigned regs = a->long_mode ? 16 : 8;
    if (all) {
        memset(x86_vec_dest(a, 0), 0, regs * sizeof(X86Vector));
    } else {
        for (unsigned i = 0; i < regs; i++) {
            X86Vector *dst = x86_vec_dest(a, i);
            memset(dst->b + 16, 0, sizeof(dst->b) - 16);
        }
    }
}

static unsigned simd_movemask(const X86Vector *src, unsigned bytes, unsigned lane)
{
    unsigned bits = 0;
    for (unsigned i = 0; i < bytes / lane; i++) {
        bits |= (unsigned)(vec_lane(src, i, lane) >> (8 * lane - 1)) << i;
    }
    return bits;
}

/* AVX permits 256-bit floating point and moves, including VMOVDQU.
 * The wide packed integer operations in map 0F require AVX2. */
static void check_vex_0f(CPUState *cpu, unsigned op, bool wide_vector)
{
    if (wide_vector && !x86_has(cpu_env(cpu), X86_FEAT_AVX2)) {
        switch (op) {
        case 0x60 ... 0x6d: case 0x70 ... 0x76:
        case 0xd1 ... 0xd5: case 0xd7 ... 0xe5: case 0xe8 ... 0xef:
        case 0xf1 ... 0xfe:
            x86_undefined_instruction(cpu);
        }
    }
    x86_avx_check(cpu);
}

/* Only encoding decisions are cached. CR0, CR4 and XCR0 can change
 * between visits to the same instruction. */
static inline void check_packed(CPUState *cpu, const X86DecodedInsn *insn)
{
    if (insn->simd.vex_width) {
        x86_check_vex_mode(cpu);
        check_vex_0f(cpu, insn->operation, insn->simd.vex_width == 32);
    } else {
        check_sse(cpu, false);
    }
}

static inline X86Vector packed_source(CPUState *cpu, const X86DecodedInsn *insn, uint64_t next)
{
    if (!insn->has_address) {
        return *x86_vec(cpu_env(cpu), insn->src);
    }
    return load_vector(cpu, x86_replay_address(cpu, insn, next), insn->size, insn->simd.alignment);
}

static uint64_t replay_zero(CPUState *cpu, const X86DecodedInsn *insn, uint64_t next)
{
    check_packed(cpu, insn);
    zero_vectors(cpu_env(cpu), insn->size == 32);
    return next;
}

static uint64_t replay_movemask(CPUState *cpu, const X86DecodedInsn *insn, uint64_t next)
{
    check_packed(cpu, insn);
    unsigned mask = simd_movemask(x86_vec(cpu_env(cpu), insn->src), insn->size, 1);
    x86_set_gpr(cpu_env(cpu), insn->dst, mask);
    return next;
}

static uint64_t replay_vector_move(CPUState *cpu, const X86DecodedInsn *insn, uint64_t next)
{
    check_packed(cpu, insn);
    X86Vector src = packed_source(cpu, insn, next);
    x86_simd_write(cpu_env(cpu), insn->dst, false, &src, insn->simd.vex_width);
    return next;
}

static uint64_t replay_vector_store(CPUState *cpu, const X86DecodedInsn *insn, uint64_t next)
{
    check_packed(cpu, insn);
    uint64_t addr = x86_replay_address(cpu, insn, next);
    store_vector(cpu, addr, insn->size, x86_vec(cpu_env(cpu), insn->src), insn->simd.alignment);
    return next;
}

static uint64_t replay_packed_int(CPUState *cpu, const X86DecodedInsn *insn, uint64_t next)
{
    check_packed(cpu, insn);
    X86Vector right = packed_source(cpu, insn, next), out;
    x86_sse_packed_int(insn->operation, insn->size, &out, x86_vec(cpu_env(cpu), insn->simd.left), &right);
    x86_simd_write(cpu_env(cpu), insn->dst, false, &out, insn->simd.vex_width);
    return next;
}

static void shift_immediate(CPUState *cpu, unsigned op, unsigned group, unsigned count,
                            unsigned bytes, const X86Vector *src, X86Vector *out)
{
    if (op == 0x73 && bytes >= 16 && (group == 3 || group == 7)) {
        /* PSRLDQ/PSLLDQ shift each 128-bit lane independently. */
        *out = (X86Vector){0};
        if (count < 16) {
            for (unsigned i = 0; i < bytes; i += 16) {
                memcpy(out->b + i + (group == 7 ? count : 0),
                       src->b + i + (group == 3 ? count : 0), 16 - count);
            }
        }
    } else if (group == 2 || group == 6 || (group == 4 && op != 0x73)) {
        x86_sse_packed_shift(out, src, bytes, 2U << (op - 0x71), count, group);
    } else {
        x86_undefined_instruction(cpu);
    }
}

static uint64_t replay_packed_shift(CPUState *cpu, const X86DecodedInsn *insn, uint64_t next)
{
    check_packed(cpu, insn);
    X86Vector out;
    shift_immediate(cpu, insn->operation, insn->simd.group, insn->simd.control,
                    insn->size, x86_vec(cpu_env(cpu), insn->src), &out);
    x86_simd_write(cpu_env(cpu), insn->dst, false, &out, insn->simd.vex_width);
    return next;
}

static uint64_t replay_mov_gp(CPUState *cpu, const X86DecodedInsn *insn, uint64_t next)
{
    check_packed(cpu, insn);
    CPUArchState *a = cpu_env(cpu);
    unsigned n = insn->simd.gp_size;
    uint64_t addr = insn->has_address ? x86_replay_address(cpu, insn, next) : 0;
    /* The ModR/M reg field names the vector in either direction. */
    if (insn->operation == 0x6e) {
        uint64_t value = insn->has_address ? cpu_ld(cpu, addr, n)
                                           : x86_gpr_read(a, insn->src, n, 0);
        X86Vector out = { .q = { value } };
        x86_simd_write(a, insn->dst, false, &out, insn->simd.vex_width);
    } else {
        uint64_t value = x86_vec(a, insn->dst)->q[0];
        if (insn->has_address) {
            cpu_st(cpu, addr, n, value & mask(n));
        } else {
            x86_gpr_write(a, insn->src, n, 0, value);
        }
    }
    return next;
}

static uint64_t replay_move_half(CPUState *cpu, const X86DecodedInsn *insn, uint64_t next)
{
    check_packed(cpu, insn);
    CPUArchState *a = cpu_env(cpu);
    X86Vector out = *x86_vec(a, insn->simd.left);
    unsigned high = insn->operation == 0x16;
    out.q[high] = x86_vec(a, insn->src)->q[!high];
    x86_simd_write(a, insn->dst, false, &out, insn->simd.vex_width);
    return next;
}

/* Select only forms whose operand banks and widths are known at decode. */
bool x86_prepare_simd(X86DecodedInsn *insn, unsigned op, unsigned pp, const X86Vex *vex)
{
    switch (op) {
    case 0x77: /* VZEROUPPER/VZEROALL */
        if (!vex || pp || vex->vvvv) {
            return false;
        }
        insn->execute = replay_zero;
        break;
    case 0x10: case 0x11: case 0x28: case 0x29: /* MOVUPS/PD, MOVAPS/PD */
    case 0x6f: case 0x7f: /* MOVDQA/MOVDQU */
        if (sse_form[op][pp] != 16 || (vex && vex->vvvv)) {
            return false;
        }
        insn->execute = replay_vector_move;
        if (op == 0x11 || op == 0x29 || op == 0x7f) {
            /* Normalize the reversed ModR/M operands of a store. */
            unsigned reg = insn->dst;
            insn->dst = insn->src;
            insn->src = reg;
            if (insn->has_address) {
                insn->execute = replay_vector_store;
            }
        }
        break;
    case 0x6e: case 0x7e: /* MOVD/MOVQ */
        if (pp != X86_PREFIX_66 || (vex && (vex->vector256 || vex->vvvv))) {
            return false;
        }
        insn->execute = replay_mov_gp;
        break;
    case 0x12: case 0x16: /* MOVHLPS/MOVLHPS */
        if (pp || insn->has_address || (vex && vex->vector256)) {
            return false;
        }
        insn->execute = replay_move_half;
        insn->simd.left = vex ? vex->vvvv : insn->dst;
        break;
    case 0x71: case 0x72: case 0x73:
        if (pp != X86_PREFIX_66 || insn->has_address) {
            return false;
        }
        insn->execute = replay_packed_shift;
        insn->simd.group = insn->dst & 7;
        insn->dst = vex ? vex->vvvv : insn->src;
        break;
    case 0xd7: /* PMOVMSKB */
        if (pp != X86_PREFIX_66 || insn->has_address || (vex && vex->vvvv)) {
            return false;
        }
        insn->execute = replay_movemask;
        break;
    case 0x74: case 0x75: case 0x76: /* PCMPEQ */
    case 0xdb: case 0xdf: case 0xeb: case 0xef: /* PAND/PANDN/POR/PXOR */
    case 0xd4: case 0xf8 ... 0xfe: /* PADD/PSUB */
        if (pp != X86_PREFIX_66) {
            return false;
        }
        insn->execute = replay_packed_int;
        insn->simd.left = vex ? vex->vvvv : insn->dst;
        break;
    default:
        return false;
    }
    insn->operation = op;
    insn->size = vex && vex->vector256 ? 32 : 16;
    insn->simd.vex_width = vex ? insn->size : 0;
    insn->simd.alignment = simd_alignment(op, pp, insn->size, vex != NULL);
    return true;
}

static void execute_simd_0f(DisasContext *d, unsigned op, unsigned pp, const X86Vex *vex)
{
    CPUState *cpu = d->cpu;
    CPUArchState *a = cpu_env(cpu);
    unsigned form = sse_form[op][pp], n = form & 31;
    bool mmx = !pp && ((op >= 0x60 && op <= 0x7f) || op == 0xc4 || op == 0xc5 || op >= 0xd1);
    bool sse3 = ((op == 0x12 || op == 0x16) && pp >= X86_PREFIX_F3) ||
                op == 0x7c || op == 0x7d || op == 0xd0 || op == 0xf0;
    bool scalar = pp >= X86_PREFIX_F3;
    bool legacy_conversion = (op == 0x2a || op == 0x2c || op == 0x2d) && !scalar;
    bool bitfield = op == 0x78 || op == 0x79;
    bool sse4a = bitfield || (op == 0x2b && scalar);

    if (!form || d->lock || (sse3 && !x86_has(a, X86_FEAT_SSE3)) ||
        (sse4a && !x86_has(a, X86_FEAT_SSE4A)) ||
        (vex && (mmx || bitfield || legacy_conversion || op == 0xc3 ||
                 (op == 0xd6 && pp != X86_PREFIX_66)))) {
        x86_undefined_instruction(cpu);
    }
    if (vex) {
        check_vex_0f(cpu, op, vex->vector256);
    } else if (op != 0xc3) {
        check_sse(cpu, mmx);
    }

    Operand rm = x86_decode_modrm(d);
    unsigned reg = reg_field(d, rm), gp = (d->rex & 8) ? 8 : 4;
#ifdef X86_HAVE_APX
    if (d->rex2) {
        /* REX2 extends integer registers and addressing, but legacy XMM operands have 16 registers. */
        bool reg_is_gpr = op == 0x50 || op == 0xc3 || op == 0xc5 || op == 0xd7 ||
                          (scalar && (op == 0x2c || op == 0x2d));
        bool rm_is_gpr = (scalar && op == 0x2a) || op == 0x6e || op == 0xc4 ||
                         (op == 0x7e && pp != X86_PREFIX_F3);
        if (!reg_is_gpr) {
            reg &= 15;
        }
        if (!rm_is_gpr) {
            rm.reg &= 15;
        }
    }
#endif
    if ((rm.mem && (form & REG)) || (!rm.mem && (form & MEM))) {
        x86_undefined_instruction(cpu);
    }
    unsigned ctl = form & IMM ? x86_fetch(d, 1) : 0;
    bool dbl = pp == X86_PREFIX_66 || pp == X86_PREFIX_F2;
    unsigned bytes = mmx ? 8 : 16;
    bool has_source = vex && vex_has_source(op, scalar, rm.mem, pp);

    if (vex && !has_source && vex->vvvv) {
        x86_undefined_instruction(cpu);
    }
    bool only_128 = vex_width_128(op, scalar, pp);
    if (vex && vex->vector256 && only_128 &&
        !(scalar && op != 0x7e) && op != 0x2e && op != 0x2f) {
        x86_undefined_instruction(cpu);
    }
    if (vex && vex->vector256 && !only_128) {
        bytes = 32;
        /* Packed shift counts always use an XMM/m128 operand. */
        if (op == 0x5a && pp == X86_PREFIX_NONE) {
            n = 16;
        } else if (op == 0xe6 && pp == X86_PREFIX_F3) {
            n = 16;
        } else if (!(op >= 0xd1 && op <= 0xd3) && op != 0xe1 && op != 0xe2 &&
                   !(op >= 0xf1 && op <= 0xf3)) {
            n = n == 16 || (op == 0x12 && pp == X86_PREFIX_F2) ? 32 : n;
        }
    }

    unsigned alignment = simd_alignment(op, pp, n, vex != NULL);
    unsigned vex_width = vex ? bytes : 0;
    X86Vector dst = x86_simd_reg(a, reg, mmx);
    X86Vector left = has_source ? *x86_vec(a, vex->vvvv) : dst;
    X86Vector src, out = left;
    float_status fs = x86_sse_status(a->mxcsr);

    /* Stores and mixed-bank moves select the source and destination banks
     * explicitly. In particular MOVSS/MOVSD clear upper XMM bits only on
     * loads from memory. They preserve them on register-register moves. */
    switch (op) {
    case 0x11:
    case 0x29:
    case 0x2b:
    case 0x7f:
    case 0xe7:
        if (rm.mem) {
            x86_simd_store(d, rm, n, dst, alignment);
        } else {
            out = vex ? left : x86_simd_reg(a, rm.reg, mmx);
            memcpy(out.b, dst.b, n);
            x86_simd_write(a, rm.reg, mmx, &out, vex_width);
        }
        goto done;
    case 0x13:
    case 0x17:
        cpu_st(cpu, x86_operand_address(d, rm), 8, dst.q[op == 0x17]);
        goto done;
    case 0xc3: /* MOVNTI */
        x86_write_operand(d, rm, gp, x86_gpr(a, reg));
        return;
    case 0x6e:
        out = (X86Vector){.q = {x86_read_operand(d, rm, gp)}};
        break;
    case 0x7e:
        if (pp != 2) {
            x86_write_operand(d, rm, gp, dst.q[0]);
            goto done;
        }
        src = x86_simd_load(d, rm, 8, false, 0);
        out = (X86Vector){.q = {src.q[0]}};
        break;
    case 0xd6:
        if (pp == 1) {
            out.q[1] = 0;
            if (rm.mem)
                x86_simd_store(d, rm, 8, out, 0);
            else
                x86_simd_write(a, rm.reg, false, &out, vex_width);
        } else {
            /* F2 MOVDQ2Q mm,xmm; F3 MOVQ2DQ xmm,mm. */
            src = x86_simd_reg(a, rm.reg, pp == 2);
            out = (X86Vector){.q = {src.q[0]}};
            x86_simd_write(a, reg, pp == 3, &out, vex_width);
            mmx = true;
        }
        goto done;
    case 0xc4:
        out.w[ctl & (bytes / 2 - 1)] = x86_read_operand(d, rm, 2);
        break;
    case 0xc5:
        src = x86_simd_reg(a, rm.reg, mmx);
        reg_write(d, reg, 4, src.w[ctl & (bytes / 2 - 1)]);
        goto done;
    case 0x78: case 0x79: { /* SSE4a EXTRQ and INSERTQ */
        bool insert = pp == X86_PREFIX_F2;
        bool immediate = op == 0x78;
        if (immediate && !insert && rm.group) {
            x86_undefined_instruction(cpu);
        }
        X86Vector args = *x86_vec(a, rm.reg);
        uint64_t control = immediate ? ctl | (x86_fetch(d, 1) << 8) :
                           args.q[insert];
        unsigned length = control & 63, shift = (control >> 8) & 63;
        uint64_t field = length ? (UINT64_C(1) << length) - 1 : UINT64_MAX;
        unsigned target = immediate && !insert ? rm.reg : reg;
        uint64_t old = x86_vec(a, target)->q[0];

        x86_vec_dest(a, target)->q[0] = insert ? (old & ~(field << shift)) |
                                      ((args.q[0] & field) << shift) :
                                      (old >> shift) & field;
        return;
    }
    case 0x2a:
        if (scalar) {
            int64_t x = sext(x86_read_operand(d, rm, gp), gp);
            if (dbl)
                out.q[0] = int64_to_float64(x, &fs);
            else
                out.l[0] = int64_to_float32(x, &fs);
        } else {
            src = x86_simd_load(d, rm, 8, true, 0);
            for (unsigned i = 0; i < 2; i++) {
                if (dbl)
                    out.q[i] = int32_to_float64((int32_t)src.l[i], &fs);
                else
                    out.l[i] = int32_to_float32((int32_t)src.l[i], &fs);
            }
        }
        x86_sse_exceptions(cpu, &fs);
        x86_simd_write(a, reg, false, &out, vex_width);
        mmx = !scalar && !rm.mem;
        goto done;
    case 0x2c:
    case 0x2d:
        src = x86_simd_load(d, rm, n, false, alignment);
        if (scalar) {
            uint64_t r = x86_sse_to_int(src.q[0], dbl, gp == 8, op == 0x2c, false, &fs);
            x86_sse_exceptions(cpu, &fs);
            reg_write(d, reg, gp, r);
        } else {
            for (unsigned i = 0; i < 2; i++)
                out.l[i] = x86_sse_to_int(dbl ? src.q[i] : src.l[i], dbl, false, op == 0x2c,
                                          false, &fs);
            x86_sse_exceptions(cpu, &fs);
            x86_simd_write(a, reg, true, &out, vex_width);
            mmx = true;
        }
        goto done;
    case 0x71: case 0x72: case 0x73:
        src = x86_simd_reg(a, rm.reg, mmx);
        shift_immediate(cpu, op, rm.group, ctl, bytes, &src, &out);
        x86_simd_write(a, vex ? vex->vvvv : rm.reg, mmx, &out, vex_width);
        goto done;
    default:
        src = x86_simd_load(d, rm, n, mmx, alignment);
        switch (op) {
        case 0x10:
            if (rm.mem)
                out = (X86Vector){0};
            memcpy(out.b, src.b, n);
            break;
        case 0x12:
        case 0x16:
            if (pp == X86_PREFIX_F3) {
                for (unsigned i = 0; i < bytes / 4; i++) {
                    out.l[i] = src.l[(i & ~1U) | (op == 0x16)];
                }
            } else if (pp == X86_PREFIX_F2) {
                for (unsigned i = 0; i < bytes / 8; i++) {
                    out.q[i] = src.q[i & ~1U];
                }
            } else if (op == 0x12) {
                out.q[0] = src.q[rm.mem ? 0 : 1];
            } else {
                out.q[1] = src.q[0];
            }
            break;
        case 0x14:
        case 0x15:
            x86_sse_packed_int((dbl ? 0x6c : 0x62) + (op == 0x15 ? (dbl ? 1 : 8) : 0), bytes, &out, &left,
                               &src);
            break;
        case 0x28:
        case 0x6f:
        case 0xf0:
            out = src;
            break;
        case 0x2e:
        case 0x2f:
            x86_sse_compare_flags(cpu, dst.q[0], src.q[0], dbl ? 8 : 4,
                                  op == 0x2e, false, false, false);
            return;
        case 0x50:
        case 0xd7: {
            unsigned lane = op == 0xd7 ? 1 : dbl ? 8 : 4;
            reg_write(d, reg, 4, simd_movemask(&src, bytes, lane));
            goto done;
        }
        case 0x51:
        case 0x58:
        case 0x59:
        case 0x5c:
        case 0x5d:
        case 0x5e:
        case 0x5f:
        case 0xc2:
            for (unsigned i = 0; i < (scalar ? 1U : bytes / (dbl ? 8 : 4)); i++) {
                if (dbl)
                    out.q[i] = x86_sse_f64(op, left.q[i], src.q[i], vex ? ctl & 31 : ctl & 7, &fs);
                else
                    out.l[i] = x86_sse_f32(op, left.l[i], src.l[i], vex ? ctl & 31 : ctl & 7, &fs);
            }
            break;
        case 0x52:
        case 0x53:
            for (unsigned i = 0; i < (scalar ? 1U : bytes / 4); i++)
                out.l[i] = x86_sse_estimate(src.l[i], op == 0x52);
            break;
        case 0x54: case 0x55: case 0x56: case 0x57:
            {
            static const uint8_t logical[] = { 0xdb, 0xdf, 0xeb, 0xef };
            x86_sse_packed_int(logical[op - 0x54], bytes, &out, &left, &src);
            }
            break;
        case 0x5a:
            if (!scalar) {
                out = (X86Vector){0};
            }
            for (unsigned i = 0; i < (scalar ? 1U : bytes / 8); i++) {
                if (dbl) {
                    out.l[i] = float64_to_float32(src.q[i], &fs);
                } else {
                    out.q[i] = float32_to_float64(src.l[i], &fs);
                }
            }
            break;
        case 0x5b:
            for (unsigned i = 0; i < bytes / 4; i++) {
                out.l[i] = pp ? x86_sse_to_int(src.l[i], false, false, pp == 2, false, &fs)
                              : int32_to_float32((int32_t)src.l[i], &fs);
            }
            break;
        case 0xe6:
            out = (X86Vector){0};
            for (unsigned i = 0; i < bytes / 8; i++) {
                if (pp == 2) {
                    out.q[i] = int32_to_float64((int32_t)src.l[i], &fs);
                } else {
                    out.l[i] = x86_sse_to_int(src.q[i], true, false, pp == 1, false, &fs);
                }
            }
            break;
        case 0x70:
            if (pp == X86_PREFIX_66) {
                x86_shuffle_dwords(&out, &src, bytes, ctl);
            } else {
                x86_shuffle_words(&out, &src, bytes, ctl, pp == X86_PREFIX_F3);
            }
            break;
        case 0xc6:
            x86_shuffle_fp(&out, &left, &src, bytes, dbl ? 8 : 4, ctl);
            break;
        case 0x7c: case 0x7d: case 0xd0:
            for (unsigned i = 0; i < bytes / 16; i++) {
                bool pd = pp == X86_PREFIX_66;
                unsigned count = pd ? 2 : 4;
                for (unsigned j = 0; j < count; j++) {
                    unsigned k = i * count + j;
                    unsigned first = k, second = k;
                    const X86Vector *v = &left, *w = &src;
                    bool sub = op == 0x7d;
                    if (op == 0xd0) {
                        sub = !(j & 1);
                    } else {
                        v = w = j < count / 2 ? &left : &src;
                        first = i * count + (2 * j) % count;
                        second = first + 1;
                    }
                    if (pd) {
                        out.q[k] = x86_sse_f64(sub ? 0x5c : 0x58, v->q[first], w->q[second], 0, &fs);
                    } else {
                        out.l[k] = x86_sse_f32(sub ? 0x5c : 0x58, v->l[first], w->l[second], 0, &fs);
                    }
                }
            }
            break;
        case 0xf7: {
            uint64_t di = reg_read(d, R_DI, d->addr_size);
            uint64_t ea = linear_address(a, d->segment < 0 ? S_DS : d->segment, di);
            for (unsigned i = 0; i < bytes; i++) {
                if (src.b[i] & 0x80)
                    cpu_st(cpu, ea + i, 1, dst.b[i]);
            }
            goto done;
        }
        default:
            x86_sse_packed_int(op, bytes, &out, &left, &src);
            break;
        }
        x86_sse_exceptions(cpu, &fs);
    }
    x86_simd_write(a, reg, mmx, &out, vex_width);
done:
    if (mmx) {
        x86_mmx_enter(a);
    }
}

void x86_execute_sse(DisasContext *d, unsigned op)
{
    execute_simd_0f(d, op, x86_sse_prefix(d), NULL);
}

bool x86_execute_vex_simd(DisasContext *d, const X86Vex *vex)
{
    if (vex->map != 1) {
        return x86_execute_simd_extra(d, vex->map, vex->opcode, vex);
    }
    CPUState *cpu = d->cpu;
    CPUArchState *a = cpu_env(cpu);

    if (vex->opcode == 0x77) {
        if (vex->prefix || vex->vvvv) {
            x86_undefined_instruction(cpu);
        }
        x86_avx_check(cpu);
        zero_vectors(a, vex->vector256);
    } else if (vex->opcode == 0xae) {
        Operand rm = x86_decode_modrm(d);

        if (!rm.mem || (rm.group != 2 && rm.group != 3) || vex->prefix ||
            vex->vvvv || vex->vector256 || (d->rex & 4)) {
            x86_undefined_instruction(cpu);
        }
        x86_avx_check(cpu);
        uint64_t address = x86_operand_address(d, rm);

        if (rm.group == 2) {
            uint32_t value = cpu_ld(cpu, address, 4);
            if (value >> 16) {
                x86_fault(cpu, 13, 0);
            }
            a->mxcsr = value;
        } else {
            cpu_st(cpu, address, 4, a->mxcsr);
        }
    } else {
        execute_simd_0f(d, vex->opcode, vex->prefix, vex);
    }
    return true;
}
