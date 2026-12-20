/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * A64 Advanced SIMD cryptographic instructions.
 * SHA and SM3/SM4 rounds adapted from QEMU's crypto_helper.c.
 * Copyright (C) 2013 - 2018 Linaro Ltd <ard.biesheuvel@linaro.org>
 */

#include "qemu/osdep.h"
#include "qemu/isa-crypto.h"
#include "insns.h"

typedef union CryptoState {
    uint32_t words[4];
    uint64_t l[2];
} CryptoState;

#if HOST_BIG_ENDIAN
#define WORD(state, i) ((state).words[(i) ^ 1])
#else
#define WORD(state, i) ((state).words[i])
#endif

/*
 * SHA-1 logical functions
 */

static uint32_t cho(uint32_t x, uint32_t y, uint32_t z)
{
    return (x & (y ^ z)) ^ z;
}

static uint32_t par(uint32_t x, uint32_t y, uint32_t z)
{
    return x ^ y ^ z;
}

static uint32_t maj(uint32_t x, uint32_t y, uint32_t z)
{
    return (x & y) | ((x | y) & z);
}

static void crypto_sha1su0(uint64_t *rd, const uint64_t *rn, const uint64_t *rm)
{
    uint64_t d0, d1;

    d0 = rd[1] ^ rd[0] ^ rm[0];
    d1 = rn[0] ^ rd[1] ^ rm[1];
    rd[0] = d0;
    rd[1] = d1;
}

static void crypto_sha1_3reg(uint64_t *rd, const uint64_t *rn,
                             const uint64_t *rm, uint32_t (*fn)(CryptoState *d))
{
    CryptoState d = { .l = { rd[0], rd[1] } };
    CryptoState n = { .l = { rn[0], rn[1] } };
    CryptoState m = { .l = { rm[0], rm[1] } };
    int i;

    for (i = 0; i < 4; i++) {
        uint32_t t = fn(&d);

        t += rol32(WORD(d, 0), 5) + WORD(n, 0)
             + WORD(m, i);

        WORD(n, 0) = WORD(d, 3);
        WORD(d, 3) = WORD(d, 2);
        WORD(d, 2) = ror32(WORD(d, 1), 2);
        WORD(d, 1) = WORD(d, 0);
        WORD(d, 0) = t;
    }
    rd[0] = d.l[0];
    rd[1] = d.l[1];
}

static uint32_t do_sha1c(CryptoState *d)
{
    return cho(WORD(*d, 1), WORD(*d, 2), WORD(*d, 3));
}

static void crypto_sha1c(uint64_t *rd, const uint64_t *rn, const uint64_t *rm)
{
    crypto_sha1_3reg(rd, rn, rm, do_sha1c);
}

static uint32_t do_sha1p(CryptoState *d)
{
    return par(WORD(*d, 1), WORD(*d, 2), WORD(*d, 3));
}

static void crypto_sha1p(uint64_t *rd, const uint64_t *rn, const uint64_t *rm)
{
    crypto_sha1_3reg(rd, rn, rm, do_sha1p);
}

static uint32_t do_sha1m(CryptoState *d)
{
    return maj(WORD(*d, 1), WORD(*d, 2), WORD(*d, 3));
}

static void crypto_sha1m(uint64_t *rd, const uint64_t *rn, const uint64_t *rm)
{
    crypto_sha1_3reg(rd, rn, rm, do_sha1m);
}

static void crypto_sha1h(uint64_t *rd, const uint64_t *rm)
{
    CryptoState m = { .l = { rm[0], rm[1] } };

    WORD(m, 0) = ror32(WORD(m, 0), 2);
    WORD(m, 1) = WORD(m, 2) = WORD(m, 3) = 0;

    rd[0] = m.l[0];
    rd[1] = m.l[1];
}

static void crypto_sha1su1(uint64_t *rd, const uint64_t *rm)
{
    CryptoState d = { .l = { rd[0], rd[1] } };
    CryptoState m = { .l = { rm[0], rm[1] } };

    WORD(d, 0) = rol32(WORD(d, 0) ^ WORD(m, 1), 1);
    WORD(d, 1) = rol32(WORD(d, 1) ^ WORD(m, 2), 1);
    WORD(d, 2) = rol32(WORD(d, 2) ^ WORD(m, 3), 1);
    WORD(d, 3) = rol32(WORD(d, 3) ^ WORD(d, 0), 1);

    rd[0] = d.l[0];
    rd[1] = d.l[1];
}

/*
 * The SHA-256 logical functions, according to
 * http://csrc.nist.gov/groups/STM/cavp/documents/shs/sha256-384-512.pdf
 */

static void crypto_sha256h(uint64_t *rd, const uint64_t *rn, const uint64_t *rm)
{
    CryptoState d = { .l = { rd[0], rd[1] } };
    CryptoState n = { .l = { rn[0], rn[1] } };
    CryptoState m = { .l = { rm[0], rm[1] } };
    int i;

    for (i = 0; i < 4; i++) {
        uint32_t t = cho(WORD(n, 0), WORD(n, 1), WORD(n, 2))
                     + WORD(n, 3) + sha256_sum1(WORD(n, 0))
                     + WORD(m, i);

        WORD(n, 3) = WORD(n, 2);
        WORD(n, 2) = WORD(n, 1);
        WORD(n, 1) = WORD(n, 0);
        WORD(n, 0) = WORD(d, 3) + t;

        t += maj(WORD(d, 0), WORD(d, 1), WORD(d, 2))
             + sha256_sum0(WORD(d, 0));

        WORD(d, 3) = WORD(d, 2);
        WORD(d, 2) = WORD(d, 1);
        WORD(d, 1) = WORD(d, 0);
        WORD(d, 0) = t;
    }

    rd[0] = d.l[0];
    rd[1] = d.l[1];
}

static void crypto_sha256h2(uint64_t *rd, const uint64_t *rn, const uint64_t *rm)
{
    CryptoState d = { .l = { rd[0], rd[1] } };
    CryptoState n = { .l = { rn[0], rn[1] } };
    CryptoState m = { .l = { rm[0], rm[1] } };
    int i;

    for (i = 0; i < 4; i++) {
        uint32_t t = cho(WORD(d, 0), WORD(d, 1), WORD(d, 2))
                     + WORD(d, 3) + sha256_sum1(WORD(d, 0))
                     + WORD(m, i);

        WORD(d, 3) = WORD(d, 2);
        WORD(d, 2) = WORD(d, 1);
        WORD(d, 1) = WORD(d, 0);
        WORD(d, 0) = WORD(n, 3 - i) + t;
    }

    rd[0] = d.l[0];
    rd[1] = d.l[1];
}

static void crypto_sha256su0(uint64_t *rd, const uint64_t *rm)
{
    CryptoState d = { .l = { rd[0], rd[1] } };
    CryptoState m = { .l = { rm[0], rm[1] } };

    WORD(d, 0) += sha256_sig0(WORD(d, 1));
    WORD(d, 1) += sha256_sig0(WORD(d, 2));
    WORD(d, 2) += sha256_sig0(WORD(d, 3));
    WORD(d, 3) += sha256_sig0(WORD(m, 0));

    rd[0] = d.l[0];
    rd[1] = d.l[1];
}

static void crypto_sha256su1(uint64_t *rd, const uint64_t *rn, const uint64_t *rm)
{
    CryptoState d = { .l = { rd[0], rd[1] } };
    CryptoState n = { .l = { rn[0], rn[1] } };
    CryptoState m = { .l = { rm[0], rm[1] } };

    WORD(d, 0) += sha256_sig1(WORD(m, 2)) + WORD(n, 1);
    WORD(d, 1) += sha256_sig1(WORD(m, 3)) + WORD(n, 2);
    WORD(d, 2) += sha256_sig1(WORD(d, 0)) + WORD(n, 3);
    WORD(d, 3) += sha256_sig1(WORD(d, 1)) + WORD(m, 0);

    rd[0] = d.l[0];
    rd[1] = d.l[1];
}

/*
 * The SHA-512 logical functions (same as above but using 64-bit operands)
 */

static uint64_t cho512(uint64_t x, uint64_t y, uint64_t z)
{
    return (x & (y ^ z)) ^ z;
}

static uint64_t maj512(uint64_t x, uint64_t y, uint64_t z)
{
    return (x & y) | ((x | y) & z);
}

static void crypto_sha512h(uint64_t *rd, const uint64_t *rn, const uint64_t *rm)
{
    uint64_t d0 = rd[0];
    uint64_t d1 = rd[1];

    d1 += sha512_sum1(rm[1]) + cho512(rm[1], rn[0], rn[1]);
    d0 += sha512_sum1(d1 + rm[0]) + cho512(d1 + rm[0], rm[1], rn[0]);

    rd[0] = d0;
    rd[1] = d1;
}

static void crypto_sha512h2(uint64_t *rd, const uint64_t *rn, const uint64_t *rm)
{
    uint64_t d0 = rd[0];
    uint64_t d1 = rd[1];

    d1 += sha512_sum0(rm[0]) + maj512(rn[0], rm[1], rm[0]);
    d0 += sha512_sum0(d1) + maj512(d1, rm[0], rm[1]);

    rd[0] = d0;
    rd[1] = d1;
}

static void crypto_sha512su0(uint64_t *rd, const uint64_t *rn)
{
    uint64_t d0 = rd[0];
    uint64_t d1 = rd[1];

    d0 += sha512_sig0(rd[1]);
    d1 += sha512_sig0(rn[0]);

    rd[0] = d0;
    rd[1] = d1;
}

static void crypto_sha512su1(uint64_t *rd, const uint64_t *rn, const uint64_t *rm)
{
    rd[0] += sha512_sig1(rn[0]) + rm[0];
    rd[1] += sha512_sig1(rn[1]) + rm[1];
}

static void crypto_sm3partw1(uint64_t *rd, const uint64_t *rn, const uint64_t *rm)
{
    CryptoState d = { .l = { rd[0], rd[1] } };
    CryptoState n = { .l = { rn[0], rn[1] } };
    CryptoState m = { .l = { rm[0], rm[1] } };
    uint32_t t;

    t = WORD(d, 0) ^ WORD(n, 0) ^ ror32(WORD(m, 1), 17);
    WORD(d, 0) = t ^ ror32(t, 17) ^ ror32(t, 9);

    t = WORD(d, 1) ^ WORD(n, 1) ^ ror32(WORD(m, 2), 17);
    WORD(d, 1) = t ^ ror32(t, 17) ^ ror32(t, 9);

    t = WORD(d, 2) ^ WORD(n, 2) ^ ror32(WORD(m, 3), 17);
    WORD(d, 2) = t ^ ror32(t, 17) ^ ror32(t, 9);

    t = WORD(d, 3) ^ WORD(n, 3) ^ ror32(WORD(d, 0), 17);
    WORD(d, 3) = t ^ ror32(t, 17) ^ ror32(t, 9);

    rd[0] = d.l[0];
    rd[1] = d.l[1];
}

static void crypto_sm3partw2(uint64_t *rd, const uint64_t *rn, const uint64_t *rm)
{
    CryptoState d = { .l = { rd[0], rd[1] } };
    CryptoState n = { .l = { rn[0], rn[1] } };
    CryptoState m = { .l = { rm[0], rm[1] } };
    uint32_t t = WORD(n, 0) ^ ror32(WORD(m, 0), 25);

    WORD(d, 0) ^= t;
    WORD(d, 1) ^= WORD(n, 1) ^ ror32(WORD(m, 1), 25);
    WORD(d, 2) ^= WORD(n, 2) ^ ror32(WORD(m, 2), 25);
    WORD(d, 3) ^= WORD(n, 3) ^ ror32(WORD(m, 3), 25) ^
                        ror32(t, 17) ^ ror32(t, 2) ^ ror32(t, 26);

    rd[0] = d.l[0];
    rd[1] = d.l[1];
}

static void crypto_sm3tt(uint64_t *rd, const uint64_t *rn, const uint64_t *rm,
                         unsigned imm2, unsigned opcode)
{
    CryptoState d = { .l = { rd[0], rd[1] } };
    CryptoState n = { .l = { rn[0], rn[1] } };
    CryptoState m = { .l = { rm[0], rm[1] } };
    uint32_t t;

    assert(imm2 < 4);

    if (opcode == 0 || opcode == 2) {
        /* SM3TT1A, SM3TT2A */
        t = par(WORD(d, 3), WORD(d, 2), WORD(d, 1));
    } else if (opcode == 1) {
        /* SM3TT1B */
        t = maj(WORD(d, 3), WORD(d, 2), WORD(d, 1));
    } else {
        /* SM3TT2B */
        t = cho(WORD(d, 3), WORD(d, 2), WORD(d, 1));
    }

    t += WORD(d, 0) + WORD(m, imm2);

    WORD(d, 0) = WORD(d, 1);

    if (opcode < 2) {
        /* SM3TT1A, SM3TT1B */
        t += WORD(n, 3) ^ ror32(WORD(d, 3), 20);

        WORD(d, 1) = ror32(WORD(d, 2), 23);
    } else {
        /* SM3TT2A, SM3TT2B */
        t += WORD(n, 3);
        t ^= rol32(t, 9) ^ rol32(t, 17);

        WORD(d, 1) = ror32(WORD(d, 2), 13);
    }

    WORD(d, 2) = WORD(d, 3);
    WORD(d, 3) = t;

    rd[0] = d.l[0];
    rd[1] = d.l[1];
}

void a64_sm4_round(uint64_t rd[2], const uint64_t rn[2], const uint64_t rm[2], bool keys)
{
    CryptoState d = { .l = { rn[0], rn[1] } };
    CryptoState n = { .l = { rm[0], rm[1] } };
    uint32_t t, i;

    for (i = 0; i < 4; i++) {
        t = WORD(d, (i + 1) % 4) ^
            WORD(d, (i + 2) % 4) ^
            WORD(d, (i + 3) % 4) ^
            WORD(n, i);
        WORD(d, i) ^= isa_sm4_transform(t, keys);
    }

    rd[0] = d.l[0];
    rd[1] = d.l[1];
}

#define CRYPTO_OP(name, feature, action)                 \
    A64_HANDLER(name)                                    \
    {                                                    \
        if (!dc_isar_feature(aa64_##feature, ctx)) {     \
            return false;                                \
        }                                                \
        if (!fp_traps(ctx)) {                            \
            CPUArchState *a = cpu_env(ctx->cpu);         \
            uint64_t *vd = vreg_dest(a, p->rd);          \
            action;                                      \
            a64_clear_v_upper(a, vd);                    \
        }                                                \
        return true;                                     \
    }

#define CRYPTO_RR(name, feature, fn) \
    CRYPTO_OP(name, feature, fn(vd, vreg(a, p->rn)))
#define CRYPTO_RRR(name, feature, fn) \
    CRYPTO_OP(name, feature, fn(vd, vreg(a, p->rn), vreg(a, p->rm)))
#define SM3TT(name, opcode) \
    CRYPTO_OP(name, sm3, crypto_sm3tt(vd, vreg(a, p->rn), vreg(a, p->rm), p->imm, opcode))

void a64_aes_round(uint64_t d[2], const uint64_t key[2], bool inverse, bool mix)
{
    uint64_t lo = d[0] ^ key[0];
    uint64_t hi = d[1] ^ key[1];

    d[0] = isa_aes_round(lo, hi, inverse, mix);
    d[1] = isa_aes_round(hi, lo, inverse, mix);
}

static void aes_mix(uint64_t d[2], const uint64_t n[2], bool inverse)
{
    d[0] = isa_aes_mix_columns(n[0], inverse);
    d[1] = isa_aes_mix_columns(n[1], inverse);
}

static void pmull(uint64_t d[2], uint64_t n, uint64_t m)
{
    __uint128_t product = isa_clmul64(n, m);

    d[0] = product;
    d[1] = product >> 64;
}

static void sha3_xar(uint64_t d[2], const uint64_t n[2], const uint64_t m[2],
                     unsigned amount)
{
    for (unsigned i = 0; i < 2; i++) {
        d[i] = ror64(n[i] ^ m[i], amount);
    }
}

static void sha3_rax1(uint64_t d[2], const uint64_t n[2], const uint64_t m[2])
{
    for (unsigned i = 0; i < 2; i++) {
        d[i] = n[i] ^ rol64(m[i], 1);
    }
}

static void sha3_ternary(uint64_t d[2], const uint64_t n[2], const uint64_t m[2],
                         const uint64_t a[2], bool bcax)
{
    for (unsigned i = 0; i < 2; i++) {
        d[i] = n[i] ^ (bcax ? m[i] & ~a[i] : m[i] ^ a[i]);
    }
}

static void sm3ss1(uint64_t d[2], const uint64_t n[2], const uint64_t m[2],
                   const uint64_t a[2])
{
    uint32_t sum = ror32(n[1] >> 32, 20) + (uint32_t)(m[1] >> 32) +
                   (uint32_t)(a[1] >> 32);

    d[0] = 0;
    d[1] = (uint64_t)ror32(sum, 25) << 32;
}

CRYPTO_OP(AESE, aes, a64_aes_round(vd, vreg(a, p->rm), false, false))
CRYPTO_OP(AESD, aes, a64_aes_round(vd, vreg(a, p->rm), true, false))
CRYPTO_OP(AESMC, aes, aes_mix(vd, vreg(a, p->rn), false))
CRYPTO_OP(AESIMC, aes, aes_mix(vd, vreg(a, p->rn), true))
CRYPTO_OP(PMULL_p64, pmull, pmull(vd, vreg(a, p->rn)[p->q], vreg(a, p->rm)[p->q]))

CRYPTO_RRR(SHA1C, sha1, crypto_sha1c)
CRYPTO_RRR(SHA1P, sha1, crypto_sha1p)
CRYPTO_RRR(SHA1M, sha1, crypto_sha1m)
CRYPTO_RRR(SHA1SU0, sha1, crypto_sha1su0)
CRYPTO_RR(SHA1H, sha1, crypto_sha1h)
CRYPTO_RR(SHA1SU1, sha1, crypto_sha1su1)
CRYPTO_RRR(SHA256H, sha256, crypto_sha256h)
CRYPTO_RRR(SHA256H2, sha256, crypto_sha256h2)
CRYPTO_RRR(SHA256SU1, sha256, crypto_sha256su1)
CRYPTO_RR(SHA256SU0, sha256, crypto_sha256su0)

CRYPTO_RRR(SHA512H, sha512, crypto_sha512h)
CRYPTO_RRR(SHA512H2, sha512, crypto_sha512h2)
CRYPTO_RRR(SHA512SU1, sha512, crypto_sha512su1)
CRYPTO_RR(SHA512SU0, sha512, crypto_sha512su0)
CRYPTO_RRR(RAX1, sha3, sha3_rax1)
CRYPTO_OP(XAR, sha3, sha3_xar(vd, vreg(a, p->rn), vreg(a, p->rm), p->imm))
CRYPTO_OP(EOR3, sha3, sha3_ternary(vd, vreg(a, p->rn), vreg(a, p->rm), vreg(a, p->ra), false))
CRYPTO_OP(BCAX, sha3, sha3_ternary(vd, vreg(a, p->rn), vreg(a, p->rm), vreg(a, p->ra), true))

CRYPTO_RRR(SM3PARTW1, sm3, crypto_sm3partw1)
CRYPTO_RRR(SM3PARTW2, sm3, crypto_sm3partw2)
CRYPTO_OP(SM3SS1, sm3, sm3ss1(vd, vreg(a, p->rn), vreg(a, p->rm), vreg(a, p->ra)))
SM3TT(SM3TT1A, 0)
SM3TT(SM3TT1B, 1)
SM3TT(SM3TT2A, 2)
SM3TT(SM3TT2B, 3)
CRYPTO_OP(SM4E, sm4, a64_sm4_round(vd, vreg(a, p->rn), vreg(a, p->rm), false))
CRYPTO_OP(SM4EKEY, sm4, a64_sm4_round(vd, vreg(a, p->rn), vreg(a, p->rm), true))
