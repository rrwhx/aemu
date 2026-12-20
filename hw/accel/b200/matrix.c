/* Warp-level register fragments and matrix multiply-accumulate. */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "dot.h"

/* Four lanes supply a row of compressed A and a column of B. FP16
 * and TF32 metadata split rows between half-words. Byte inputs use a
 * word per row, with lanes 2 and 3 supplying the high K half for K64. */
static uint64_t sparse_indices(Warp* w, unsigned r, unsigned row, unsigned width,
                               unsigned selector, bool integer) {
    unsigned lane = 4 * (row % 8);
    if (integer) {
        lane += row / 8 + 2 * selector;
        uint64_t bits = reg(w, r, lane);
        if (width == 64) {
            bits |= (uint64_t)reg(w, r, lane + 2) << 32;
        }
        return bits;
    }
    lane += width == 32 ? 2 * selector : selector;
    unsigned shift = row / 8 * 16;
    uint32_t bits = (uint16_t)(reg(w, r, lane) >> shift);
    if (width == 32) {
        bits |= (reg(w, r, lane + 1) >> shift) << 16;
    }
    return bits;
}

/* Each operand fits in 256 floating elements or 512 extended
 * bytes, including the wider B fragment of a sparse product. */
typedef union MatrixFragment {
    float32 fp[16 * 16];
    int16_t integer[16 * 32];
} MatrixFragment;

static inline void unpack_word(B200* s, MatrixFragment* frag, unsigned k,
                               uint32_t word, unsigned pack, unsigned type) {
    if (pack == 4) {
        for (unsigned i = 0; i < 4; i++) {
            uint8_t byte = word >> (8 * i);
            frag->integer[k + i] = b200_matrix_byte(byte, type);
        }
    } else if (pack == 2) {
        frag->fp[k] = b200_half(word, type, &s->fp);
        frag->fp[k + 1] = b200_half(word >> 16, type, &s->fp);
    } else {
        frag->fp[k] = b200_matrix_tf32(word);
    }
}

/* The fragment format fixes the unpacking and dot product in every
 * row. Specialize both loops at the integer and floating entry points. */
static inline QEMU_ALWAYS_INLINE bool warp_mma(B200* s, Warp* w, bool integer) {
    unsigned d = extract64(s->lo, 16, 8), c = (uint8_t)s->hi;
    unsigned ra = extract64(s->lo, 24, 8), rb = extract64(s->lo, 32, 8);
    bool sparse = s->hi & (integer ? 0x100 : 0x200);
    unsigned ta = integer ? extract64(s->hi, 12, 1) : extract64(s->hi, 18, 2);
    unsigned tb = integer ? extract64(s->hi, 14, 1) : ta;
    bool tf32 = !integer && ta == 2;
    unsigned pack = integer ? 4 : tf32 ? 1
                                       : 2;
    /* Depth counts stored elements in A. A sparse B fragment spans
     * twice that range. TF32 has one index nibble per stored value. */
    unsigned depth = s->hi & 0x800 ? 16 : 8;
    if (integer) {
        depth = sparse ? (s->hi & 0x200000 ? 32 : 16) : depth * 2;
    } else if (sparse) {
        depth = tf32 ? depth / 2 : (s->hi & 0x4000 ? 16 : 8);
    }
    unsigned right_depth = sparse ? depth * 2 : depth;
    unsigned meta_bits = depth * (tf32 ? 4 : 2);
    MatrixFragment left, right;
    uint32_t result[16][8];
    bool packed = !integer && !(s->hi & 0x1000);
    unsigned regs = packed ? 2 : 4;
    unsigned meta = extract64(s->lo, 40, 8);
    unsigned selector = extract64(s->lo, 48, 2);
    if (d + regs > 255 || (c + regs > 255 && c != 255) ||
        ra + depth / (pack * 2) > 255 || rb + right_depth / (pack * 4) > 255) {
        return unsupported(s);
    }
    /* Snapshot all fragments before committing aliased destinations. */
    for (unsigned row = 0; row < 16; row++) {
        for (unsigned word = 0; word < depth / pack; word++) {
            unsigned lane = row % 8 * 4 + word % 4;
            uint32_t value = reg(w, ra + 2 * (word / 4) + row / 8, lane);
            unpack_word(s, &left, row * depth + word * pack, value, pack, ta);
        }
    }
    for (unsigned col = 0; col < 8; col++) {
        for (unsigned word = 0; word < right_depth / pack; word++) {
            uint32_t value = reg(w, rb + word / 4, col * 4 + word % 4);
            unpack_word(s, &right, col * right_depth + word * pack, value, pack, tb);
        }
    }
    float transposed[16 * 8];
    bool dense_half = !integer && !sparse && !ta &&
                      b200_finite_tile(left.fp, 16 * depth) &&
                      b200_finite_tile(right.fp, 8 * depth) &&
                      b200_prepare_half(s, transposed, right.fp, depth, 8);
    for (unsigned i = 0; i < 16; i++) {
        uint64_t bits = sparse ? sparse_indices(w, meta, i, meta_bits, selector, integer) : 0;
        if (sparse && tf32) {
            bits = b200_tf32_indices(bits);
        }
        for (unsigned j = 0; j < 8; j++) {
            unsigned lane = i % 8 * 4 + j / 2, r = i / 8 * 2 + j % 2;
            uint32_t v = c == 255 ? 0 : reg(w, c + (packed ? r / 2 : r), lane);
            if (packed) {
                v = b200_widen_half(v >> (16 * (r % 2)), &s->fp);
            }
            result[i][j] = v;
        }
        if (dense_half && b200_half_row(result[i], left.fp + i * depth,
                                        transposed, depth, 8, 8, true)) {
            continue;
        }
        for (unsigned j = 0; j < 8; j++) {
            uint32_t v = result[i][j];
            result[i][j] = integer ? b200_integer_dot(left.integer + i * depth, right.integer + j * right_depth,
                                                      depth, v, sparse, bits, s->hi & 0x40000)
                                   : b200_dot_product(s, left.fp + i * depth, right.fp + j * right_depth, depth, v,
                                                      sparse, bits);
        }
    }
    for (unsigned l = 0; l < LANES; l++) {
        for (unsigned i = 0; i < regs; i++) {
            unsigned pos = packed ? i * 2 : i;
            float32* v = &result[l / 4 + (pos / 2) * 8][(l % 4) * 2 + pos % 2];
            uint32_t word = *v;
            if (packed) {
                word = float32_to_float16(v[0], true, &s->fp) |
                       (uint32_t)float32_to_float16(v[1], true, &s->fp) << 16;
            }
            put(w, d + i, l, word);
        }
    }
#ifdef CONFIG_STAT
    s->profile.tensor_macs += 16 * 8 * depth;
#endif
    return true;
}

bool b200_imma(B200* s, Warp* w) {
    return warp_mma(s, w, true);
}

bool b200_hmma(B200* s, Warp* w) {
    return warp_mma(s, w, false);
}

static float64 double_word(Warp* w, unsigned r, unsigned lane) {
    return r == 255 ? 0 : reg(w, r, lane) | (uint64_t)reg(w, r + 1, lane) << 32;
}

/* Native DMMA.8x8x4. The compiler also uses this fragment to build
 * larger FP64 PTX matrix operations. */
bool b200_dmma(B200* s, Warp* w) {
    unsigned a = extract64(s->lo, 24, 8), b = extract64(s->lo, 32, 8);
    unsigned c = (uint8_t)s->hi, d = extract64(s->lo, 16, 8);
    if (a == 254 || b == 254 || (c > 251 && c != 255) || d > 251) {
        return unsupported(s);
    }
    float64 result[LANES][2];
    for (unsigned lane = 0; lane < LANES; lane++) {
        for (unsigned j = 0; j < 2; j++) {
            unsigned col = lane % 4 * 2 + j;
            float64 v = c == 255 ? 0 : double_word(w, c + 2 * j, lane);
            for (unsigned k = 0; k < 4; k++) {
                float64 x = double_word(w, a, (lane & ~3u) + k);
                float64 y = double_word(w, b, 4 * col + k);
                if (s->hi & 0x100) {
                    x = float64_chs(x);
                }
                if (s->lo >> 63) {
                    y = float64_chs(y);
                }
                v = float64_muladd(x, y, v, 0, &s->fp);
            }
            result[lane][j] = v;
        }
    }
    for (unsigned lane = 0; lane < LANES; lane++) {
        for (unsigned j = 0; j < 2; j++) {
            put(w, d + 2 * j, lane, result[lane][j]);
            put(w, d + 2 * j + 1, lane, result[lane][j] >> 32);
        }
    }
#ifdef CONFIG_STAT
    s->profile.tensor_macs += 8 * 8 * 4;
#endif
    return true;
}
