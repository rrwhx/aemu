/* CDNA 3 ISA sections 7.1 and 7.4. Operands are distributed over a wave.
 * Each lane contributes K_L consecutive inner products. Sparse A packs
 * two values out of every four, with positions supplied by the third VGPR.
 */
typedef enum MatrixFormat {
    MX_F16, MX_BF16, MX_F32, MX_XF32, MX_F64, MX_I8, MX_FP8, MX_BF8,
} MatrixFormat;

typedef struct MatrixOp {
    uint8_t size, depth, blocks;
    MatrixFormat a, b;
    bool sparse;
} MatrixOp;

static const MatrixOp matrix_ops[128] = {
    [V_MFMA_F32_16X16X8_XF32 - 0x380] = { 16, 8, 1, MX_XF32, MX_XF32, false },
    [V_MFMA_F32_32X32X4_XF32 - 0x380] = { 32, 4, 1, MX_XF32, MX_XF32, false },
    [V_MFMA_F32_32X32X1_2B_F32 - 0x380] = { 32, 1, 2, MX_F32, MX_F32, false },
    [V_MFMA_F32_16X16X1_4B_F32 - 0x380] = { 16, 1, 4, MX_F32, MX_F32, false },
    [V_MFMA_F32_4X4X1_16B_F32 - 0x380] = { 4, 1, 16, MX_F32, MX_F32, false },
    [V_MFMA_F32_32X32X2_F32 - 0x380] = { 32, 2, 1, MX_F32, MX_F32, false },
    [V_MFMA_F32_16X16X4_F32 - 0x380] = { 16, 4, 1, MX_F32, MX_F32, false },
    [V_MFMA_F32_32X32X4_2B_F16 - 0x380] = { 32, 4, 2, MX_F16, MX_F16, false },
    [V_MFMA_F32_16X16X4_4B_F16 - 0x380] = { 16, 4, 4, MX_F16, MX_F16, false },
    [V_MFMA_F32_4X4X4_16B_F16 - 0x380] = { 4, 4, 16, MX_F16, MX_F16, false },
    [V_MFMA_F32_32X32X8_F16 - 0x380] = { 32, 8, 1, MX_F16, MX_F16, false },
    [V_MFMA_F32_16X16X16_F16 - 0x380] = { 16, 16, 1, MX_F16, MX_F16, false },
    [V_MFMA_I32_32X32X4_2B_I8 - 0x380] = { 32, 4, 2, MX_I8, MX_I8, false },
    [V_MFMA_I32_16X16X4_4B_I8 - 0x380] = { 16, 4, 4, MX_I8, MX_I8, false },
    [V_MFMA_I32_4X4X4_16B_I8 - 0x380] = { 4, 4, 16, MX_I8, MX_I8, false },
    [V_MFMA_I32_32X32X16_I8 - 0x380] = { 32, 16, 1, MX_I8, MX_I8, false },
    [V_MFMA_I32_16X16X32_I8 - 0x380] = { 16, 32, 1, MX_I8, MX_I8, false },
    [V_MFMA_F32_32X32X4_2B_BF16 - 0x380] = { 32, 4, 2, MX_BF16, MX_BF16, false },
    [V_MFMA_F32_16X16X4_4B_BF16 - 0x380] = { 16, 4, 4, MX_BF16, MX_BF16, false },
    [V_MFMA_F32_4X4X4_16B_BF16 - 0x380] = { 4, 4, 16, MX_BF16, MX_BF16, false },
    [V_MFMA_F32_32X32X8_BF16 - 0x380] = { 32, 8, 1, MX_BF16, MX_BF16, false },
    [V_MFMA_F32_16X16X16_BF16 - 0x380] = { 16, 16, 1, MX_BF16, MX_BF16, false },
    [V_SMFMAC_F32_16X16X32_F16 - 0x380] = { 16, 32, 1, MX_F16, MX_F16, true },
    [V_SMFMAC_F32_32X32X16_F16 - 0x380] = { 32, 16, 1, MX_F16, MX_F16, true },
    [V_SMFMAC_F32_16X16X32_BF16 - 0x380] = { 16, 32, 1, MX_BF16, MX_BF16, true },
    [V_SMFMAC_F32_32X32X16_BF16 - 0x380] = { 32, 16, 1, MX_BF16, MX_BF16, true },
    [V_SMFMAC_I32_16X16X64_I8 - 0x380] = { 16, 64, 1, MX_I8, MX_I8, true },
    [V_SMFMAC_I32_32X32X32_I8 - 0x380] = { 32, 32, 1, MX_I8, MX_I8, true },
    [V_MFMA_F64_16X16X4_F64 - 0x380] = { 16, 4, 1, MX_F64, MX_F64, false },
    [V_MFMA_F64_4X4X4_4B_F64 - 0x380] = { 4, 4, 4, MX_F64, MX_F64, false },
    [V_MFMA_F32_16X16X32_BF8_BF8 - 0x380] = { 16, 32, 1, MX_BF8, MX_BF8, false },
    [V_MFMA_F32_16X16X32_BF8_FP8 - 0x380] = { 16, 32, 1, MX_BF8, MX_FP8, false },
    [V_MFMA_F32_16X16X32_FP8_BF8 - 0x380] = { 16, 32, 1, MX_FP8, MX_BF8, false },
    [V_MFMA_F32_16X16X32_FP8_FP8 - 0x380] = { 16, 32, 1, MX_FP8, MX_FP8, false },
    [V_MFMA_F32_32X32X16_BF8_BF8 - 0x380] = { 32, 16, 1, MX_BF8, MX_BF8, false },
    [V_MFMA_F32_32X32X16_BF8_FP8 - 0x380] = { 32, 16, 1, MX_BF8, MX_FP8, false },
    [V_MFMA_F32_32X32X16_FP8_BF8 - 0x380] = { 32, 16, 1, MX_FP8, MX_BF8, false },
    [V_MFMA_F32_32X32X16_FP8_FP8 - 0x380] = { 32, 16, 1, MX_FP8, MX_FP8, false },
    [V_SMFMAC_F32_16X16X64_BF8_BF8 - 0x380] = { 16, 64, 1, MX_BF8, MX_BF8, true },
    [V_SMFMAC_F32_16X16X64_BF8_FP8 - 0x380] = { 16, 64, 1, MX_BF8, MX_FP8, true },
    [V_SMFMAC_F32_16X16X64_FP8_BF8 - 0x380] = { 16, 64, 1, MX_FP8, MX_BF8, true },
    [V_SMFMAC_F32_16X16X64_FP8_FP8 - 0x380] = { 16, 64, 1, MX_FP8, MX_FP8, true },
    [V_SMFMAC_F32_32X32X32_BF8_BF8 - 0x380] = { 32, 32, 1, MX_BF8, MX_BF8, true },
    [V_SMFMAC_F32_32X32X32_BF8_FP8 - 0x380] = { 32, 32, 1, MX_BF8, MX_FP8, true },
    [V_SMFMAC_F32_32X32X32_FP8_BF8 - 0x380] = { 32, 32, 1, MX_FP8, MX_BF8, true },
    [V_SMFMAC_F32_32X32X32_FP8_FP8 - 0x380] = { 32, 32, 1, MX_FP8, MX_FP8, true },
};

static unsigned matrix_lane_b(unsigned lane, unsigned blgp)
{
    switch (blgp) {
    case 0: return lane;
    case 1: case 2: return (lane & 31) + (blgp - 1) * 32;
    case 3: return (lane + 16) & 63;
    default: return (lane & 15) + (blgp - 4) * 16;
    }
}

/* Expand each input once, before any destination register is changed.
 * I8 elements are sign-extended, all other narrow elements become F32. */
static uint64_t matrix_input(const Wave *w, unsigned reg, unsigned lane, unsigned item,
                             MatrixFormat fmt, float_status *fp)
{
    if (fmt == MX_F64) {
        return v64(w, reg, lane);
    }
    unsigned per_word = fmt >= MX_I8 ? 4 : fmt <= MX_BF16 ? 2 : 1;
    uint32_t value = w->v[reg + item / per_word][lane];
    value >>= (item % per_word) * (32 / per_word);
    switch (fmt) {
    case MX_I8: return (int8_t)value;
    case MX_FP8: case MX_BF8: return fnuz_decode(value, fmt == MX_BF8);
    case MX_F16: return float16_to_float32(value, true, fp);
    case MX_BF16: return value << 16;
    case MX_XF32:
        if ((value & 0x7f800000) == 0x7f800000) {
            return value;
        }
        return (value + 0xfff + ((value >> 13) & 1)) & ~8191u;
    default:
        if (get_flush_inputs_to_zero(&w->fp32) && !(value & 0x7f800000)) {
            value &= 0x80000000;
        }
        return value;
    }
}

static bool matrix(Wave *w, unsigned op, uint32_t lo, uint32_t hi)
{
    MatrixOp desc = matrix_ops[op - 0x380];
    unsigned n = desc.size, blocks = desc.blocks;
    unsigned a = hi & 511, b = extract32(hi, 9, 9), c = extract32(hi, 18, 9);
    unsigned dst = lo & 255;
    unsigned cbsz = extract32(lo, 8, 3), abid = extract32(lo, 11, 4), blgp = hi >> 29;
    bool wide = desc.a == MX_F64;
    unsigned h = wide ? 1 : 4;

    if (!n || a < VGPR || b < VGPR) {
        return false;
    }
    unsigned words = n * n * blocks / LANES * (wide ? 2 : 1);
    unsigned per_lane = desc.depth * n * blocks / LANES;
    unsigned bits = wide ? 64 : desc.a >= MX_I8 ? 8 : desc.a <= MX_BF16 ? 16 : 32;
    unsigned input_regs = per_lane * bits / 32;
    if (dst + words > 256 || (a & 255) + (input_regs >> desc.sparse) > 256 ||
        (b & 255) + input_regs > 256 ||
        (!desc.sparse && c >= VGPR && (c & 255) + words > 256)) {
        return false;
    }
    if (desc.sparse) {
        if (c < VGPR || cbsz > 3 || abid * per_lane >= 32) {
            return false;
        }
    } else if (!wide && ((1u << cbsz) > blocks || abid >= (1u << cbsz))) {
        return false;
    }

    a = (a - VGPR) + ((hi >> 27 & 1) * 256);
    b = (b - VGPR) + ((hi >> 28 & 1) * 256);
    if (lo & 0x8000) {
        dst += 256;
        if (c >= VGPR && !desc.sparse) {
            c += 256;
        }
    }

    float_status fp = w->fp32;
    set_float_rounding_mode(float_round_nearest_even, &fp);
    set_flush_to_zero(false, &fp);
    set_flush_inputs_to_zero(false, &fp);
    uint64_t left[LANES][8], right[LANES][16];
    unsigned index[LANES][8];
    unsigned count = per_lane >> desc.sparse;
    for (unsigned l = 0; l < LANES; l++) {
        unsigned la = l, lb = l;
        if (!wide) {
            lb = matrix_lane_b(l, blgp);
            if (!desc.sparse) {
                unsigned size = LANES >> cbsz;
                la = l % size + abid * size;
            }
        }
        for (unsigned i = 0; i < per_lane; i++) {
            if (i < count) {
                left[l][i] = matrix_input(w, a, la, i, desc.a, &fp);
                index[l][i] = i;
                if (desc.sparse) {
                    unsigned shift = abid * per_lane + i * 2;
                    unsigned sel = (w->v[c - VGPR][la] >> shift) & 3;
                    index[l][i] = (i >> 1) * 4 + sel;
                }
            }
            right[l][i] = matrix_input(w, b, lb, i, desc.b, &fp);
        }
    }
    /* D[b,i,j] and C[b,i,j] have identical packing. Use an independent
     * output array so a register overlap cannot affect a later dot product. */
    uint32_t result[32][LANES];
    unsigned bi = DIV_ROUND_UP(LANES, n * n / h);
    unsigned mi = LANES / (bi * n);
    unsigned groups = n / (h * mi);
    for (unsigned block = 0; block < blocks; block++) {
        for (unsigned i = 0; i < n; i++) {
            unsigned item = i % h + h * (i / (h * mi) + groups * (block / bi));
            unsigned reg = item * (wide ? 2 : 1);
            for (unsigned j = 0; j < n; j++) {
                unsigned lane = j + n * ((i / h) % mi + mi * (block % bi));
                unsigned src = desc.sparse ? dst + VGPR : c;
                uint64_t acc = source(w, src < VGPR ? src : src + reg, lane, wide ? 64 : 32, 0);
                if (wide && (blgp & 4)) {
                    acc ^= UINT64_C(1) << 63;
                }
                for (unsigned row = block * n; row < LANES; row += n * blocks) {
                    for (unsigned k = 0; k < count; k++) {
                        uint64_t x = left[row + i][k];
                        uint64_t y = right[row + j][index[row + i][k]];
                        if (wide) {
                            int flags = ((blgp ^ (blgp >> 1)) & 1) ? float_muladd_negate_product : 0;
                            acc = float64_muladd(x, y, acc, flags, &fp);
                        } else if (desc.a == MX_I8) {
                            acc += x * y;
                        } else {
                            acc = float32_muladd(x, y, acc, 0, &fp);
                        }
                    }
                }
                result[reg][lane] = acc;
                if (wide) {
                    result[reg + 1][lane] = acc >> 32;
                }
            }
        }
    }
    memcpy(&w->v[dst], result, words * sizeof(result[0]));
    return true;
}
