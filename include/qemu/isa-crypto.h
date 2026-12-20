/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef AEMU_ISA_CRYPTO_H
#define AEMU_ISA_CRYPTO_H

#include "qemu/bitops.h"
#include "qemu/host-utils.h"

static inline __uint128_t isa_clmul64(uint64_t lhs, uint64_t rhs) {
    __uint128_t product = 0;

    while (rhs) {
        product ^= (__uint128_t)lhs << ctz64(rhs);
        rhs &= rhs - 1;
    }
    return product;
}

uint64_t isa_aes_round(uint64_t lo, uint64_t hi, bool inverse, bool mix);
uint64_t isa_aes_mix_columns(uint64_t value, bool inverse);
uint32_t isa_aes_subword(uint32_t word);
uint8_t isa_sm4_substitute(uint8_t byte);
uint32_t isa_sm4_subword(uint32_t word);

/* SM4 uses a different linear transform for the key schedule. */
static inline uint32_t isa_sm4_transform(uint32_t word, bool key_schedule) {
    uint32_t x = isa_sm4_subword(word);
    if (key_schedule) {
        return x ^ rol32(x, 13) ^ rol32(x, 23);
    }
    return x ^ rol32(x, 2) ^ rol32(x, 10) ^ rol32(x, 18) ^ rol32(x, 24);
}

static inline uint32_t sha256_sig0(uint32_t x) {
    return ror32(x, 7) ^ ror32(x, 18) ^ (x >> 3);
}

static inline uint32_t sha256_sig1(uint32_t x) {
    return ror32(x, 17) ^ ror32(x, 19) ^ (x >> 10);
}

static inline uint32_t sha256_sum0(uint32_t x) {
    return ror32(x, 2) ^ ror32(x, 13) ^ ror32(x, 22);
}

static inline uint32_t sha256_sum1(uint32_t x) {
    return ror32(x, 6) ^ ror32(x, 11) ^ ror32(x, 25);
}

static inline uint64_t sha512_sig0(uint64_t x) {
    return ror64(x, 1) ^ ror64(x, 8) ^ (x >> 7);
}

static inline uint64_t sha512_sig1(uint64_t x) {
    return ror64(x, 19) ^ ror64(x, 61) ^ (x >> 6);
}

static inline uint64_t sha512_sum0(uint64_t x) {
    return ror64(x, 28) ^ ror64(x, 34) ^ ror64(x, 39);
}

static inline uint64_t sha512_sum1(uint64_t x) {
    return ror64(x, 14) ^ ror64(x, 18) ^ ror64(x, 41);
}

static inline uint32_t sm3_p0(uint32_t x) {
    return x ^ rol32(x, 9) ^ rol32(x, 17);
}

static inline uint32_t sm3_p1(uint32_t x) {
    return x ^ rol32(x, 15) ^ rol32(x, 23);
}

#endif
