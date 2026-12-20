#include "qemu/osdep.h"
#include "exec/insn-ops.h"
#include "qemu/bit-permute.h"
#include "qemu/isa-crypto.h"

static void check_rotates(void) {
    uint64_t value = UINT64_C(0x8b3ea9df17346c51);
    for (unsigned bits = 8; bits <= 64; bits *= 2) {
        uint64_t mask = UINT64_MAX >> (64 - bits);
        uint64_t right = value & mask, left = right;
        for (unsigned count = 0; count <= 2 * bits; count++) {
            assert(insn_ror(value, count, bits) == right);
            assert(insn_ror(value, -count, bits) == left);
            right = (right >> 1) | ((right & 1) << (bits - 1));
            left = ((left << 1) & mask) | (left >> (bits - 1));
        }
    }
}

static void check_bits(uint64_t value, uint64_t mask) {
    uint64_t extract = 0, deposit = 0;
    for (unsigned i = 0, j = 0; i < 64; i++) {
        if ((mask >> i) & 1) {
            extract |= ((value >> i) & 1) << j;
            deposit |= ((value >> j) & 1) << i;
            j++;
        }
    }
    assert(bit_extract_mask(value, mask) == extract);
    assert(bit_deposit_mask(value, mask) == deposit);
}

/* SM4 example with identical plaintext and key. Exercise both transforms. */
static void check_sm4(void) {
    uint32_t x[4] = {0x01234567, 0x89abcdef, 0xfedcba98, 0x76543210};
    uint32_t k[4] = {0xa3b1bac6, 0x56aa3350, 0x677d9197, 0xb27022dc};
    for (unsigned i = 0; i < 4; i++) {
        k[i] ^= x[i];
    }
    for (unsigned i = 0; i < 32; i++) {
        unsigned a = i % 4, b = (i + 1) % 4, c = (i + 2) % 4, d = (i + 3) % 4;
        uint32_t ck = 0;
        for (unsigned j = 0; j < 4; j++) {
            ck = (ck << 8) | (uint8_t)(7 * (4 * i + j));
        }
        k[a] ^= isa_sm4_transform(k[b] ^ k[c] ^ k[d] ^ ck, true);
        x[a] ^= isa_sm4_transform(x[b] ^ x[c] ^ x[d] ^ k[a], false);
    }
    assert(x[3] == 0x681edf34 && x[2] == 0xd206965e && x[1] == 0x86b3e94f && x[0] == 0x536e4246);
}

int main(void) {
    for (unsigned value = 0; value < 256; value++) {
        for (unsigned mask = 0; mask < 256; mask++) {
            check_bits(value, mask);
        }
    }
    check_bits(UINT64_MAX, UINT64_MAX);
    check_bits(1, UINT64_C(1) << 63);
    uint64_t value = 1;
    for (unsigned i = 0; i < 4096; i++) {
        uint64_t next = value * UINT64_C(6364136223846793005) + 1;
        check_bits(value, next);
        value = next;
    }
    check_rotates();
    check_sm4();
    return 0;
}
