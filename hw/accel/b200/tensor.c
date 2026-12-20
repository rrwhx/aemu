/* Tensor Core operations for one CTA or a CTA pair. Floating products
 * use sequential FP32 FMAs without assuming a hardware reduction tree. */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "dot.h"

/* PTX tables 42-44. Scale factors use one TMEM column per 32 rows.
 * A single CTA can supply up to eight columns of B scales for N=256.
 * IDs select bytes within each word. */
typedef struct MatrixOperand {
    unsigned type, bytes, scales, id, groups, scale_row, first;
    bool transpose, negate, integer, tmem, packed, split_rows;
} MatrixOperand;

typedef struct MatrixCollector {
    unsigned slot, key;
    bool keep, reuse;
} MatrixCollector;

static float32 block_scale(B200* s, unsigned rank, const MatrixOperand* op,
                           unsigned row, unsigned group, float32 v) {
    unsigned sub = op->id + group;
    uint32_t word = b200_cta(s, rank)->tm[row % 32][op->scales + row / 32];
    uint8_t scale = word >> (8 * sub);
    if (op->groups == 4) {
        return float32_mul(v, float8_to_float32(scale, FLOAT8_E4M3, &s->fp), &s->fp);
    }
    /* UE8M0 encodes powers of two, including exponent -127. */
    return scale == 255 ? 0x7fc00000 : float32_scalbn(v, (int)scale - 127, &s->fp);
}

/* Shared matrix descriptors use 16-byte units. Decode once per
 * operand. Both UTCCP and MMA use this address calculation. */
typedef struct MatrixLayout {
    unsigned base, span, width, atom, line_stride, tile_stride;
} MatrixLayout;

static bool matrix_layout(B200* s, MatrixLayout* layout, uint64_t desc, const MatrixOperand* op) {
    static const uint8_t spans[8] = {[1] = 128, [2] = 128, [4] = 64, [6] = 32};
    unsigned lead = extract64(desc, 16, 14) * 16;
    unsigned stride = extract64(desc, 32, 14) * 16;
    unsigned mode = extract64(desc, 61, 3);
    unsigned span = spans[mode];
    bool transpose = op && op->transpose;
    /* PTX 8.7 tables 51-52. MN-major TF32 uses 128-byte swizzling
     * with 32-byte atoms. Its descriptor groups four K lines per tile. */
    if ((mode && !span) || extract64(desc, 46, 3) != 1 ||
        (mode == 1) != (transpose && op->bytes == 4)) {
        return unsupported(s);
    }
    *layout = (MatrixLayout){
        .base = extract64(desc, 0, 14) * 16,
        .span = span,
        .width = span ? span : 16,
        .atom = mode == 1 ? 32 : 16,
        .line_stride = !span && transpose ? lead : stride,
        .tile_stride = !span && transpose ? stride : lead,
    };
    return true;
}

static uint8_t* matrix_address(B200* s, unsigned rank, const MatrixLayout* layout,
                               unsigned line, unsigned col, unsigned bytes) {
    unsigned line_bits = layout->atom == 32 ? 2 : 3;
    unsigned offset = layout->base + extract32(line, 0, line_bits) * layout->width +
                      (line >> line_bits) * layout->line_stride + col % layout->width +
                      col / layout->width * layout->tile_stride;
    if (offset >= s->grid.shared_size) {
        fault(s, AEMU_ACCEL_DEVICE_ERROR, bytes, offset);
        return NULL;
    }
    return b200_shared(s, (rank << 24) | b200_swizzle(offset, layout->span, layout->atom), bytes);
}

/* FP4 and FP6 have no special encodings. Sign occupies the bit just
 * above the exponent and fraction, including for negative zero. */
static const struct {
    unsigned fraction, bias, sign;
} narrow[] = {
    [E2M1] = {1, 1, 8},
    [E2M3] = {3, 1, 32},
    [E3M2] = {2, 3, 32},
};

float32 b200_expand_float(uint8_t value, unsigned type, float_status* fp) {
    if (type <= E5M2) {
        return float8_to_float32(value, type == E5M2 ? FLOAT8_E5M2 : FLOAT8_E4M3, fp);
    }
    unsigned bits = narrow[type].fraction, sign = narrow[type].sign;
    unsigned exp = (value & (sign - 1)) >> bits;
    unsigned sig = (value & ((1u << bits) - 1)) | ((exp != 0) << bits);
    int scale = (int)MAX(exp, 1u) - (int)narrow[type].bias - (int)bits;
    return ((value & sign) ? 0x80000000u : 0) | uint32_to_float32_scalbn(sig, scale, fp);
}

uint8_t b200_quantize_float(float32 value, unsigned type, bool relu, float_status* fp) {
    if (float32_is_any_nan(value)) {
        return type <= E5M2 ? 0x7f : narrow[type].sign - 1;
    }
    if (relu && (value >> 31)) {
        return 0;
    }
    if (type <= E5M2) {
        unsigned fmt = type == E5M2 ? FLOAT8_E5M2 : FLOAT8_E4M3;
        return float32_to_float8(value, fmt, 0, true, fp);
    }
    unsigned bits = narrow[type].fraction, sign = narrow[type].sign;
    unsigned result = (value >> 31) * sign;
    int exp = (int)extract32(value, 23, 8) - 127 + (int)narrow[type].bias;
    if (exp < -(int)bits) {
        return result;
    }
    /* Round once, including the extra discarded bits of a subnormal.
     * The carry from the significand increments the biased exponent. */
    unsigned shift = 23 - bits + MAX(1 - exp, 0);
    unsigned sig = (value & 0x7fffff) | 0x800000;
    unsigned rounded = (sig + (1u << (shift - 1)) - 1 + ((sig >> shift) & 1)) >> shift;
    rounded += MAX(exp - 1, 0) << bits;
    return result | MIN(rounded, sign - 1);
}

static bool valid_format(unsigned type, TensorKind kind) {
    return type < 2 || ((kind == TC_F8 || kind == TC_MXF8) && type >= 3 && type <= 5);
}

static unsigned matrix_line(bool split_rows, unsigned base, unsigned row) {
    return split_rows ? base + (row / 16) * 32 + row % 16 : base + row;
}

/* PTX 8.7 section 9.7.16.9.4.4. A padded shared slot contains
 * sixteen tightly packed values. UTCCP and mixed-format MMA expand
 * them to the same TMEM byte representation. */
static unsigned expand_slot(const uint8_t* p, unsigned index, unsigned bits) {
    unsigned off = index * bits;
    return extract32(lduw_le_p(p + off / 8), off % 8, bits) << (6 - bits);
}

static bool read_operand(B200* s, uint64_t desc, unsigned rank, unsigned rows,
                         unsigned depth, const MatrixOperand* op, float32* out) {
    MatrixLayout layout = {0};
    CTA* cta = b200_cta(s, rank);
    unsigned bytes = op->bytes;
    unsigned bits = op->type == E2M1 ? 4 : op->type == E2M3 || op->type == E3M2 ? 6
                                                                                : 0;
    unsigned base = desc >> 16, column = desc & 0xffff;
    if (!op->tmem && !matrix_layout(s, &layout, desc, op)) {
        return false;
    }
    for (unsigned i = 0; i < rows; i++) {
        for (unsigned k = 0; k < depth; k++) {
            unsigned line = op->transpose ? k : op->first + i;
            unsigned col = op->packed ? k / 2 : (op->transpose ? op->first + i : k) * bytes;
            uint32_t raw;
            if (op->tmem) {
                unsigned row = matrix_line(op->split_rows, base, i);
                raw = cta->tm[row][column + col / 4] >> ((col % 4) * 8);
            } else if (bits) {
                uint8_t* p = matrix_address(s, rank, &layout, line, col & ~15u, 16);
                if (!p) {
                    return false;
                }
                raw = expand_slot(p, col % 16, bits);
            } else {
                uint8_t* p = matrix_address(s, rank, &layout, line, col, bytes);
                if (!p) {
                    return false;
                }
                raw = ldn_le_p(p, bytes);
            }
            float32 v;
            if (op->integer) {
                v = b200_matrix_byte(raw, op->type);
            } else if (bytes == 4) {
                v = b200_matrix_tf32(raw);
            } else if (bytes == 2) {
                v = b200_half(raw, op->type == 1, &s->fp);
            } else if (op->packed) {
                v = b200_expand_float(raw >> (4 * (k & 1)), E2M1, &s->fp);
            } else {
                /* The expanded FP4 TMEM layout occupies bits 5:2. */
                v = b200_expand_float(op->type == E2M1 ? raw >> 2 : raw, op->type, &s->fp);
            }
            *out++ = v;
        }
    }
    return true;
}

/* PTX 8.7, section 9.7.16.9. A collector snapshots one input tile
 * per CTA. Reapply the current instruction's scales, sign and masks
 * without changing the snapshot. A .ws use may select a smaller window. */
static bool load_operand(B200* s, uint64_t desc, unsigned rank, unsigned rows,
                         unsigned depth, const MatrixOperand* op,
                         const MatrixCollector* collector, float32* out) {
    CTA* cta = b200_cta(s, rank);
    /* A last use can still shift the TMEM source after a collector hit. */
    if (op->tmem) {
        unsigned base = desc >> 16;
        if (op->transpose || (base && !(op->split_rows && base == 16)) ||
            !b200_tm_range(cta, desc & 0xffff, 8)) {
            return unsupported(s);
        }
    }
    /* Alignment applies to the byte selector within a TMEM word.
     * CUTLASS advances the B base by two columns on odd N=192 tiles. */
    if (op->groups && ((op->id % op->groups) ||
                       !b200_tm_range(cta, op->scales, DIV_ROUND_UP(op->scale_row + rows, 32)))) {
        return unsupported(s);
    }
    unsigned count = rows * depth;
    if (collector && collector->reuse) {
        unsigned slot = collector->slot;
        if (cta->collector_key[slot] != collector->key ||
            op->first < cta->collector_first[slot] ||
            op->first + rows > cta->collector_end[slot]) {
            return unsupported(s);
        }
        unsigned offset = (op->first - cta->collector_first[slot]) * depth;
        memcpy(out, cta->collector[slot] + offset, count * sizeof(*out));
    } else if (!read_operand(s, desc, rank, rows, depth, op, out)) {
        return false;
    }
    if (collector) {
        unsigned slot = collector->slot;
        if (collector->keep && !collector->reuse) {
            if (count > ARRAY_SIZE(cta->collector[slot])) {
                return unsupported(s);
            }
            memcpy(cta->collector[slot], out, count * sizeof(*out));
            cta->collector_first[slot] = op->first;
            cta->collector_end[slot] = op->first + rows;
        }
        cta->collector_key[slot] = collector->keep ? collector->key : 0;
    }
    if (op->groups) {
        /* B spans twice as many K positions for sparse products. */
        unsigned width = depth / op->groups;
        for (unsigned i = 0; i < rows; i++) {
            for (unsigned k = 0; k < depth; k++) {
                float32* v = out + i * depth + k;
                *v = block_scale(s, rank, op, op->scale_row + i, k / width, *v);
            }
        }
    }
    if (op->negate) {
        for (unsigned i = 0; i < count; i++) {
            out[i] ^= 0x80000000;
        }
    }
    return true;
}

uint32_t b200_unpack_word(const uint8_t* p, unsigned group, unsigned bits) {
    if (!bits) {
        return ldl_le_p(p + group * 4);
    }
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; i++) {
        value |= expand_slot(p, 4 * group + i, bits) << (8 * i);
    }
    return value;
}

/* Each 32-lane partition advances independently and retains its last
 * row. See the a_shift example in CUTLASS 4.8.1 tcgen05_mma. */
static void shift_partition(CTA* cta, unsigned row, unsigned col) {
    for (unsigned i = 1; i < LANES; i++) {
        memcpy(&cta->tm[row + i - 1][col], &cta->tm[row + i][col], 32);
    }
}

/* The functional model completes TMEM copies at issue. Commit reports
 * completion through the same barrier path as an MMA. */
bool b200_tensor_copy(B200* s, Warp* w, bool shift) {
    uint32_t offset = extract64(s->lo, 40, 24) | (extract64(s->hi, 8, 8) << 24);
    uint32_t addr = uniform(w, s->lo >> 24) + offset;
    unsigned row = addr >> 16, col = addr & 0xffff;
    unsigned ctas = s->hi & (1u << 21) ? 2 : 1;
    unsigned first = s->cta->rank & ~(ctas - 1);
    unsigned shape = extract64(s->hi, 19, 2) | (extract64(s->hi, 24, 1) << 5);
    unsigned unpack = extract64(s->hi, 16, 2);
    unsigned bits = unpack == 1 ? 4 : unpack == 2 ? 6
                                                  : 0;
    unsigned width = shift || shape == 0 || shape == 2 ? 8 : 4;
    unsigned rows = shift ? 32 : shape == 2 ? 4
                                            : 128;
    MatrixLayout layout = {0};
    if (first + ctas > s->grid.shape.ctas || row > TM_ROWS - rows ||
        (row % MIN(rows, 32u)) || (!shift && !matrix_layout(s, &layout, upair(w, s->lo >> 32), NULL))) {
        return unsupported(s);
    }
    for (unsigned c = first; c < first + ctas; c++) {
        if (!b200_tm_range(b200_cta(s, c), col, width)) {
            return unsupported(s);
        }
    }
    for (unsigned c = first; c < first + ctas; c++) {
        CTA* cta = b200_cta(s, c);
        if (shift) {
            shift_partition(cta, row, col);
            continue;
        }
        for (unsigned i = 0; i < rows; i++) {
            unsigned src = shape == 34 ? i % 32 : shape == 32 ? i % 64
                                              : shape == 33   ? (i / 64) * 32 + i % 32
                                                              : i;
            for (unsigned j = 0; j < width; j += 4) {
                uint8_t* p = matrix_address(s, c, &layout, src, j * 4, 16);
                if (!p) {
                    return false;
                }
                for (unsigned k = 0; k < 4; k++) {
                    cta->tm[row + i][col + j + k] = b200_unpack_word(p, k, bits);
                }
            }
        }
    }
    return true;
}

/* PTX 8.7 figures 234-237 split FP16 and TF32 metadata between two
 * lanes. Byte operands (figures 238-239) use both words of one lane. */
static uint64_t tensor_indices(const CTA* cta, unsigned line, unsigned col, unsigned bytes) {
    if (bytes > 1) {
        unsigned r = line & ~8u, shift = (line & 8) * 2;
        uint32_t bits = (uint16_t)(cta->tm[r][col] >> shift) |
                        (cta->tm[r + 8][col] >> shift) << 16;
        return bytes == 4 ? b200_tf32_indices(bits) : bits;
    }
    return cta->tm[line][col] | ((uint64_t)cta->tm[line][col + 1] << 32);
}

/* Small expert batches often fill only a few rows of a tile. A zero
 * row contributes exactly +0 to an initially positive zero accumulator
 * under round-to-nearest, provided B contains no infinities or NaNs. */
static bool zero_row(const float32* row, unsigned n) {
    for (unsigned k = 0; k < n; k++) {
        if (!float32_is_zero(row[k])) {
            return false;
        }
    }
    return true;
}

/* PTX 8.7 tables 45-47. Each stripe starts its own periodic run
 * of live and zero columns. Start count consumes bits of that pattern,
 * independently of the shift applied to B's source address. */
static void mask_columns(float32* out, unsigned depth,
                         unsigned parts, unsigned columns, uint64_t mask) {
    unsigned zero = extract64(mask, 40, 8) + 1;
    unsigned live = extract64(mask, 48, 8) + 1;
    for (unsigned i = 0; i < parts; i++) {
        unsigned skip = extract64(mask, i * 8, 8);
        if (mask & (UINT64_C(1) << (32 + i))) {
            skip += live;
        }
        for (unsigned j = 0; j < columns; j++) {
            if ((skip + j) % (zero + live) >= live) {
                memset(out, 0, depth * sizeof(*out));
            }
            out += depth;
        }
    }
}

bool b200_tensor(B200* s, Warp* w, TensorKind kind) {
    uint64_t x = s->lo, y = s->hi;
    unsigned control = extract64(x, 40, 8);
    uint32_t info = uniform(w, control + 1);
    uint32_t dest = uniform(w, (uint8_t)y);
    unsigned row_base = dest >> 16;
    dest &= 0xffff;
    unsigned m = extract32(info, 24, 5) * 16, n = extract32(info, 17, 6) * 8;
    unsigned ta = extract32(info, 7, 3), tb = extract32(info, 10, 3);
    bool integer = kind == TC_I8;
    bool sparse = info & 4;
    unsigned meta = uniform(w, control);
    bool fp4 = kind == TC_NVF4 || kind == TC_MXF4;
    unsigned bytes = kind == TC_F16 ? (ta == 2 && tb == 2 ? 4 : 2) : 1;
    unsigned depth = fp4 ? 64 : 32 / bytes;
    unsigned groups = kind == TC_MXF8 ? 1 : kind == TC_MXF4 ? 2
                                        : kind == TC_NVF4   ? 4
                                                            : 0;
    unsigned guard = extract64(y, 23, 4);
    bool accumulate = ((w->upred >> (guard & 7)) ^ (guard >> 3)) & 1;
    bool shift_a = y & (1u << 10);
    unsigned shift_d = accumulate ? extract64(y, 11, 4) : 0;
    bool paired = y & (1u << 21);
    bool ws = y & (1u << 19);
    unsigned group = paired ? 2 : 1;
    unsigned first = s->cta->rank & ~(group - 1);
    /* PTX layouts C and F use half of each warp's lanes. B, E and G
     * split the columns over two or four groups of consecutive lanes. */
    bool split_rows = !ws && m == 64 * group && (!paired || sparse);
    unsigned parts = ws && m == 32 ? 4 : !split_rows && m == 64 * group ? 2
                                                                        : 1;
    unsigned columns = n / parts;
    /* PTX 8.7 tables 39 and 42 allow FP16 accumulators for FP16
     * operands and for all unscaled .kind::f8f6f4 input pairs. */
    bool half_output = !(info & 0x70) && (kind == TC_F8 || (kind == TC_F16 && !ta && !tb));
    unsigned code = x & 0xfff;
    MatrixOperand left = {
        .type = ta,
        .tmem = code == 0x9ea || code == 0xfea,
        .integer = integer,
        .groups = groups,
        .bytes = bytes,
        .packed = fp4,
        .split_rows = split_rows,
        .transpose = info & (1u << 15),
        .negate = info & (1u << 13),
    };
    MatrixOperand right = {
        .type = tb,
        .integer = integer,
        .groups = groups,
        .bytes = bytes,
        .packed = fp4,
        .transpose = info & (1u << 16),
        .negate = info & (1u << 14),
    };
    unsigned meta_col = (meta & 0xffff) + (info & 1);
    /* PTX 8.7 tables 49 and 51. Sparse MN-major uses byte inputs or
     * matching FP16, BF16 or TF32 pairs. matrix_layout checks TF32's
     * 32-byte swizzle atoms. TMEM selectors keep their original order. */
    bool transposed = left.transpose || right.transpose;
    bool sparse_mn = bytes == 1 ? ta < 2 && tb < 2 : ta == tb;
    if (control >= 254 || !n || n > 256 || first + group > s->grid.shape.ctas ||
        (m != 128 && m != (paired ? 256 : 64) && !(ws && m == 32)) ||
        (shift_a && (m < 128 || split_rows)) ||
        (ws && (paired || (n != 64 && n != 128 && (sparse || n != 256)))) ||
        (row_base && (!split_rows || row_base != 16)) ||
        dest > TM_COLS - columns || (!sparse && (meta || (info & 3))) ||
        (sparse && ((info & (bytes > 1 ? 2 : 3)) || (meta >> 16) != row_base)) ||
        (transposed && (fp4 || (sparse && !sparse_mn))) ||
        (depth != 8 && (!valid_format(ta, kind) || !valid_format(tb, kind)))) {
        return unsupported(s);
    }
    unsigned aux = extract64(x, 48, 8);
    uint32_t disabled[8] = {0};
    uint64_t mask = 0;
    if (groups) {
        bool ue8m0 = info & (1u << 23);
        if (aux >= 254 || (info & 0x87000048) || ue8m0 != (groups != 4) ||
            (fp4 && (ta != 1 || tb != 1))) {
            return unsupported(s);
        }
        /* CUTLASS carries the byte selector in TMEM address bits
         * 31:30 and copies it into the descriptor. Only the descriptor
         * selects the byte within a scale word. */
        left.scales = extract32(uniform(w, aux), 0, 30);
        right.scales = extract32(uniform(w, aux + 1), 0, 30);
        left.id = extract32(info, 29, 2);
        right.id = extract32(info, 4, 2);
    } else {
        unsigned result_type = integer ? 2 : half_output ? 0
                                                         : 1;
        if ((info & 0xe0800000) || extract32(info, 4, 3) != result_type ||
            (integer ? (left.negate || right.negate) : (info & 8))) {
            return unsupported(s);
        }
        if (ws) {
            mask = upair(w, aux);
            right.first = extract64(mask, 56, 6);
            if (aux == 254 || (mask >> 62) || extract64(mask, 36, 3) ||
                right.first > (m == 32 ? 16 : 32)) {
                return unsupported(s);
            }
        } else if (aux != 255) {
            /* Four uniform registers select the 128 TMEM lanes per CTA. */
            if (aux + 4 * group > 255) {
                return unsupported(s);
            }
            memcpy(disabled, w->u + aux, 4 * group * sizeof(*disabled));
        }
    }
    unsigned k_b = sparse ? depth * 2 : depth;
    float32 a[256 * 64], b[256 * 128];
    MatrixCollector collector = {
        .slot = ws ? extract64(y, 15, 2) : COLLECTOR_A,
        .key = kind | ((ws ? tb : ta) << 4) | ((ws ? k_b : depth) << 8) | (paired << 16),
        .keep = y & (1u << (ws ? 17 : 20)),
        .reuse = y & (1u << (ws ? 18 : 22)),
    };
    uint64_t da = left.tmem ? uniform(w, x >> 24) : upair(w, x >> 24);
    uint64_t db = upair(w, x >> 32);
    for (unsigned c = 0; c < group; c++) {
        CTA* cta = b200_cta(s, first + c);
        if (!b200_tm_range(cta, dest, columns) ||
            (sparse && !b200_tm_range(cta, meta_col, bytes > 1 ? 1 : 2))) {
            return unsupported(s);
        }
        /* In the 4x1 datapath each CTA holds a replica of all B
         * scales, even though it supplies only its own half of B. */
        right.scale_row = paired && m == 256 ? c * (n / group) : 0;
        if (!load_operand(s, da, first + c, m / group, depth, &left,
                          ws ? NULL : &collector, a + c * (m / group) * depth) ||
            !load_operand(s, db, first + c, n / group, k_b, &right,
                          ws ? &collector : NULL, b + c * (n / group) * k_b)) {
            return false;
        }
    }
    if (mask & (UINT64_C(1) << 39)) {
        mask_columns(b, k_b, parts, columns, mask);
    }
    bool dense_half = kind == TC_F16 && !sparse && !ta && !tb && !shift_d;
    bool finite = dense_half && b200_finite_tile(b, n * k_b);
    bool checked = dense_half;
    /* Convert each B column once for all rows. Keep collector snapshots
     * in their original format so masking and reuse stay type-independent. */
    union {
        float transposed[16 * 256];
        int16_t integer[64 * 256];
    } rhs;
    if (integer) {
        for (unsigned k = 0; k < n * k_b; k++) {
            rhs.integer[k] = b[k];
        }
    }
    dense_half = finite && !half_output && b200_finite_tile(a, m * depth) &&
                 b200_prepare_half(s, rhs.transposed, b, depth, n);
    for (unsigned i = 0; i < m; i++) {
        int16_t lhs[32];
        if (integer) {
            for (unsigned k = 0; k < depth; k++) {
                lhs[k] = a[i * depth + k];
            }
        }
        bool zero = !integer && zero_row(a + i * depth, depth);
        if (zero && !checked) {
            finite = b200_finite_tile(b, n * k_b);
            checked = true;
        }
        unsigned c = i / (m / group);
        CTA* cta = b200_cta(s, first + c);
        unsigned line = matrix_line(split_rows, row_base, i % (m / group));
        uint64_t indices = sparse ? tensor_indices(cta, line, meta_col, bytes) : 0;
        for (unsigned part = 0; part < parts; ++part) {
            unsigned row = line + (TM_ROWS / parts) * part;
            if (disabled[(c * TM_ROWS + row) / 32] & (1u << (row % 32))) {
                continue;
            }
            uint32_t* cells = &cta->tm[row][dest];
            unsigned start = part * columns;
            if (dense_half && b200_half_row(cells, a + i * depth, rhs.transposed + start,
                                            depth, n, columns, accumulate)) {
                continue;
            }
            for (unsigned j = 0; j < columns; ++j) {
                uint32_t* cell = &cells[j];
                unsigned offset = (start + j) * k_b;
                if (integer) {
                    *cell = b200_integer_dot(lhs, rhs.integer + offset, depth,
                                             accumulate ? *cell : 0, sparse, indices, info & 8);
                    continue;
                }
                /* PTX 8.7, section 9.7.16.9.4.1. Each FP16 accumulator
                 * occupies the low half of a separate 32-bit TMEM word. */
                float32 v = 0;
                if (accumulate) {
                    v = half_output ? b200_half(*cell, false, &s->fp) : *cell;
                    if (shift_d) {
                        v = float32_scalbn(v, -(int)shift_d, &s->fp);
                    }
                }
                if (!zero || !finite || v != float32_zero) {
                    v = b200_dot_product(s, a + i * depth, b + offset, depth, v, sparse, indices);
                }
                *cell = half_output ? float32_to_float16(v, true, &s->fp) : v;
            }
        }
    }
    if (shift_a) {
        for (unsigned c = 0; c < group; c++) {
            for (unsigned row = 0; row < m / group; row += LANES) {
                shift_partition(b200_cta(s, first + c), row, da & 0xffff);
            }
        }
    }
#ifdef CONFIG_STAT
    s->profile.tensor_macs += m * n * depth;
#endif
    return true;
}
