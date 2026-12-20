/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * RISC-V vector cryptographic element groups.
 * Based on QEMU's vcrypto helpers, copyright (C) 2023 SiFive, Inc.
 * Written by Codethink Ltd and SiFive.
 */

#include "qemu/osdep.h"
#include "crypto-internals.h"
#include "vector-dispatch.h"
#include "vector_internals.h"

/* GHASH numbers the low-order polynomial terms from the high bit of each byte. */
static __uint128_t ghash_brev8(__uint128_t value)
{
    return ((__uint128_t)insn_brev8(value >> 64) << 64) | insn_brev8(value);
}

static __uint128_t ghash_multiply(__uint128_t state, __uint128_t key)
{
    __uint128_t lhs = ghash_brev8(state);
    __uint128_t rhs = ghash_brev8(key);
    __uint128_t product = 0;

    for (unsigned bit = 0; bit < 128; bit++) {
        if (lhs & 1) {
            product ^= rhs;
        }
        bool reduce = rhs >> 127;
        rhs <<= 1;
        if (reduce) {
            rhs ^= 0x87;
        }
        lhs >>= 1;
    }
    return ghash_brev8(product);
}

static __uint128_t load_eg128(const uint32_t *reg)
{
    __uint128_t value = 0;

    for (unsigned i = 0; i < 4; i++) {
        value |= (__uint128_t)reg[H4(i)] << (i * 32);
    }
    return value;
}

static void store_eg128(uint32_t *reg, __uint128_t value)
{
    for (unsigned i = 0; i < 4; i++) {
        reg[H4(i)] = value >> (i * 32);
    }
}

static void rvv_check_group(CPURISCVState *env, unsigned elements)
{
    if ((env->vl | env->vstart) & (elements - 1)) {
        riscv_raise_exception(env, RISCV_EXCP_ILLEGAL_INST, 0);
    }
}

void rvv_ghash(CPURISCVState *env, RVVOpcode op, void *vd,
               const void *vs1, const void *vs2)
{
    uint32_t *dest = vd;
    const uint32_t *key = vs2, *source = vs1;

    rvv_check_group(env, 4);
    for (unsigned i = env->vstart; i < env->vl; i += 4) {
        __uint128_t state = load_eg128(dest + i);
        if (op == RVV_OP_vghsh_vv) {
            state ^= load_eg128(source + i);
        }
        store_eg128(dest + i, ghash_multiply(state, load_eg128(key + i)));
    }
    env->vstart = 0;
}

static __uint128_t aes_group_round(__uint128_t state, __uint128_t key,
                                   bool inverse, bool mix)
{
    uint64_t lo = isa_aes_round(state, state >> 64, inverse, mix && !inverse) ^ (uint64_t)key;
    uint64_t hi = isa_aes_round(state >> 64, state, inverse, mix && !inverse) ^ (uint64_t)(key >> 64);

    if (mix && inverse) {
        lo = isa_aes_mix_columns(lo, true);
        hi = isa_aes_mix_columns(hi, true);
    }
    return ((__uint128_t)hi << 64) | lo;
}

static __uint128_t aes_group_key(__uint128_t previous, __uint128_t key, unsigned round)
{
    __uint128_t result = 0;
    uint32_t word = riscv_aes_key_subword(key >> 96, round);

    for (unsigned i = 0; i < 4; i++) {
        word ^= (uint32_t)(previous >> (i * 32));
        result |= (__uint128_t)word << (i * 32);
    }
    return result;
}

static __uint128_t aes_group(RVVOpcode op, __uint128_t state, __uint128_t key, unsigned imm)
{
    unsigned round = imm & 15;

    switch (op) {
    case RVV_OP_vaesef_vv:
    case RVV_OP_vaesef_vs:
        return aes_group_round(state, key, false, false);
    case RVV_OP_vaesem_vv:
    case RVV_OP_vaesem_vs:
        return aes_group_round(state, key, false, true);
    case RVV_OP_vaesdf_vv:
    case RVV_OP_vaesdf_vs:
        return aes_group_round(state, key, true, false);
    case RVV_OP_vaesdm_vv:
    case RVV_OP_vaesdm_vs:
        return aes_group_round(state, key, true, true);
    case RVV_OP_vaesz_vs:
        return state ^ key;
    case RVV_OP_vaeskf1_vi:
        if (round == 0 || round > 10) {
            round ^= 8;
        }
        return aes_group_key(key, key, round - 1);
    case RVV_OP_vaeskf2_vi:
        if (round < 2 || round > 14) {
            round ^= 8;
        }
        return aes_group_key(state, key, round & 1 ? 10 : (round - 1) / 2);
    default:
        g_assert_not_reached();
    }
}

void rvv_aes(CPURISCVState *env, RVVOpcode op, void *vd,
             const void *vs2, unsigned imm, bool broadcast)
{
    uint32_t *dest = vd;
    const uint32_t *key = vs2;

    rvv_check_group(env, 4);
    for (unsigned i = env->vstart; i < env->vl; i += 4) {
        __uint128_t state = load_eg128(dest + i);
        __uint128_t element_key = load_eg128(key + (broadcast ? 0 : i));
        store_eg128(dest + i, aes_group(op, state, element_key, imm));
    }
    env->vstart = 0;
}

static uint32_t sm4_round_constant(unsigned round)
{
    uint32_t word = 0;

    for (unsigned byte = 0; byte < 4; byte++) {
        word = (word << 8) | (uint8_t)(7 * (round * 4 + byte));
    }
    return word;
}

static void sm4_group(uint32_t out[4], uint32_t state[8], const uint32_t key[4],
                      bool key_schedule)
{
    for (unsigned i = 0; i < 4; i++) {
        uint32_t x = state[i + 1] ^ state[i + 2] ^ state[i + 3] ^ key[i];
        state[i + 4] = state[i] ^ isa_sm4_transform(x, key_schedule);
    }
    for (unsigned i = 0; i < 4; i++) {
        out[H4(i)] = state[i + 4];
    }
}

void rvv_sm4(CPURISCVState *env, RVVOpcode op, void *vd,
             const void *vs2, unsigned imm)
{
    uint32_t *dest = vd;
    const uint32_t *source = vs2;
    bool key_schedule = op == RVV_OP_vsm4k_vi;
    unsigned first_round = (imm & 7) * 4;

    rvv_check_group(env, 4);
    for (unsigned i = env->vstart; i < env->vl; i += 4) {
        const uint32_t *key = source + (op == RVV_OP_vsm4r_vs ? 0 : i);
        uint32_t state[8], round_keys[4];

        for (unsigned j = 0; j < 4; j++) {
            state[j] = key_schedule ? key[H4(j)] : dest[i + H4(j)];
            round_keys[j] = key_schedule ? sm4_round_constant(first_round + j) : key[H4(j)];
        }
        sm4_group(dest + i, state, round_keys, key_schedule);
    }
    env->vstart = 0;
}

/* In the 32-bit form each rotate and shift consumes the low 32 bits.
 * The stores truncate the additions to the same width. */
static void sha2_schedule(uint64_t vd[4], const uint64_t vs1[4],
                          const uint64_t vs2[4], bool wide)
{
    const uint64_t w0[] = {vd[1], vd[2], vd[3], vs2[0]};
    const uint64_t w9[] = {vs2[1], vs2[2], vs2[3], vs1[0]};
    uint64_t words[6] = {vs1[2], vs1[3]};

    for (unsigned i = 0; i < 4; i++) {
        uint64_t s0 = wide ? sha512_sig0(w0[i]) : sha256_sig0(w0[i]);
        uint64_t s1 = wide ? sha512_sig1(words[i]) : sha256_sig1(words[i]);

        words[i + 2] = s1 + w9[i] + s0 + vd[i];
    }
    memcpy(vd, words + 2, 4 * sizeof(*vd));
}

static void sha2_compress(uint64_t vd[4], const uint64_t vs2[4],
                          const uint64_t message[2], bool wide)
{
    uint64_t a = vs2[3], b = vs2[2], c = vd[3], d = vd[2];
    uint64_t e = vs2[1], f = vs2[0], g = vd[1], h = vd[0];

    for (unsigned i = 0; i < 2; i++) {
        uint64_t s0 = wide ? sha512_sum0(a) : sha256_sum0(a);
        uint64_t s1 = wide ? sha512_sum1(e) : sha256_sum1(e);
        uint64_t t1 = h + s1 + ((e & f) ^ (~e & g)) + message[i];
        uint64_t t2 = s0 + ((a & b) ^ (a & c) ^ (b & c));

        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    vd[0] = f;
    vd[1] = e;
    vd[2] = b;
    vd[3] = a;
}

void rvv_sha2(CPURISCVState *env, RVVOpcode op, void *vd,
              const void *vs1, const void *vs2, bool wide)
{
    rvv_check_group(env, 4);
    for (unsigned i = env->vstart; i < env->vl; i += 4) {
        uint64_t dest[4], src1[4], src2[4];

        for (unsigned j = 0; j < 4; j++) {
            unsigned elem = i + j;
            dest[j] = wide ? ((uint64_t *)vd)[elem] : ((uint32_t *)vd)[H4(elem)];
            src1[j] = wide ? ((const uint64_t *)vs1)[elem] : ((const uint32_t *)vs1)[H4(elem)];
            src2[j] = wide ? ((const uint64_t *)vs2)[elem] : ((const uint32_t *)vs2)[H4(elem)];
        }
        if (op == RVV_OP_vsha2ms_vv) {
            sha2_schedule(dest, src1, src2, wide);
        } else {
            sha2_compress(dest, src2, src1 + (op == RVV_OP_vsha2ch_vv ? 2 : 0), wide);
        }
        for (unsigned j = 0; j < 4; j++) {
            if (wide) {
                ((uint64_t *)vd)[i + j] = dest[j];
            } else {
                ((uint32_t *)vd)[H4(i + j)] = dest[j];
            }
        }
    }
    env->vstart = 0;
}

static void sm3_compress(uint32_t state[8], const uint32_t words[8], unsigned round)
{
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];

    for (unsigned i = 0; i < 2; i++, round++) {
        bool early = round < 16;
        uint32_t constant = early ? 0x79cc4519 : 0x7a879d8a;
        uint32_t ff = early ? a ^ b ^ c : (a & b) | (a & c) | (b & c);
        uint32_t gg = early ? e ^ f ^ g : (e & f) | (~e & g);
        uint32_t ra = rol32(a, 12);
        uint32_t ss1 = rol32(ra + e + rol32(constant, round & 31), 7);
        uint32_t tt1 = ff + d + (ss1 ^ ra) + (words[i] ^ words[i + 4]);
        uint32_t tt2 = gg + h + ss1 + words[i];

        d = c;
        c = rol32(b, 9);
        b = a;
        a = tt1;
        h = g;
        g = rol32(f, 19);
        f = e;
        e = sm3_p0(tt2);
    }
    uint32_t result[] = {a, b, c, d, e, f, g, h};
    memcpy(state, result, sizeof(result));
}

static void sm3_schedule(uint32_t state[8], const uint32_t words[8])
{
    uint32_t w[24];

    memcpy(w, state, 8 * sizeof(*w));
    memcpy(w + 8, words, 8 * sizeof(*w));
    for (unsigned i = 0; i < 8; i++) {
        w[i + 16] = sm3_p1(w[i] ^ w[i + 7] ^ rol32(w[i + 13], 15)) ^
                    rol32(w[i + 3], 7) ^ w[i + 10];
    }
    memcpy(state, w + 16, 8 * sizeof(*w));
}

void rvv_sm3(CPURISCVState *env, RVVOpcode op, void *vd,
             const void *vs1, const void *vs2, unsigned imm)
{
    uint32_t *dest = vd;
    bool schedule = op == RVV_OP_vsm3me_vv;
    const uint32_t *source = schedule ? vs1 : vd;
    const uint32_t *message = vs2;

    rvv_check_group(env, 8);
    for (unsigned i = env->vstart; i < env->vl; i += 8) {
        uint32_t state[8], words[8];
        for (unsigned j = 0; j < 8; j++) {
            state[j] = bswap32(source[H4(i + j)]);
            words[j] = bswap32(message[H4(i + j)]);
        }
        if (schedule) {
            sm3_schedule(state, words);
        } else {
            sm3_compress(state, words, 2 * imm);
        }
        for (unsigned j = 0; j < 8; j++) {
            dest[H4(i + j)] = bswap32(state[j]);
        }
    }
    env->vstart = 0;
}
