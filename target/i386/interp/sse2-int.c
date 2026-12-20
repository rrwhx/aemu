#include "qemu/osdep.h"
#include "sse2.h"
#include "exec/packed-ops.h"

/* Packed integer semantics as in QEMU's target/i386/ops_sse.h.
 * Work on snapshots: ModR/M may name the destination as either source. */
static uint64_t saturate_lane(int64_t v, unsigned n, bool sign) {
    int64_t high = sign ? (int64_t)(mask(n) >> 1) : (int64_t)mask(n);
    int64_t low = sign ? -high - 1 : 0;
    return v < low ? low : v > high ? high
                                    : v;
}

const uint8_t x86_pmov_small_size[6] = {1, 1, 1, 2, 2, 4};
const uint8_t x86_pmov_large_size[6] = {2, 4, 8, 4, 8, 8};

void x86_simd_broadcast(X86Vector* out, unsigned bytes, const X86Vector* source,
                        unsigned tuple_bytes) {
    for (unsigned i = 0; i < bytes; i += tuple_bytes) {
        memcpy(out->b + i, source->b, tuple_bytes);
    }
}

void x86_shuffle_dwords(X86Vector* out, const X86Vector* source, unsigned bytes, unsigned control) {
    for (unsigned i = 0; i < bytes / 4; i++) {
        unsigned index = (control >> (2 * (i & 3))) & 3;
        out->l[i] = source->l[(i & ~3U) + index];
    }
}

void x86_shuffle_words(X86Vector* out, const X86Vector* source, unsigned bytes,
                       unsigned control, bool high) {
    *out = *source;
    for (unsigned base = high ? 4 : 0; base < bytes / 2; base += 8) {
        for (unsigned i = 0; i < 4; i++) {
            out->w[base + i] = source->w[base + ((control >> (2 * i)) & 3)];
        }
    }
}

void x86_shuffle_fp(X86Vector* out, const X86Vector* left, const X86Vector* right,
                    unsigned bytes, unsigned lane, unsigned control) {
    if (lane == 8) {
        for (unsigned i = 0; i < bytes / 8; i += 2, control >>= 2) {
            out->q[i] = left->q[i + (control & 1)];
            out->q[i + 1] = right->q[i + ((control >> 1) & 1)];
        }
    } else {
        for (unsigned i = 0; i < bytes / 4; i++) {
            unsigned select = i & 3;
            const X86Vector* source = select < 2 ? left : right;
            out->l[i] = source->l[(i & ~3U) + ((control >> (2 * select)) & 3)];
        }
    }
}

void x86_align_elements(X86Vector* out, const X86Vector* left, const X86Vector* right,
                        unsigned bytes, unsigned block, unsigned lane, unsigned shift) {
    unsigned elements = block / lane;
    for (unsigned base = 0; base < bytes / lane; base += elements) {
        for (unsigned i = 0; i < elements; i++) {
            unsigned index = i + shift;
            uint64_t value = index < elements ? vec_lane(right, base + index, lane) : index < 2 * elements ? vec_lane(left, base + index - elements, lane)
                                                                                                           : 0;
            vec_put(out, base + i, lane, value);
        }
    }
}

void x86_insert_ps(X86Vector* out, uint32_t value, unsigned control) {
    out->l[(control >> 4) & 3] = value;
    for (unsigned i = 0; i < 4; i++) {
        if (control & (1U << i)) {
            out->l[i] = 0;
        }
    }
}

void x86_pmov_widen(X86Vector* out, const X86Vector* value, unsigned elements,
                    unsigned small, unsigned large, bool sign) {
    for (unsigned i = 0; i < elements; i++) {
        uint64_t element = vec_lane(value, i, small);
        vec_put(out, i, large, sign ? (uint64_t)sext(element, small) : element);
    }
}

uint64_t x86_pmov_narrow(uint64_t value, unsigned small, unsigned large,
                         unsigned opcode) {
    switch (opcode >> 4) {
    case 1: /* VPMOVUS */
        return MIN(value, mask(small));
    case 2: /* VPMOVS */
        return saturate_lane(sext(value, large), small, true);
    default: /* VPMOV, truncation in vec_put */
        return value;
    }
}

void x86_sse_packed_shift(X86Vector* dst, const X86Vector* v, unsigned bytes,
                          unsigned lane, uint64_t count, unsigned direction) {
    for (unsigned i = 0; i < bytes / lane; i++) {
        uint64_t x = x86_packed_shift_lane(vec_lane(v, i, lane), lane, count, direction);
        vec_put(dst, i, lane, x);
    }
}

void x86_sse_packed_int(unsigned op, unsigned bytes, X86Vector* out,
                        const X86Vector* a, const X86Vector* b) {
    /* MMX operates on half a chunk and uses the scalar path below. */
    if (bytes >= 16 && ((op >= 0x74 && op <= 0x76) || op == 0xd4 ||
                        (op >= 0xf8 && op <= 0xfe))) {
        unsigned bits = op == 0xd4 ? 64 : 8U << (op & 3);
        PackedOp operation = op <= 0x76 ? PACKED_EQ : op >= 0xf8 && op <= 0xfb ? PACKED_SUB
                                                                               : PACKED_ADD;
        for (unsigned i = 0; i < bytes; i += 16) {
            packed_128(out->b + i, a->b + i, b->b + i, bits, operation);
        }
        return;
    }
    if ((op >= 0x60 && op <= 0x62) || (op >= 0x68 && op <= 0x6a) || op == 0x6c || op == 0x6d) {
        unsigned lane = op >= 0x6c ? 8 : 1U << (op & 3);
        unsigned group = MIN(bytes, 16) / lane;
        unsigned half = group / 2;
        unsigned start = (op >= 0x68 && op != 0x6c) ? half : 0;
        for (unsigned base = 0; base < bytes / lane; base += group) {
            for (unsigned i = 0; i < half; i++) {
                vec_put(out, base + 2 * i, lane, vec_lane(a, base + start + i, lane));
                vec_put(out, base + 2 * i + 1, lane, vec_lane(b, base + start + i, lane));
            }
        }
        return;
    }
    if (op == 0x63 || op == 0x67 || op == 0x6b) {
        unsigned lane = op == 0x6b ? 2 : 1;
        unsigned group = MIN(bytes, 16) / lane;
        unsigned half = group / 2;
        for (unsigned base = 0; base < bytes / lane; base += group) {
            for (unsigned i = 0; i < group; i++) {
                uint64_t x = vec_lane(i < half ? a : b, base / 2 + i % half, 2 * lane);
                vec_put(out, base + i, lane, saturate_lane(sext(x, 2 * lane), lane, op != 0x67));
            }
        }
        return;
    }
    if ((op >= 0xd1 && op <= 0xd3) || (op >= 0xe1 && op <= 0xe2) || (op >= 0xf1 && op <= 0xf3)) {
        x86_sse_packed_shift(out, a, bytes, 1U << (op & 3), b->q[0],
                             op < 0xe0 ? 2 : op < 0xf0 ? 4
                                                       : 6);
        return;
    }
    if (op == 0xf4 || op == 0xf5 || op == 0xf6) {
        if (op == 0xf5) { /* PMADDWD */
            for (unsigned i = 0; i < bytes / 4; i++) {
                int x = (int16_t)a->w[2 * i] * (int16_t)b->w[2 * i];
                int y = (int16_t)a->w[2 * i + 1] * (int16_t)b->w[2 * i + 1];
                out->l[i] = (uint32_t)x + y;
            }
        } else {
            for (unsigned i = 0; i < bytes / 8; i++) {
                if (op == 0xf4) { /* PMULUDQ */
                    out->q[i] = (uint64_t)a->l[2 * i] * b->l[2 * i];
                } else { /* PSADBW */
                    unsigned sum = 0;
                    for (unsigned j = i * 8; j < i * 8 + 8; j++) {
                        sum += abs((int)a->b[j] - b->b[j]);
                    }
                    out->q[i] = sum;
                }
            }
        }
        return;
    }
    unsigned lane;
    switch (op) {
    case 0x64:
    case 0x65:
    case 0x66:
    case 0x74:
    case 0x75:
    case 0x76:
    case 0xf8:
    case 0xf9:
    case 0xfa:
    case 0xfb:
    case 0xfc:
    case 0xfd:
    case 0xfe:
        lane = 1U << (op & 3);
        break;
    case 0xd5:
    case 0xd9:
    case 0xdd:
    case 0xe3:
    case 0xe4:
    case 0xe5:
    case 0xe9:
    case 0xea:
    case 0xed:
    case 0xee:
        lane = 2;
        break;
    case 0xd4:
    case 0xdb:
    case 0xdf:
    case 0xeb:
    case 0xef:
        lane = 8;
        break;
    default:
        lane = 1;
        break;
    }
    for (unsigned i = 0; i < bytes / lane; i++) {
        uint64_t x = vec_lane(a, i, lane), y = vec_lane(b, i, lane), r;
        int64_t sx = sext(x, lane), sy = sext(y, lane);
        switch (op) {
        case 0x64:
        case 0x65:
        case 0x66:
            r = -(sx > sy);
            break;
        case 0x74:
        case 0x75:
        case 0x76:
            r = -(x == y);
            break;
        case 0xd4:
        case 0xfc:
        case 0xfd:
        case 0xfe:
            r = x + y;
            break;
        case 0xf8:
        case 0xf9:
        case 0xfa:
        case 0xfb:
            r = x - y;
            break;
        case 0xd5:
            r = x * y;
            break;
        case 0xd8:
        case 0xd9:
            r = x < y ? 0 : x - y;
            break;
        case 0xda:
            r = x < y ? x : y;
            break;
        case 0xdb:
            r = x & y;
            break;
        case 0xdc:
        case 0xdd:
            r = saturate_lane(x + y, lane, false);
            break;
        case 0xde:
            r = x > y ? x : y;
            break;
        case 0xdf:
            r = ~x & y;
            break;
        case 0xe0:
        case 0xe3:
            r = (x + y + 1) >> 1;
            break;
        case 0xe4:
            r = (x * y) >> 16;
            break;
        case 0xe5:
            r = (sx * sy) >> 16;
            break;
        case 0xe8:
        case 0xe9:
            r = saturate_lane(sx - sy, lane, true);
            break;
        case 0xea:
            r = sx < sy ? x : y;
            break;
        case 0xeb:
            r = x | y;
            break;
        case 0xec:
        case 0xed:
            r = saturate_lane(sx + sy, lane, true);
            break;
        case 0xee:
            r = sx > sy ? x : y;
            break;
        case 0xef:
            r = x ^ y;
            break;
        default:
            abort(); /* The opcode map only supplies the operations above. */
        }
        vec_put(out, i, lane, r);
    }
}
