/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SSSE3, SSE4, AES, SHA, PCLMULQDQ and VEX extensions in the 0F38 and 0F3A maps.
 * Operand forms follow QEMU's target/i386/tcg/decode-new.c.inc. */
#include "qemu/osdep.h"
#include "qemu/isa-crypto.h"
#include "sse2.h"

enum SimdForm {
    BINARY = 1 << 0,
    ALLOW_MMX = 1 << 1,
    VEX_ONLY = 1 << 2,
    LEGACY_ONLY = 1 << 3,
    ONLY_128 = 1 << 4,
    ONLY_256 = 1 << 5,
    W0 = 1 << 6,
    W1 = 1 << 7,
    MEMORY = 1 << 8,
    PRESENT = 1 << 9,
    VSIB = 1 << 10,
    REQUIRES_SHA = 1 << 11,
    NO_PREFIX = 1 << 12,
    REQUIRES_AES = 1 << 13,
    REQUIRES_PCLMULQDQ = 1 << 14,
    REQUIRES_GFNI = 1 << 15,
    REQUIRES_VAES = 1 << 16,
    REQUIRES_VPCLMULQDQ = 1 << 17,
    REQUIRES_SSE42 = 1 << 18,
    REQUIRES_AVX2 = 1 << 19,
    AVX2_256 = 1 << 20,
    AVX2_REG = 1 << 21,
    REQUIRES_F16C = 1 << 22,
    REQUIRES_FMA = 1 << 23,
};

typedef struct SimdExtra {
    DisasContext* ctx;
    Operand rm;
    unsigned op;
    unsigned reg;
    unsigned index, scale;
    unsigned width;
    unsigned vex_width;
    bool mmx;
} SimdExtra;

static SimdExtra decode_extra(DisasContext* ctx, unsigned op, unsigned form,
                              const X86Vex* vex) {
    CPUState* cpu = ctx->cpu;
    const CPUArchState* a = cpu_env(cpu);
    unsigned prefix = vex ? vex->prefix : ctx->rep == 0xf3 ? X86_PREFIX_F3
                                      : ctx->rep == 0xf2   ? X86_PREFIX_F2
                                                           : ctx->override_op;
    unsigned required = form & NO_PREFIX ? X86_PREFIX_NONE : X86_PREFIX_66;
    bool mmx = !vex && !prefix && (form & ALLOW_MMX);
    /* ALLOW_MMX identifies SSSE3, including its XMM encodings. */
    X86Feature feature = form & REQUIRES_AES ? X86_FEAT_AES : form & REQUIRES_SHA      ? X86_FEAT_SHA
                                                          : form & REQUIRES_PCLMULQDQ  ? X86_FEAT_PCLMULQDQ
                                                          : form & REQUIRES_GFNI       ? X86_FEAT_GFNI
                                                          : form & REQUIRES_VAES       ? X86_FEAT_VAES
                                                          : form & REQUIRES_VPCLMULQDQ ? X86_FEAT_VPCLMULQDQ
                                                          : form & REQUIRES_FMA        ? X86_FEAT_FMA
                                                          : form & REQUIRES_F16C       ? X86_FEAT_F16C
                                                          : form & REQUIRES_AVX2       ? X86_FEAT_AVX2
                                                          : form & REQUIRES_SSE42      ? X86_FEAT_SSE42
                                                          : form & ALLOW_MMX           ? X86_FEAT_SSSE3
                                                                                       : X86_FEAT_SSE41;
    if (ctx->lock || !x86_has(a, feature) ||
        (vex && vex->vector256 && (form & AVX2_256) && !x86_has(a, X86_FEAT_AVX2)) ||
        (!mmx && prefix != required) ||
        (!vex && (form & VEX_ONLY)) || (vex && (form & LEGACY_ONLY))) {
        x86_undefined_instruction(cpu);
    }
    if (vex) {
        if ((!(form & BINARY) && vex->vvvv) ||
            ((form & ONLY_128) && vex->vector256) ||
            ((form & ONLY_256) && !vex->vector256) ||
            ((form & W0) && vex->wide) || ((form & W1) && !vex->wide)) {
            x86_undefined_instruction(cpu);
        }
        x86_avx_check(cpu);
    } else {
        if ((a->cr[0] & 4) || (!mmx && !(a->cr[4] & 0x200))) {
            x86_undefined_instruction(cpu);
        }
        if (a->cr[0] & 8) {
            x86_fault(cpu, 7, 0);
        }
    }
    unsigned index = 0, scale = 0;
    Operand rm = form & VSIB ? x86_decode_vsib(ctx, &index, &scale, 1) : x86_decode_modrm(ctx);
    if (!rm.mem && ((form & MEMORY) ||
                    ((form & AVX2_REG) && !x86_has(a, X86_FEAT_AVX2)))) {
        x86_undefined_instruction(cpu);
    }
    unsigned width = mmx ? 8 : vex && vex->vector256 ? 32
                                                     : 16;

    return (SimdExtra){.ctx = ctx, .rm = rm, .op = op, .reg = reg_field(ctx, rm), .index = index, .scale = scale, .width = width, .vex_width = vex ? width : 0, .mmx = mmx};
}

static void store_result(const SimdExtra* d, const X86Vector* out) {
    CPUArchState* a = cpu_env(d->ctx->cpu);

    x86_simd_write(a, d->reg, d->mmx, out, d->vex_width);
    if (d->mmx) {
        x86_mmx_enter(a);
    }
}

static int16_t sat_s16(int value) {
    return MIN(MAX(value, INT16_MIN), INT16_MAX);
}

static void vector_test(CPUArchState* a, const X86Vector* x, const X86Vector* y,
                        unsigned width, uint64_t mask) {
    uint64_t both = 0, missing = 0;

    for (unsigned i = 0; i < width / 8; i++) {
        both |= (x->q[i] & y->q[i]) & mask;
        missing |= (~x->q[i] & y->q[i]) & mask;
    }
    x86_set_cc(a, (!both ? ZF : 0) | (!missing ? CF : 0));
}

static void ssse3_arith(X86Vector* out, const X86Vector* a, const X86Vector* b,
                        unsigned op, unsigned width) {
    unsigned block = MIN(width, 16);

    if (op == 0) { /* PSHUFB */
        for (unsigned i = 0; i < width; i++) {
            unsigned ctl = b->b[i];
            unsigned selected = (i & ~(block - 1)) | (ctl & (block - 1));
            out->b[i] = ctl & 0x80 ? 0 : a->b[selected];
        }
    } else if ((op >= 1 && op <= 3) || (op >= 5 && op <= 7)) {
        unsigned lane = (op & 3) == 2 ? 4 : 2;
        unsigned n = block / lane;

        for (unsigned base = 0; base < width / lane; base += n) {
            for (unsigned i = 0; i < n; i++) {
                const X86Vector* src = i < n / 2 ? a : b;
                unsigned j = base + (i * 2) % n;
                int64_t x = sext(vec_lane(src, j, lane), lane);
                int64_t y = sext(vec_lane(src, j + 1, lane), lane);
                int64_t r = op & 4 ? x - y : x + y;

                vec_put(out, base + i, lane, (op & 3) == 3 ? sat_s16(r) : r);
            }
        }
    } else if (op == 4) { /* PMADDUBSW */
        for (unsigned i = 0; i < width / 2; i++) {
            int x = a->b[2 * i] * (int8_t)b->b[2 * i];
            int y = a->b[2 * i + 1] * (int8_t)b->b[2 * i + 1];
            out->w[i] = sat_s16(x + y);
        }
    } else if (op == 0x0b) { /* PMULHRSW */
        for (unsigned i = 0; i < width / 2; i++) {
            int product = (int16_t)a->w[i] * (int16_t)b->w[i];
            out->w[i] = (product + 0x4000) >> 15;
        }
    } else {
        bool absolute = op >= 0x1c;
        unsigned lane = 1U << (absolute ? op - 0x1c : op - 8);

        for (unsigned i = 0; i < width / lane; i++) {
            uint64_t value = vec_lane(absolute ? b : a, i, lane);
            int64_t sign = sext(vec_lane(b, i, lane), lane);
            vec_put(out, i, lane, sign < 0 ? -value : (sign || absolute) ? value
                                                                         : 0);
        }
    }
}

static void pack_usdw(X86Vector* out, const X86Vector* x, const X86Vector* y, unsigned width) {
    for (unsigned base = 0; base < width / 4; base += 4) {
        for (unsigned i = 0; i < 4; i++) {
            int32_t a = x->l[base + i], b = y->l[base + i];
            out->w[2 * base + i] = MIN(MAX(a, 0), UINT16_MAX);
            out->w[2 * base + 4 + i] = MIN(MAX(b, 0), UINT16_MAX);
        }
    }
}

void x86_simd_int_0f38(unsigned op, unsigned bytes, unsigned lane, X86Vector* out,
                       const X86Vector* a, const X86Vector* b) {
    if (op <= 0x0b || (op >= 0x1c && op <= 0x1f)) {
        ssse3_arith(out, a, b, op, bytes);
    } else if (op == 0x28) { /* PMULDQ */
        for (unsigned i = 0; i < bytes / 8; i++) {
            out->q[i] = (int64_t)(int32_t)a->l[2 * i] * (int32_t)b->l[2 * i];
        }
    } else if (op == 0x2b) {
        pack_usdw(out, a, b, bytes);
    } else if (op == 0x40) { /* PMULLD, PMULLQ */
        for (unsigned i = 0; i < bytes / lane; i++) {
            vec_put(out, i, lane, vec_lane(a, i, lane) * vec_lane(b, i, lane));
        }
    } else { /* PMIN, PMAX */
        bool is_signed = !(op & 2);
        for (unsigned i = 0; i < bytes / lane; i++) {
            uint64_t x = vec_lane(a, i, lane), y = vec_lane(b, i, lane);
            bool less = is_signed ? sext(x, lane) < sext(y, lane) : x < y;
            vec_put(out, i, lane, less == !(op & 4) ? x : y);
        }
    }
}

static void widening_move(const SimdExtra* d, X86Vector* out) {
    unsigned index = d->op & 7;
    unsigned src = x86_pmov_small_size[index], dst = x86_pmov_large_size[index];
    unsigned elements = d->width / dst;
    X86Vector value = x86_simd_load(d->ctx, d->rm, elements * src, false, 0);

    x86_pmov_widen(out, &value, elements, src, dst, d->op < 0x30);
}

static void choose_lanes(X86Vector* out, const X86Vector* x, const X86Vector* y,
                         const X86Vector* maskv, unsigned width, unsigned lane) {
    for (unsigned i = 0; i < width / lane; i++) {
        const X86Vector* src = sext(vec_lane(maskv, i, lane), lane) < 0 ? y : x;
        vec_put(out, i, lane, vec_lane(src, i, lane));
    }
}

static void masked_move(const SimdExtra* d, const X86Vector* maskv, const X86Vector* source,
                        unsigned lane, bool store) {
    CPUState* cpu = d->ctx->cpu;
    uint64_t addr = x86_operand_address(d->ctx, d->rm);
    X86Vector out = {0};

    for (unsigned i = 0; i < d->width / lane; i++) {
        if (sext(vec_lane(maskv, i, lane), lane) < 0) {
            if (store) {
                x86_probe(cpu, addr + i * lane, lane, true);
            } else {
                vec_put(&out, i, lane, cpu_ld(cpu, addr + i * lane, lane));
            }
        }
    }
    if (store) {
        for (unsigned i = 0; i < d->width / lane; i++) {
            if (sext(vec_lane(maskv, i, lane), lane) < 0) {
                cpu_st(cpu, addr + i * lane, lane, vec_lane(source, i, lane));
            }
        }
    } else {
        store_result(d, &out);
    }
}

static void gather(const SimdExtra* d, const X86Vex* vex) {
    DisasContext* ctx = d->ctx;
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned mask_reg = vex->vvvv;

    if (d->reg == mask_reg || d->index == d->reg || d->index == mask_reg) {
        x86_undefined_instruction(ctx->cpu);
    }
    X86Vector* dst = x86_vec_dest(a, d->reg);
    X86Vector* maskv = x86_vec_dest(a, mask_reg);
    const X86Vector* index = x86_vec(a, d->index);
    unsigned lane = vex->wide ? 8 : 4, index_lane = d->op & 1 ? 8 : 4;
    unsigned count = d->width / MAX(lane, index_lane);

    /* Prepare the mask before accessing memory. Each completed load clears
     * its lane so that a fault can restart with only the remaining lanes. */
    unsigned used = count * lane;
    memset(dst->b + used, 0, sizeof(*dst) - used);
    memset(maskv->b + used, 0, sizeof(*maskv) - used);
    for (unsigned i = 0; i < count; i++) {
        bool enabled = sext(vec_lane(maskv, i, lane), lane) < 0;
        vec_put(maskv, i, lane, -(uint64_t)enabled);
    }
    for (unsigned i = 0; i < count; i++) {
        if (vec_lane(maskv, i, lane)) {
            uint64_t idx = sext(vec_lane(index, i, index_lane), index_lane);
            uint64_t addr = x86_vsib_address(ctx, d->rm, idx, d->scale);
            vec_put(dst, i, lane, cpu_ld(ctx->cpu, addr, lane));
        }
        vec_put(maskv, i, lane, 0);
    }
}

static void fused_multiply_add(const SimdExtra* d, const X86Vex* vex) {
    CPUState* cpu = d->ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    unsigned form = d->op & 15;
    bool scalar = form >= 8 && (form & 1);
    unsigned lane = vex->wide ? 8 : 4;
    unsigned width = scalar ? 16 : d->width;
    unsigned count = scalar ? 1 : width / lane;
    X86Vector out = *x86_vec(a, d->reg);
    X86Vector left = *x86_vec(a, vex->vvvv);
    X86Vector right = x86_simd_load(d->ctx, d->rm, scalar ? lane : width, false, 0);
    float_status s = x86_sse_status(a->mxcsr);
    for (unsigned i = 0; i < count; i++) {
        vec_put(&out, i, lane, x86_fma_lane(d->op, lane, i, false, vec_lane(&out, i, lane), vec_lane(&left, i, lane), vec_lane(&right, i, lane), &s));
    }
    x86_sse_exceptions(cpu, &s);
    x86_simd_write(a, d->reg, false, &out, width);
}

void x86_simd_aes_round(X86Vector* out, const X86Vector* state,
                        const X86Vector* key, unsigned width, unsigned op) {
    bool inverse = op >= 0xde;
    bool mix = !(op & 1);

    for (unsigned i = 0; i < width / 8; i += 2) {
        out->q[i] = isa_aes_round(state->q[i], state->q[i + 1], inverse, mix) ^ key->q[i];
        out->q[i + 1] = isa_aes_round(state->q[i + 1], state->q[i], inverse, mix) ^ key->q[i + 1];
    }
}

void x86_simd_clmul(X86Vector* out, const X86Vector* left,
                    const X86Vector* right, unsigned width, unsigned imm) {
    for (unsigned i = 0; i < width / 8; i += 2) {
        __uint128_t product = isa_clmul64(left->q[i + (imm & 1)],
                                          right->q[i + ((imm >> 4) & 1)]);
        out->q[i] = product;
        out->q[i + 1] = product >> 64;
    }
}

static uint8_t gf256_multiply(uint8_t a, uint8_t b) {
    uint8_t product = 0;
    for (unsigned i = 0; i < 8; i++, b >>= 1) {
        if (b & 1) {
            product ^= a;
        }
        a = (a << 1) ^ (a & 0x80 ? 0x1b : 0);
    }
    return product;
}

static uint8_t gf256_inverse(uint8_t a) {
    /* The multiplicative group has order 255, so a^-1 = a^254. */
    uint8_t inverse = 1;
    for (unsigned power = 254; power; power >>= 1) {
        if (power & 1) {
            inverse = gf256_multiply(inverse, a);
        }
        a = gf256_multiply(a, a);
    }
    return inverse;
}

void x86_simd_gfni(X86Vector* out, const X86Vector* left, const X86Vector* right,
                   unsigned width, unsigned map, unsigned op, unsigned imm) {
    for (unsigned i = 0; i < width; i++) {
        uint8_t value = left->b[i];
        if (map == 2) {
            out->b[i] = gf256_multiply(value, right->b[i]);
        } else {
            if (op == 0xcf) {
                value = gf256_inverse(value);
            }
            uint64_t matrix = right->q[i / 8];
            uint8_t transformed = 0;
            for (unsigned row = 0; row < 8; row++, matrix >>= 8) {
                transformed = (transformed << 1) | (ctpop8(value & matrix) & 1);
            }
            out->b[i] = transformed ^ imm;
        }
    }
}

static void sha1_rounds(X86Vector* out, const X86Vector* state,
                        const X86Vector* words, unsigned imm) {
    static const uint32_t constants[] = {0x5a827999, 0x6ed9eba1, 0x8f1bbcdc, 0xca62c1d6};
    unsigned phase = imm & 3;
    uint32_t a = state->l[3], b = state->l[2], c = state->l[1], d = state->l[0];
    uint32_t e = 0;

    for (unsigned i = 0; i < 4; i++) {
        uint32_t f = phase == 0 ? (b & c) ^ (~b & d) : phase == 2 ? (b & c) ^ (b & d) ^ (c & d)
                                                                  : b ^ c ^ d;
        uint32_t next = f + rol32(a, 5) + e + words->l[3 - i] + constants[phase];
        e = d;
        d = c;
        c = rol32(b, 30);
        b = a;
        a = next;
    }
    out->l[3] = a;
    out->l[2] = b;
    out->l[1] = c;
    out->l[0] = d;
}

static void sha256_rounds(X86Vector* out, const X86Vector* cdgh,
                          const X86Vector* abef, const X86Vector* words) {
    uint32_t a = abef->l[3], b = abef->l[2], c = cdgh->l[3], d = cdgh->l[2];
    uint32_t e = abef->l[1], f = abef->l[0], g = cdgh->l[1], h = cdgh->l[0];

    for (unsigned i = 0; i < 2; i++) {
        uint32_t choose = (e & f) ^ (~e & g);
        uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        uint32_t sum = choose + sha256_sum1(e) + h + words->l[i];
        h = g;
        g = f;
        f = e;
        e = sum + d;
        d = c;
        c = b;
        b = a;
        a = sum + majority + sha256_sum0(a);
    }
    out->l[3] = a;
    out->l[2] = b;
    out->l[1] = e;
    out->l[0] = f;
}

static void sha_message(X86Vector* out, const X86Vector* left,
                        const X86Vector* right, unsigned op) {
    switch (op) {
    case 0xc8: /* SHA1NEXTE */
        *out = *right;
        out->l[3] += rol32(left->l[3], 30);
        break;
    case 0xc9: /* SHA1MSG1 */
        for (unsigned i = 0; i < 2; i++) {
            out->l[i] = left->l[i] ^ right->l[i + 2];
            out->l[i + 2] = left->l[i + 2] ^ left->l[i];
        }
        break;
    case 0xca: /* SHA1MSG2 */
        for (unsigned i = 1; i < 4; i++) {
            out->l[i] = rol32(left->l[i] ^ right->l[i - 1], 1);
        }
        out->l[0] = rol32(left->l[0] ^ out->l[3], 1);
        break;
    case 0xcc: /* SHA256MSG1 */
        for (unsigned i = 0; i < 3; i++) {
            out->l[i] = left->l[i] + sha256_sig0(left->l[i + 1]);
        }
        out->l[3] = left->l[3] + sha256_sig0(right->l[0]);
        break;
    case 0xcd: /* SHA256MSG2 */
        for (unsigned i = 0; i < 2; i++) {
            out->l[i] = left->l[i] + sha256_sig1(right->l[i + 2]);
            out->l[i + 2] = left->l[i + 2] + sha256_sig1(out->l[i]);
        }
        break;
    }
}

static void sha512_vector(X86Vector* out, const X86Vector* left,
                          const X86Vector* right, unsigned op) {
    if (op == 0xcc) { /* VSHA512MSG1 */
        for (unsigned i = 0; i < 4; i++) {
            out->q[i] += sha512_sig0(i == 3 ? right->q[0] : out->q[i + 1]);
        }
    } else if (op == 0xcd) { /* VSHA512MSG2 */
        for (unsigned i = 0; i < 4; i++) {
            out->q[i] += sha512_sig1(i < 2 ? right->q[i + 2] : out->q[i - 2]);
        }
    } else {
        uint64_t a = left->q[3], b = left->q[2], c = out->q[3], d = out->q[2];
        uint64_t e = left->q[1], f = left->q[0], g = out->q[1], h = out->q[0];
        for (unsigned i = 0; i < 2; i++) {
            uint64_t choose = (e & f) ^ (~e & g);
            uint64_t majority = (a & b) ^ (a & c) ^ (b & c);
            uint64_t sum = choose + sha512_sum1(e) + h + right->q[i];
            h = g;
            g = f;
            f = e;
            e = sum + d;
            d = c;
            c = b;
            b = a;
            a = sum + majority + sha512_sum0(a);
        }
        out->q[3] = a;
        out->q[2] = b;
        out->q[1] = e;
        out->q[0] = f;
    }
}

static void sm3_rounds(X86Vector* out, const X86Vector* left,
                       const X86Vector* words, unsigned imm) {
    uint32_t a = left->l[3], b = left->l[2];
    uint32_t c = rol32(out->l[3], 9), d = rol32(out->l[2], 9);
    uint32_t e = left->l[1], f = left->l[0];
    uint32_t g = rol32(out->l[1], 19), h = rol32(out->l[0], 19);
    unsigned round = imm & 0x3e;
    bool early = round < 16;
    uint32_t constant = early ? 0x79cc4519 : 0x7a879d8a;
    for (unsigned i = 0; i < 2; i++) {
        uint32_t a12 = rol32(a, 12);
        uint32_t s1 = rol32(a12 + e + rol32(constant, round + i), 7);
        uint32_t ff = early ? a ^ b ^ c : (a & b) | ((a | b) & c);
        uint32_t gg = early ? e ^ f ^ g : (e & f) | (~e & g);
        uint32_t next_a = ff + d + (s1 ^ a12) + (words->l[i] ^ words->l[i + 2]);
        uint32_t next_e = sm3_p0(gg + h + s1 + words->l[i]);
        d = c;
        c = rol32(b, 9);
        b = a;
        a = next_a;
        h = g;
        g = rol32(f, 19);
        f = e;
        e = next_e;
    }
    out->l[3] = a;
    out->l[2] = b;
    out->l[1] = e;
    out->l[0] = f;
}

static void sm3_message(X86Vector* out, const X86Vector* left,
                        const X86Vector* right, bool second) {
    for (unsigned i = 0; i < 4; i++) {
        uint32_t value = out->l[i] ^ right->l[i];
        if (second) {
            out->l[i] = value ^ rol32(left->l[i], 7);
        } else {
            out->l[i] = sm3_p1(value ^ (i == 3 ? 0 : rol32(left->l[i], 15)));
        }
    }
    if (second) {
        out->l[3] ^= sm3_p1(rol32(out->l[0], 15));
    }
}

void x86_simd_sm4_rounds(X86Vector* out, const X86Vector* left,
                         const X86Vector* right, unsigned bytes, bool keys) {
    *out = *left;
    for (unsigned block = 0; block < bytes / 4; block += 4) {
        uint32_t* state = out->l + block;
        for (unsigned i = 0; i < 4; i++) {
            uint32_t x = right->l[block + i] ^ state[(i + 1) % 4] ^
                         state[(i + 2) % 4] ^ state[(i + 3) % 4];
            state[i] ^= isa_sm4_transform(x, keys);
        }
    }
}

static bool execute_vex_digest(DisasContext* ctx, unsigned op, const X86Vex* vex) {
    if (!vex || vex->wide) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned pp = vex->prefix;
    bool sha512 = vex->map == 2 && op >= 0xcb && op <= 0xcd && pp == X86_PREFIX_F2;
    bool sm3_round = vex->map == 3 && op == 0xde && pp == X86_PREFIX_66;
    bool sm3_message_op = vex->map == 2 && op == 0xda && pp <= X86_PREFIX_66;
    bool sm4 = vex->map == 2 && op == 0xda && (pp == X86_PREFIX_F2 || pp == X86_PREFIX_F3);
    if (!sha512 && !sm3_round && !sm3_message_op && !sm4) {
        return false;
    }
    X86Feature feature = sha512 ? X86_FEAT_SHA512 : sm4 ? X86_FEAT_SM4
                                                        : X86_FEAT_SM3;
    if (!x86_has(a, feature)) {
        return false;
    }
    if ((!sm4 && vex->vector256 != sha512) || (sha512 && op != 0xcb && vex->vvvv)) {
        x86_undefined_instruction(ctx->cpu);
    }
    x86_avx_check(ctx->cpu);
    Operand rm = x86_decode_modrm(ctx);
    if (sha512 && rm.mem) {
        x86_undefined_instruction(ctx->cpu);
    }

    unsigned dst = reg_field(ctx, rm), bytes = vex->vector256 ? 32 : 16;
    unsigned imm = sm3_round ? x86_fetch(ctx, 1) : 0;
    X86Vector out = *x86_vec(a, dst);
    X86Vector right = x86_simd_load(ctx, rm, bytes, false, 0);
    const X86Vector* left = x86_vec(a, vex->vvvv);
    if (sha512) {
        sha512_vector(&out, left, &right, op);
    } else if (sm3_round) {
        sm3_rounds(&out, left, &right, imm);
    } else if (sm3_message_op) {
        sm3_message(&out, left, &right, pp == X86_PREFIX_66);
    } else {
        x86_simd_sm4_rounds(&out, left, &right, bytes, pp == X86_PREFIX_F3);
    }
    x86_simd_write(a, dst, false, &out, bytes);
    return true;
}

static const uint32_t map38_forms[256] = {
    [0x00 ... 0x0b] = PRESENT | BINARY | ALLOW_MMX | AVX2_256,
    [0x0c ... 0x0d] = PRESENT | BINARY | VEX_ONLY | W0,
    [0x0e ... 0x0f] = PRESENT | VEX_ONLY | W0,
    [0x10] = PRESENT | LEGACY_ONLY,
    [0x13] = PRESENT | VEX_ONLY | W0 | REQUIRES_F16C,
    [0x14 ... 0x15] = PRESENT | LEGACY_ONLY,
    [0x16] = PRESENT | BINARY | VEX_ONLY | ONLY_256 | W0 | REQUIRES_AVX2,
    [0x17] = PRESENT,
    [0x18] = PRESENT | VEX_ONLY | W0 | AVX2_REG,
    [0x19] = PRESENT | VEX_ONLY | ONLY_256 | W0 | AVX2_REG,
    [0x1a] = PRESENT | VEX_ONLY | ONLY_256 | MEMORY | W0,
    [0x1c ... 0x1e] = PRESENT | ALLOW_MMX | AVX2_256,
    [0x20 ... 0x25] = PRESENT | AVX2_256,
    [0x28 ... 0x29] = PRESENT | BINARY | AVX2_256,
    [0x2a] = PRESENT | MEMORY | AVX2_256,
    [0x2b] = PRESENT | BINARY | AVX2_256,
    [0x2c ... 0x2f] = PRESENT | BINARY | VEX_ONLY | MEMORY | W0,
    [0x30 ... 0x35] = PRESENT | AVX2_256,
    [0x36] = PRESENT | BINARY | VEX_ONLY | ONLY_256 | W0 | REQUIRES_AVX2,
    [0x37] = PRESENT | BINARY | REQUIRES_SSE42 | AVX2_256,
    [0x38 ... 0x40] = PRESENT | BINARY | AVX2_256,
    [0x41] = PRESENT | ONLY_128,
    [0x45] = PRESENT | BINARY | VEX_ONLY | REQUIRES_AVX2,
    [0x46] = PRESENT | BINARY | VEX_ONLY | W0 | REQUIRES_AVX2,
    [0x47] = PRESENT | BINARY | VEX_ONLY | REQUIRES_AVX2,
    [0x58 ... 0x59] = PRESENT | VEX_ONLY | W0 | REQUIRES_AVX2,
    [0x5a] = PRESENT | VEX_ONLY | ONLY_256 | MEMORY | W0 | REQUIRES_AVX2,
    [0x78 ... 0x79] = PRESENT | VEX_ONLY | W0 | REQUIRES_AVX2,
    [0x8c] = PRESENT | BINARY | VEX_ONLY | MEMORY | REQUIRES_AVX2,
    [0x8e] = PRESENT | BINARY | VEX_ONLY | MEMORY | REQUIRES_AVX2,
    [0x90 ... 0x93] = PRESENT | BINARY | VEX_ONLY | VSIB | REQUIRES_AVX2,
    [0xc8 ... 0xcd] = PRESENT | LEGACY_ONLY | NO_PREFIX | REQUIRES_SHA,
    [0xdb] = PRESENT | ONLY_128 | REQUIRES_AES,
    [0xdc ... 0xdf] = PRESENT | BINARY | REQUIRES_AES,
    [0xcf] = PRESENT | BINARY | REQUIRES_GFNI | W0,
};

unsigned x86_simd_int_dot_lane(unsigned opcode, unsigned prefix) {
    switch (opcode & ~1U) {
    case 0x50:
        return 1;
    case 0x52:
        return prefix == X86_PREFIX_66 ? 2 : 0;
    case 0xd2:
        return prefix != X86_PREFIX_F2 ? 2 : 0;
    default:
        return 0;
    }
}

uint32_t x86_simd_int_dot(uint32_t acc, uint32_t left, uint32_t right, unsigned opcode,
                          unsigned prefix, unsigned lane) {
    bool signed_left = opcode == 0x52 || opcode == 0x53 ||
                       prefix == X86_PREFIX_F2 || prefix == X86_PREFIX_F3;
    bool signed_right = prefix == X86_PREFIX_66 || prefix == X86_PREFIX_F2;
    bool signed_result = signed_left || signed_right;
    int64_t sum = signed_result ? (int64_t)(int32_t)acc : acc;
    uint32_t element_mask = mask(lane);
    for (unsigned i = 0; i < 4 / lane; i++) {
        int64_t x = signed_left ? sext(left & element_mask, lane) : (left & element_mask);
        int64_t y = signed_right ? sext(right & element_mask, lane) : (right & element_mask);
        sum += x * y;
        left >>= 8 * lane;
        right >>= 8 * lane;
    }
    if (!(opcode & 1)) {
        return sum;
    }
    return signed_result ? MIN(MAX(sum, INT32_MIN), INT32_MAX) : MIN(sum, UINT32_MAX);
}

uint64_t x86_simd_madd52(uint64_t acc, uint64_t left, uint64_t right, bool high) {
    const uint64_t low52 = (UINT64_C(1) << 52) - 1;
    __uint128_t product = (__uint128_t)(left & low52) * (right & low52);
    return acc + ((uint64_t)(product >> (high ? 52 : 0)) & low52);
}

static bool execute_vex_int_extension(DisasContext* ctx, unsigned op, const X86Vex* vex) {
    if (!vex) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned prefix = vex->prefix;
    bool ifma = op == 0xb4 || op == 0xb5;
    X86Feature feature;
    unsigned lane;
    if (ifma) {
        if (prefix != X86_PREFIX_66 || !vex->wide) {
            return false;
        }
        feature = X86_FEAT_AVX_IFMA;
        lane = 8;
    } else if (vex->wide) {
        return false;
    } else {
        lane = x86_simd_int_dot_lane(op, prefix);
        if (!lane) {
            return false;
        }
        feature = op >= 0xd2 ? X86_FEAT_AVX_VNNI_INT16 : prefix == X86_PREFIX_66 ? X86_FEAT_AVX_VNNI
                                                                                 : X86_FEAT_AVX_VNNI_INT8;
    }
    if (!x86_has(a, feature)) {
        return false;
    }

    x86_avx_check(ctx->cpu);
    Operand rm = x86_decode_modrm(ctx);
    unsigned dst = reg_field(ctx, rm), bytes = vex->vector256 ? 32 : 16;
    const X86Vector *left = x86_vec(a, vex->vvvv), *acc = x86_vec(a, dst);
    X86Vector right = x86_simd_load(ctx, rm, bytes, false, 0);
    X86Vector result;
    if (ifma) {
        for (unsigned i = 0; i < bytes / 8; i++) {
            result.q[i] = x86_simd_madd52(acc->q[i], left->q[i], right.q[i], op & 1);
        }
    } else {
        for (unsigned i = 0; i < bytes / 4; i++) {
            result.l[i] = x86_simd_int_dot(acc->l[i], left->l[i], right.l[i], op, prefix, lane);
        }
    }
    x86_simd_write(a, dst, false, &result, bytes);
    return true;
}

static bool execute_avx_ne_convert(DisasContext* ctx, unsigned op, const X86Vex* vex) {
    if (!vex || (op != 0xb0 && op != 0xb1 && op != 0x72)) {
        return false;
    }
    unsigned prefix = vex->prefix;
    bool narrow = op == 0x72, broadcast = op == 0xb1;
    if (vex->wide || vex->vvvv || (narrow && prefix != X86_PREFIX_F3) ||
        (broadcast && prefix != X86_PREFIX_66 && prefix != X86_PREFIX_F3)) {
        x86_undefined_instruction(ctx->cpu);
    }

    x86_avx_check(ctx->cpu);
    Operand rm = x86_decode_modrm(ctx);
    if (!narrow && !rm.mem) {
        x86_undefined_instruction(ctx->cpu);
    }
    unsigned dst = reg_field(ctx, rm), bytes = vex->vector256 ? 32 : 16;
    X86Vector input = x86_simd_load(ctx, rm, broadcast ? 2 : bytes, false, 0);
    X86Vector result = {0};
    if (narrow) {
        for (unsigned i = 0; i < bytes / 4; i++) {
            result.w[i] = x86_bf16_from_f32(input.l[i]);
        }
        bytes = 16;
    } else {
        bool bf16 = prefix == X86_PREFIX_F2 || prefix == X86_PREFIX_F3;
        bool odd = prefix == X86_PREFIX_F2 || prefix == X86_PREFIX_NONE;
        float_status status = x86_sse_status(0x1f80);
        for (unsigned i = 0; i < bytes / 4; i++) {
            uint16_t value = input.w[broadcast ? 0 : i * 2 + odd];
            result.l[i] = bf16 ? (uint32_t)value << 16 : float16_to_float32(value, true, &status);
        }
    }
    x86_simd_write(cpu_env(ctx->cpu), dst, false, &result, bytes);
    return true;
}

static bool execute_map38(DisasContext* ctx, unsigned op, const X86Vex* vex) {
    if (execute_vex_int_extension(ctx, op, vex)) {
        return true;
    }
    if (x86_has(cpu_env(ctx->cpu), X86_FEAT_AVX_NE_CONVERT) && execute_avx_ne_convert(ctx, op, vex)) {
        return true;
    }
    unsigned form = map38_forms[op];
    if (x86_is_fma(op)) {
        SimdExtra d = decode_extra(ctx, op, BINARY | VEX_ONLY | REQUIRES_FMA, vex);
        fused_multiply_add(&d, vex);
        return true;
    }
    if (!form) {
        return false;
    }
    if (op >= 0xdc && op <= 0xdf && vex && vex->vector256) {
        form = BINARY | REQUIRES_VAES;
    }
    SimdExtra d = decode_extra(ctx, op, form, vex);
    if (form & VSIB) {
        gather(&d, vex);
        return true;
    }
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    unsigned n = d.width;
    X86Vector dst = x86_simd_reg(a, d.reg, d.mmx);
    X86Vector left = vex && (form & BINARY) ? *x86_vec(a, vex->vvvv) : dst;
    X86Vector out = {0};
    unsigned broadcast = 0;

    switch (op) {
    case 0x18:
    case 0x58:
        broadcast = 4;
        break;
    case 0x19:
    case 0x59:
        broadcast = 8;
        break;
    case 0x1a:
    case 0x5a:
        broadcast = 16;
        break;
    case 0x78:
        broadcast = 1;
        break;
    case 0x79:
        broadcast = 2;
        break;
    }
    if (broadcast) {
        X86Vector source = x86_simd_load(ctx, d.rm, broadcast, false, 0);
        x86_simd_broadcast(&out, n, &source, broadcast);
    } else if ((op >= 0x20 && op <= 0x25) || (op >= 0x30 && op <= 0x35)) {
        widening_move(&d, &out);
    } else if ((op >= 0x2c && op <= 0x2f) || op == 0x8c || op == 0x8e) {
        unsigned lane = (op < 0x30 ? op & 1 : vex->wide) ? 8 : 4;
        masked_move(&d, &left, &dst, lane, op == 0x2e || op == 0x2f || op == 0x8e);
        return true;
    } else if (op == 0x13) { /* VCVTPH2PS */
        X86Vector source = x86_simd_load(ctx, d.rm, n / 2, false, 0);
        float_status status = x86_sse_status(a->mxcsr);

        /* Half-precision subnormals become normal single-precision values. */
        set_flush_inputs_to_zero(false, &status);
        for (unsigned i = 0; i < n / 4; i++) {
            out.l[i] = float16_to_float32(source.w[i], true, &status);
        }
        set_float_exception_flags(get_float_exception_flags(&status) &
                                      ~float_flag_input_denormal_used,
                                  &status);
        x86_sse_exceptions(cpu, &status);
    } else {
        unsigned alignment = op == 0x2a ? n : vex || d.mmx ? 0
                                                           : 16;
        X86Vector b = x86_simd_load(ctx, d.rm, n, d.mmx, alignment);

        if (op <= 0x0b || (op >= 0x1c && op <= 0x1e) || op == 0x28 || op == 0x2b ||
            (op >= 0x38 && op <= 0x40)) {
            unsigned lane = op == 0x40 || (op & 1) ? 4 : op & 2 ? 2
                                                                : 1;
            x86_simd_int_0f38(op, n, lane, &out, &left, &b);
        } else if (op == 0x17 || op == 0x0e || op == 0x0f) {
            uint64_t m = op == 0x17 ? UINT64_MAX : op == 0x0e ? UINT64_C(0x8000000080000000)
                                                              : UINT64_C(0x8000000000000000);
            vector_test(a, &dst, &b, n, m);
            return true;
        } else if (op == 0x10 || op == 0x14 || op == 0x15) {
            choose_lanes(&out, &dst, &b, x86_vec(a, 0), n, op == 0x10 ? 1 : op == 0x14 ? 4
                                                                                       : 8);
        } else if (op == 0x2a) {
            out = b;
        } else if (op == 0x0c || op == 0x0d) {
            unsigned lane = op == 0x0c ? 4 : 8, elements = 16 / lane;
            for (unsigned i = 0; i < n / lane; i++) {
                unsigned select = vec_lane(&b, i, lane) >> (op == 0x0d) & (elements - 1);
                vec_put(&out, i, lane, vec_lane(&left, (i & ~(elements - 1)) | select, lane));
            }
        } else if (op == 0x16 || op == 0x36) {
            for (unsigned i = 0; i < n / 4; i++) {
                out.l[i] = b.l[left.l[i] & 7];
            }
        } else if (op == 0x29 || op == 0x37) {
            for (unsigned i = 0; i < n / 8; i++) {
                out.q[i] = op == 0x29 ? -(uint64_t)(left.q[i] == b.q[i])
                                      : -(uint64_t)((int64_t)left.q[i] > (int64_t)b.q[i]);
            }
        } else if (op == 0x41) {
            unsigned least = 0;
            for (unsigned i = 1; i < 8; i++) {
                if (b.w[i] < b.w[least]) {
                    least = i;
                }
            }
            out.w[0] = b.w[least];
            out.w[1] = least;
        } else if (op == 0xcb) { /* SHA256RNDS2 */
            sha256_rounds(&out, &left, &b, x86_vec(a, 0));
        } else if (op >= 0xc8 && op <= 0xcd) {
            sha_message(&out, &left, &b, op);
        } else if (op == 0xdb) { /* AESIMC */
            out.q[0] = isa_aes_mix_columns(b.q[0], true);
            out.q[1] = isa_aes_mix_columns(b.q[1], true);
        } else if (op >= 0xdc && op <= 0xdf) {
            x86_simd_aes_round(&out, &left, &b, n, op);
        } else if (op == 0xcf) {
            x86_simd_gfni(&out, &left, &b, n, 2, op, 0);
        } else {
            unsigned lane = vex->wide ? 8 : 4, bits = lane * 8;
            for (unsigned i = 0; i < n / lane; i++) {
                uint64_t x = vec_lane(&left, i, lane), shift = vec_lane(&b, i, lane);
                uint64_t r = op == 0x46 ? sext(x, lane) >> MIN(shift, bits - 1) : shift >= bits ? 0
                                                                              : op == 0x45      ? x >> shift
                                                                                                : x << shift;
                vec_put(&out, i, lane, r);
            }
        }
    }
    store_result(&d, &out);
    return true;
}

static unsigned string_length(uint64_t length, bool explicit, bool wide,
                              const X86Vector* v, unsigned lane) {
    unsigned max = 16 / lane;

    if (explicit) {
        int64_t n = sext(length, wide ? 8 : 4);
        return n > max || n < -(int64_t)max ? max : n < 0 ? -n
                                                          : n;
    }
    unsigned n = 0;
    while (n < max && vec_lane(v, n, lane)) {
        n++;
    }
    return n;
}

static unsigned string_compare(const X86Vector* a, const X86Vector* b,
                               unsigned len_a, unsigned len_b, unsigned imm) {
    unsigned lane = 1 + (imm & 1), max = 16 / lane, matched = 0;

    for (unsigned j = 0; j < max; j++) {
        unsigned y = vec_lane(b, j, lane);
        bool match = false;

        switch ((imm >> 2) & 3) {
        case 0: /* Equal any. */
            for (unsigned i = 0; j < len_b && i < len_a; i++) {
                match |= vec_lane(a, i, lane) == y;
            }
            break;
        case 1: /* Ranges. */
            for (unsigned i = 0; j < len_b && i + 1 < len_a; i += 2) {
                int32_t lo = vec_lane(a, i, lane), hi = vec_lane(a, i + 1, lane);
                int32_t value = y;
                if (imm & 2) {
                    lo = sext(lo, lane);
                    hi = sext(hi, lane);
                    value = sext(value, lane);
                }
                match |= lo <= value && value <= hi;
            }
            break;
        case 2: /* Equal each. */
            match = j < len_a && j < len_b ? vec_lane(a, j, lane) == y : j >= len_a && j >= len_b;
            break;
        case 3: /* Equal ordered. A full second string can match up to the end. */
            match = !len_a || (j < len_b && (len_b == max || len_a <= len_b - j));
            for (unsigned i = 0; match && i < len_a && i + j < len_b; i++) {
                match = vec_lane(a, i, lane) == vec_lane(b, i + j, lane);
            }
            break;
        }
        matched |= (unsigned)match << j;
    }
    if (imm & 0x10) {
        unsigned width = imm & 0x20 ? len_b : max;
        matched ^= (1U << width) - 1;
    }
    return matched;
}

static void compare_strings(const SimdExtra* d, const X86Vector* a, const X86Vector* b,
                            const X86Vex* vex, unsigned imm) {
    CPUArchState* cpu = cpu_env(d->ctx->cpu);
    unsigned lane = 1 + (imm & 1), max = 16 / lane;
    bool explicit = !(d->op & 2);
    bool wide = cpu->long_mode && (vex ? vex->wide : d->ctx->rex & 8);
    unsigned len_a = string_length(explicit ? x86_gpr(cpu, R_AX) : 0, explicit, wide, a, lane);
    unsigned len_b = string_length(explicit ? x86_gpr(cpu, R_DX) : 0, explicit, wide, b, lane);
    unsigned result = string_compare(a, b, len_a, len_b, imm);

    x86_set_cc(cpu, (len_a < max ? SF : 0) | (len_b < max ? ZF : 0) |
                        (result ? CF : 0) | (result & 1 ? OF : 0));
    if (d->op & 1) {
        unsigned index = !result ? max : imm & 0x40 ? 31 - clz32(result)
                                                    : ctz32(result);
        x86_gpr_write(cpu, R_CX, 4, 0, index);
    } else {
        X86Vector out = {0};

        if (imm & 0x40) {
            for (unsigned i = 0; i < max; i++) {
                vec_put(&out, i, lane, -(uint64_t)((result >> i) & 1));
            }
        } else {
            out.q[0] = result;
        }
        x86_simd_write(cpu, 0, false, &out, d->vex_width);
    }
}

static void round_vector(const SimdExtra* d, X86Vector* out, const X86Vector* src,
                         unsigned imm) {
    CPUState* cpu = d->ctx->cpu;
    bool dbl = d->op & 1, scalar = d->op & 2;
    float_status status = x86_sse_status(cpu_env(cpu)->mxcsr);

    if (!(imm & 4)) {
        set_float_rounding_mode(imm & 3, &status);
    }
    unsigned count = scalar ? 1 : d->width / (dbl ? 8 : 4);
    for (unsigned i = 0; i < count; i++) {
        if (dbl) {
            out->q[i] = float64_round_to_int(src->q[i], &status);
        } else {
            out->l[i] = float32_round_to_int(src->l[i], &status);
        }
    }
    if (imm & 8) {
        set_float_exception_flags(get_float_exception_flags(&status) &
                                      ~float_flag_inexact,
                                  &status);
    }
    x86_sse_exceptions(cpu, &status);
}

static void dot_product(const SimdExtra* d, X86Vector* out, const X86Vector* a,
                        const X86Vector* b, unsigned imm) {
    CPUState* cpu = d->ctx->cpu;
    float_status status = x86_sse_status(cpu_env(cpu)->mxcsr);

    if (d->op == 0x41) {
        float64 x = imm & 16 ? float64_mul(a->q[0], b->q[0], &status) : 0;
        float64 y = imm & 32 ? float64_mul(a->q[1], b->q[1], &status) : 0;
        float64 sum = float64_add(x, y, &status);
        out->q[0] = imm & 1 ? sum : 0;
        out->q[1] = imm & 2 ? sum : 0;
    } else {
        for (unsigned base = 0; base < d->width / 4; base += 4) {
            float32 p[4] = {0};
            for (unsigned i = 0; i < 4; i++) {
                if (imm & (16U << i)) {
                    p[i] = float32_mul(a->l[base + i], b->l[base + i], &status);
                }
            }
            float32 lo = float32_add(p[0], p[1], &status);
            float32 hi = float32_add(p[2], p[3], &status);
            float32 sum = float32_add(lo, hi, &status);
            for (unsigned i = 0; i < 4; i++) {
                out->l[base + i] = imm & (1U << i) ? sum : 0;
            }
        }
    }
    x86_sse_exceptions(cpu, &status);
}

static void write_vector_operand(const SimdExtra* d, const X86Vector* v, unsigned width) {
    if (d->rm.mem) {
        x86_simd_store(d->ctx, d->rm, width, *v, 0);
    } else {
        x86_simd_write(cpu_env(d->ctx->cpu), d->rm.reg, false, v, 16);
    }
}

static const uint32_t map3a_forms[256] = {
    [0x00] = PRESENT | VEX_ONLY | ONLY_256 | W1 | REQUIRES_AVX2,
    [0x01] = PRESENT | VEX_ONLY | ONLY_256 | W1 | REQUIRES_AVX2,
    [0x02] = PRESENT | VEX_ONLY | BINARY | W0 | REQUIRES_AVX2,
    [0x04] = PRESENT | VEX_ONLY | W0,
    [0x05] = PRESENT | VEX_ONLY | W0,
    [0x06] = PRESENT | VEX_ONLY | BINARY | ONLY_256 | W0,
    [0x08] = PRESENT,
    [0x09] = PRESENT,
    [0x0a] = PRESENT | BINARY,
    [0x0b] = PRESENT | BINARY,
    [0x0c] = PRESENT | BINARY,
    [0x0d] = PRESENT | BINARY,
    [0x0e] = PRESENT | BINARY | AVX2_256,
    [0x0f] = PRESENT | BINARY | ALLOW_MMX | AVX2_256,
    [0x14] = PRESENT | ONLY_128,
    [0x15] = PRESENT | ONLY_128,
    [0x16] = PRESENT | ONLY_128,
    [0x17] = PRESENT | ONLY_128,
    [0x18] = PRESENT | VEX_ONLY | BINARY | ONLY_256 | W0,
    [0x19] = PRESENT | VEX_ONLY | ONLY_256 | W0,
    [0x1d] = PRESENT | VEX_ONLY | W0 | REQUIRES_F16C,
    [0x20] = PRESENT | BINARY | ONLY_128,
    [0x21] = PRESENT | BINARY | ONLY_128,
    [0x22] = PRESENT | BINARY | ONLY_128,
    [0x38] = PRESENT | VEX_ONLY | BINARY | ONLY_256 | W0 | REQUIRES_AVX2,
    [0x39] = PRESENT | VEX_ONLY | ONLY_256 | W0 | REQUIRES_AVX2,
    [0x40] = PRESENT | BINARY,
    [0x41] = PRESENT | BINARY | ONLY_128,
    [0x42] = PRESENT | BINARY | AVX2_256,
    [0x44] = PRESENT | BINARY | ONLY_128 | REQUIRES_PCLMULQDQ,
    [0x46] = PRESENT | VEX_ONLY | BINARY | ONLY_256 | W0 | REQUIRES_AVX2,
    [0x4a] = PRESENT | VEX_ONLY | BINARY | W0,
    [0x4b] = PRESENT | VEX_ONLY | BINARY | W0,
    [0x4c] = PRESENT | VEX_ONLY | BINARY | W0 | AVX2_256,
    [0x60] = PRESENT | ONLY_128 | REQUIRES_SSE42,
    [0x61] = PRESENT | ONLY_128 | REQUIRES_SSE42,
    [0x62] = PRESENT | ONLY_128 | REQUIRES_SSE42,
    [0x63] = PRESENT | ONLY_128 | REQUIRES_SSE42,
    [0xcc] = PRESENT | LEGACY_ONLY | NO_PREFIX | REQUIRES_SHA,
    [0xdf] = PRESENT | ONLY_128 | REQUIRES_AES,
    [0xce ... 0xcf] = PRESENT | BINARY | REQUIRES_GFNI | W1,
};

void x86_simd_mpsadbw(X86Vector* out, const X86Vector* left, const X86Vector* right,
                      unsigned bytes, unsigned immediate) {
    for (unsigned base = 0; base < bytes; base += 16) {
        unsigned control = immediate >> ((base & 16) ? 3 : 0);
        unsigned l = base + (control & 4), r = base + 4 * (control & 3);
        for (unsigned i = 0; i < 8; i++) {
            unsigned sum = 0;
            for (unsigned j = 0; j < 4; j++) {
                sum += abs(left->b[l + i + j] - right->b[r + j]);
            }
            out->w[base / 2 + i] = sum;
        }
    }
}

static bool execute_map3a(DisasContext* ctx, unsigned op, const X86Vex* vex) {
    unsigned form = map3a_forms[op];
    if (!form) {
        return false;
    }
    if (op == 0x44 && vex && vex->vector256) {
        form = BINARY | REQUIRES_VPCLMULQDQ;
    }
    SimdExtra d = decode_extra(ctx, op, form, vex);
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    unsigned imm = x86_fetch(ctx, 1);
    unsigned n = d.width;
    X86Vector dst = x86_simd_reg(a, d.reg, d.mmx);
    X86Vector left = vex && (form & BINARY) ? *x86_vec(a, vex->vvvv) : dst;
    X86Vector out = {0};
    bool wide = a->long_mode && (ctx->rex & 8);

    if (op >= 0x14 && op <= 0x17) {
        unsigned lane = op == 0x14 ? 1 : op == 0x15       ? 2
                                     : op == 0x16 && wide ? 8
                                                          : 4;
        uint64_t value = vec_lane(&dst, imm & (16 / lane - 1), lane);
        x86_write_operand(ctx, d.rm, d.rm.mem ? lane : MAX(lane, 4), value);
        return true;
    } else if (op == 0x19 || op == 0x39) {
        unsigned base = 2 * (imm & 1);
        out.q[0] = dst.q[base];
        out.q[1] = dst.q[base + 1];
        write_vector_operand(&d, &out, 16);
        return true;
    } else if (op == 0x1d) { /* VCVTPS2PH */
        float_status status = x86_sse_status(a->mxcsr);

        set_flush_to_zero(false, &status);
        if (!(imm & 4)) {
            set_float_rounding_mode(imm & 3, &status);
        }
        for (unsigned i = 0; i < n / 4; i++) {
            out.w[i] = float32_to_float16(dst.l[i], true, &status);
        }
        x86_sse_exceptions(cpu, &status);
        write_vector_operand(&d, &out, n / 2);
        return true;
    } else if (op == 0x20 || op == 0x22) {
        unsigned lane = op == 0x20 ? 1 : wide ? 8
                                              : 4;
        uint64_t value = d.rm.mem ? x86_read_operand(ctx, d.rm, lane) : x86_gpr_read(a, d.rm.reg, lane, 0);
        out = left;
        vec_put(&out, imm & (16 / lane - 1), lane, value);
    } else if (op == 0x21) {
        X86Vector source = x86_simd_load(ctx, d.rm, d.rm.mem ? 4 : 16, false, 0);
        out = left;
        x86_insert_ps(&out, source.l[d.rm.mem ? 0 : imm >> 6], imm);
    } else if (op == 0x18 || op == 0x38) {
        X86Vector source = x86_simd_load(ctx, d.rm, 16, false, 0);
        unsigned base = 2 * (imm & 1);
        out = left;
        out.q[base] = source.q[0];
        out.q[base + 1] = source.q[1];
    } else if (op == 0x0a || op == 0x0b) {
        X86Vector source = x86_simd_load(ctx, d.rm, op & 1 ? 8 : 4, false, 0);
        out = left;
        d.vex_width = vex ? 16 : 0;
        round_vector(&d, &out, &source, imm);
    } else {
        bool strings = op >= 0x60 && op <= 0x63;
        unsigned alignment = vex || d.mmx || strings ? 0 : 16;
        X86Vector source = x86_simd_load(ctx, d.rm, n, d.mmx, alignment);

        if (strings) {
            compare_strings(&d, &dst, &source, vex, imm);
            return true;
        } else if (op == 0xcc) { /* SHA1RNDS4 */
            sha1_rounds(&out, &left, &source, imm);
        } else if (op == 0xdf) { /* AESKEYGENASSIST */
            out.l[0] = isa_aes_subword(source.l[1]);
            out.l[1] = ror32(out.l[0], 8) ^ imm;
            out.l[2] = isa_aes_subword(source.l[3]);
            out.l[3] = ror32(out.l[2], 8) ^ imm;
        } else if (op <= 1) { /* VPERMQ/PD */
            for (unsigned i = 0; i < 4; i++) {
                out.q[i] = source.q[(imm >> (2 * i)) & 3];
            }
        } else if (op == 0x04 || op == 0x05) {
            if (op == 0x04) {
                x86_shuffle_dwords(&out, &source, n, imm);
            } else {
                x86_shuffle_fp(&out, &source, &source, n, 8, imm);
            }
        } else if (op == 0x06 || op == 0x46) {
            for (unsigned i = 0; i < 2; i++, imm >>= 4) {
                if (!(imm & 8)) {
                    const X86Vector* src = imm & 2 ? &source : &left;
                    unsigned base = 2 * (imm & 1);
                    out.q[2 * i] = src->q[base];
                    out.q[2 * i + 1] = src->q[base + 1];
                }
            }
        } else if (op == 0x08 || op == 0x09) {
            round_vector(&d, &out, &source, imm);
        } else if (op == 0x02 || (op >= 0x0c && op <= 0x0e)) {
            unsigned lane = op == 0x0e ? 2 : op == 0x0d ? 8
                                                        : 4;
            for (unsigned i = 0; i < n / lane; i++) {
                const X86Vector* src = imm & (1U << (i % 8)) ? &source : &left;
                vec_put(&out, i, lane, vec_lane(src, i, lane));
            }
        } else if (op == 0x0f) {
            x86_align_elements(&out, &left, &source, n, MIN(n, 16), 1, imm);
        } else if (op == 0x44) {
            x86_simd_clmul(&out, &left, &source, n, imm);
        } else if (op == 0xce || op == 0xcf) {
            x86_simd_gfni(&out, &left, &source, n, 3, op, imm);
        } else if (op == 0x40 || op == 0x41) {
            dot_product(&d, &out, &left, &source, imm);
        } else if (op == 0x42) {
            x86_simd_mpsadbw(&out, &left, &source, n, imm);
        } else {
            unsigned reg = (imm >> 4) & (a->long_mode ? 15 : 7);
            choose_lanes(&out, &left, &source, x86_vec(a, reg), n,
                         op == 0x4a ? 4 : op == 0x4b ? 8
                                                     : 1);
        }
    }
    store_result(&d, &out);
    return true;
}

bool x86_execute_simd_extra(DisasContext* ctx, unsigned map, unsigned op, const X86Vex* vex) {
    if (execute_vex_digest(ctx, op, vex)) {
        return true;
    }
    return map == 2 ? execute_map38(ctx, op, vex) : execute_map3a(ctx, op, vex);
}
