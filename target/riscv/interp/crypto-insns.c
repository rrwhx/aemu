/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * RISC-V scalar cryptography and related bit-manipulation instructions.
 * Based on QEMU's RISC-V crypto helpers and translation routines.
 * Copyright (c) 2021 Ruibo Lu <luruibo2000@163.com>
 * Copyright (c) 2021 Zewen Ye <lustrew@foxmail.com>
 */

#include "qemu/osdep.h"
#include "crypto-internals.h"
#include "insns.h"

#define EXT(name) (riscv_cpu_cfg(env)->ext_##name)

GPR_INSN_IF(brev8, EXT(zbkb), insn_brev8(RS1))
GPR_INSN_IF(pack, EXT(zbkb), (uint32_t)RS1 | (RS2 << 32))
GPR_INSN_IF(packh, EXT(zbkb), (uint8_t)RS1 | ((uint16_t)(uint8_t)RS2 << 8))
GPR_INSN_IF(packw, EXT(zbkb), (int32_t)((uint16_t)RS1 | ((uint32_t)RS2 << 16)))

GPR_INSN_IF(clmul, EXT(zbc) || EXT(zbkc), (uint64_t)isa_clmul64(RS1, RS2))
GPR_INSN_IF(clmulh, EXT(zbc) || EXT(zbkc), (uint64_t)(isa_clmul64(RS1, RS2) >> 64))
GPR_INSN_IF(clmulr, EXT(zbc), (uint64_t)(isa_clmul64(RS1, RS2) >> 63))

static uint64_t xperm(uint64_t value, uint64_t indices, unsigned width)
{
    uint64_t mask = (1u << width) - 1;
    uint64_t result = 0;

    for (unsigned i = 0; i < 64; i += width) {
        unsigned source = ((indices >> i) & mask) * width;

        if (source < 64) {
            result |= ((value >> source) & mask) << i;
        }
    }
    return result;
}

GPR_INSN_IF(xperm4, EXT(zbkx), xperm(RS1, RS2, 4))
GPR_INSN_IF(xperm8, EXT(zbkx), xperm(RS1, RS2, 8))

/* Multiply each byte by x in the AES field. */
uint32_t riscv_aes_key_subword(uint32_t word, unsigned round)
{
    static const uint8_t rcon[] = {
        0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36,
    };

    if (round < ARRAY_SIZE(rcon)) {
        return isa_aes_subword(ror32(word, 8)) ^ rcon[round];
    }
    return isa_aes_subword(word);
}

static uint64_t aes_key1(uint32_t word, unsigned round)
{
    word = riscv_aes_key_subword(word, round);
    return word | ((uint64_t)word << 32);
}

static uint64_t aes_key2(uint64_t lhs, uint64_t rhs)
{
    uint32_t lo = (lhs >> 32) ^ rhs;
    uint32_t hi = lo ^ (rhs >> 32);

    return lo | ((uint64_t)hi << 32);
}

GPR_INSN_IF(aes64es, EXT(zkne), isa_aes_round(RS1, RS2, false, false))
GPR_INSN_IF(aes64esm, EXT(zkne), isa_aes_round(RS1, RS2, false, true))
GPR_INSN_IF(aes64ds, EXT(zknd), isa_aes_round(RS1, RS2, true, false))
GPR_INSN_IF(aes64dsm, EXT(zknd), isa_aes_round(RS1, RS2, true, true))
GPR_INSN_IF(aes64im, EXT(zknd), isa_aes_mix_columns(RS1, true))
GPR_INSN_IF(aes64ks1i, (EXT(zknd) || EXT(zkne)) && a->imm <= 10,
            aes_key1(RS1 >> 32, a->imm))
GPR_INSN_IF(aes64ks2, EXT(zknd) || EXT(zkne), aes_key2(RS1, RS2))

GPR_INSN_IF(sha256sig0, EXT(zknh), (int32_t)sha256_sig0(RS1))
GPR_INSN_IF(sha256sig1, EXT(zknh), (int32_t)sha256_sig1(RS1))
GPR_INSN_IF(sha256sum0, EXT(zknh), (int32_t)sha256_sum0(RS1))
GPR_INSN_IF(sha256sum1, EXT(zknh), (int32_t)sha256_sum1(RS1))
GPR_INSN_IF(sha512sig0, EXT(zknh), sha512_sig0(RS1))
GPR_INSN_IF(sha512sig1, EXT(zknh), sha512_sig1(RS1))
GPR_INSN_IF(sha512sum0, EXT(zknh), sha512_sum0(RS1))
GPR_INSN_IF(sha512sum1, EXT(zknh), sha512_sum1(RS1))

GPR_INSN_IF(sm3p0, EXT(zksh), (int32_t)sm3_p0(RS1))
GPR_INSN_IF(sm3p1, EXT(zksh), (int32_t)sm3_p1(RS1))

static uint32_t sm4_round_byte(uint32_t byte)
{
    return byte ^ (byte << 8) ^ (byte << 2) ^ (byte << 18) ^
           ((byte & 0x3f) << 26) ^ ((byte & 0xc0) << 10);
}

static uint32_t sm4_key_byte(uint32_t byte)
{
    return byte ^ ((byte & 0x07) << 29) ^ ((byte & 0xfe) << 7) ^
           ((byte & 0x01) << 23) ^ ((byte & 0xf8) << 13);
}

GPR_INSN_IF(sm4ed, EXT(zksed),
            (int32_t)(RS1 ^ rol32(sm4_round_byte(isa_sm4_substitute(RS2 >> a->shamt)),
                                  a->shamt)))
GPR_INSN_IF(sm4ks, EXT(zksed),
            (int32_t)(RS1 ^ rol32(sm4_key_byte(isa_sm4_substitute(RS2 >> a->shamt)),
                                  a->shamt)))
