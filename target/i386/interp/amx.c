/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "exec/interp-memory.h"
#include "sse2.h"

enum {
    TILECFG_PALETTE = 0,
    TILECFG_START_ROW = 1,
    TILECFG_COLUMNS = 16,
    TILECFG_ROWS = 48,
    PALETTE_TMUL = 1,
    PALETTE_ACE = 2,
};

static unsigned tile_columns(const uint8_t* config, unsigned tile) {
    if (config[TILECFG_PALETTE] == PALETTE_ACE) {
        return X86_AMX_ROW_BYTES;
    }
    return lduw_le_p(config + TILECFG_COLUMNS + 2 * tile);
}

static unsigned tile_rows(const uint8_t* config, unsigned tile) {
    return config[TILECFG_PALETTE] == PALETTE_ACE ? X86_AMX_ROWS : config[TILECFG_ROWS + tile];
}

bool x86_amx_load_config(CPUArchState* a, const uint8_t config[X86_AMX_CFG_BYTES], bool check_xcr0) {
    static const uint8_t zero[X86_AMX_CFG_BYTES];
    unsigned palette = config[TILECFG_PALETTE];
    if (palette == 0) {
        memset(a->tilecfg, 0, sizeof(a->tilecfg));
        return true;
    }
    if (palette == PALETTE_ACE) {
        if (!x86_has(a, X86_FEAT_ACE) ||
            (check_xcr0 && (a->xcr0 & X86_XSTATE_ACE) != X86_XSTATE_ACE) ||
            memcmp(config + 1, zero, X86_AMX_CFG_BYTES - 1)) {
            return false;
        }
        memcpy(a->tilecfg, config, sizeof(a->tilecfg));
        return true;
    }
    if (palette != PALETTE_TMUL || memcmp(config + 2, zero, 14) ||
        memcmp(config + 32, zero, 16) || memcmp(config + 56, zero, 8)) {
        return false;
    }
    for (unsigned tile = 0; tile < X86_AMX_TILES; tile++) {
        unsigned rows = config[TILECFG_ROWS + tile];
        unsigned columns = tile_columns(config, tile);
        if (rows > X86_AMX_ROWS || columns > X86_AMX_ROW_BYTES || !rows != !columns) {
            return false;
        }
    }
    memcpy(a->tilecfg, config, sizeof(a->tilecfg));
    return true;
}

static void clear_tile_data(CPUArchState* a) {
    memset(a->tile, 0, sizeof(a->tile));
    a->tile_in_use = 0;
    if (a->xcr0 & X86_XSTATE_SCALEDATA) {
        memset(a->scaledata, X86_ACE_SCALE_INIT, sizeof(a->scaledata));
    }
}

void x86_amx_reset(CPUArchState* a) {
    memset(a->tilecfg, 0, sizeof(a->tilecfg));
    clear_tile_data(a);
}

static void tile_control(DisasContext* ctx, unsigned modrm, unsigned prefix) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (modrm >= 0xc0) {
        unsigned dst = ((modrm >> 3) & 7) | ((ctx->rex & 4) << 1);
        if (prefix == X86_PREFIX_NONE && modrm == 0xc0) {
            x86_amx_reset(a);
        } else if (prefix == X86_PREFIX_F2 && (modrm & 7) == 0 &&
                   dst < X86_AMX_TILES && tile_rows(a->tilecfg, dst)) {
            x86_check_xfd(cpu, X86_XSTATE_TILEDATA);
            memset(x86_tile_dest(a, dst), 0, X86_AMX_ROWS * X86_AMX_ROW_BYTES);
            a->tile_in_use &= ~(1U << dst);
            a->tilecfg[TILECFG_START_ROW] = 0;
        } else {
            x86_undefined_instruction(cpu);
        }
        return;
    }
    if ((modrm & 0x38) || (prefix != X86_PREFIX_NONE && prefix != X86_PREFIX_66)) {
        x86_undefined_instruction(cpu);
    }
    Operand rm = x86_decode_modrm_byte(ctx, modrm);
    uint64_t addr = x86_canonical_operand_address(ctx, rm, sizeof(a->tilecfg));
    if (prefix == X86_PREFIX_66) {
        interp_store_bytes(cpu, addr, a->tilecfg, sizeof(a->tilecfg));
    } else {
        uint8_t config[X86_AMX_CFG_BYTES];
        interp_load_bytes(cpu, addr, config, sizeof(config), MMU_DATA_LOAD);
        if (!x86_amx_load_config(a, config, true)) {
            x86_fault(cpu, 13, 0);
        }
        clear_tile_data(a);
    }
}

static void tile_memory(DisasContext* ctx, unsigned modrm, unsigned prefix, bool movrs) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    unsigned tile = reg_field(ctx, (Operand){.group = (modrm >> 3) & 7});
    if (a->tilecfg[TILECFG_PALETTE] != PALETTE_TMUL ||
        tile >= X86_AMX_TILES || prefix == X86_PREFIX_NONE ||
        (movrs && (!x86_has(a, X86_FEAT_AMX_MOVRS) || prefix == X86_PREFIX_F3))) {
        x86_undefined_instruction(cpu);
    }
    uint64_t stride;
    Operand rm = x86_decode_tile_sib(ctx, modrm, &stride);
    unsigned rows = a->tilecfg[TILECFG_ROWS + tile];
    unsigned columns = tile_columns(a->tilecfg, tile);
    unsigned start = a->tilecfg[TILECFG_START_ROW];
    if (start >= rows || (columns & 3)) {
        x86_undefined_instruction(cpu);
    }
    x86_check_xfd(cpu, X86_XSTATE_TILEDATA);
    bool store = prefix == X86_PREFIX_F3;
    if (!store) {
        for (unsigned i = 0; i < start; i++) {
            memset(x86_tile_dest(a, tile)[i] + columns, 0, X86_AMX_ROW_BYTES - columns);
        }
        uint8_t* data = (uint8_t*)x86_tile_dest(a, tile);
        memset(data + start * X86_AMX_ROW_BYTES, 0, (X86_AMX_ROWS - start) * X86_AMX_ROW_BYTES);
        a->tile_in_use |= 1U << tile;
    }
    rm.offset += start * stride;
    for (unsigned i = start; i < rows; i++, rm.offset += stride) {
        uint64_t addr = x86_canonical_operand_address(ctx, rm, columns);
        if (store) {
            interp_store_bytes(cpu, addr, x86_tile(a, tile)[i], columns);
        } else {
            interp_load_bytes(cpu, addr, x86_tile_dest(a, tile)[i], columns, MMU_DATA_LOAD);
        }
        /* A fault in the next row leaves the completed rows available to restart. */
        a->tilecfg[TILECFG_START_ROW] = i + 1;
    }
    a->tilecfg[TILECFG_START_ROW] = 0;
}

static uint32_t tile_dot_int8(const uint8_t* left, const X86TileRow* right, unsigned column,
                              unsigned k, uint32_t acc, unsigned prefix) {
    for (unsigned i = 0; i < k; i++) {
        acc = x86_simd_int_dot(acc, ldl_le_p(left + 4 * i),
                               ldl_le_p(right[i] + column), 0x5e, prefix, 1);
    }
    return acc;
}

static uint32_t tile_dot_fp16(const uint8_t* left, const X86TileRow* right, unsigned column,
                              unsigned k, uint32_t acc, X86Feature feature, unsigned prefix,
                              float_status* status, float_status* half_status) {
    float32 lo = 0, hi = 0;
    bool bf16 = feature == X86_FEAT_AMX_BF16;
    bool complex_product = feature == X86_FEAT_AMX_COMPLEX;
    for (unsigned i = 0; i < k; i++) {
        uint32_t lhs = ldl_le_p(left + 4 * i), rhs = ldl_le_p(right[i] + column);
        if (complex_product) {
            if (prefix == X86_PREFIX_66) {
                /* Imaginary part: imag(left)*real(right), real(left)*imag(right). */
                lhs = (lhs << 16) | (lhs >> 16);
            } else {
                /* Real part subtracts imag(left)*imag(right). */
                lhs ^= UINT32_C(0x80000000);
            }
        }
        float32 a0 = bf16 ? lhs << 16 : float16_to_float32(lhs, true, half_status);
        float32 a1 = bf16 ? lhs & 0xffff0000U : float16_to_float32(lhs >> 16, true, half_status);
        float32 b0 = bf16 ? rhs << 16 : float16_to_float32(rhs, true, half_status);
        float32 b1 = bf16 ? rhs & 0xffff0000U : float16_to_float32(rhs >> 16, true, half_status);
        lo = float32_muladd(a0, b0, lo, 0, status);
        hi = float32_muladd(a1, b1, hi, 0, status);
    }
    /* Accumulate each lane across K before reducing the pair and adding C. */
    return float32_add(acc, float32_add(lo, hi, status), status);
}

typedef struct TileFp8 {
    int64_t fixed;
    bool nan, inf, negative;
} TileFp8;

typedef struct TileFp8Sum {
    __int128 fixed;
    unsigned infinities;
} TileFp8Sum;

static TileFp8 tile_fp8_fixed(uint8_t bits, bool bf8) {
    if (bf8 && (bits & 0x7c) == 0x7c) {
        return (TileFp8){.nan = (bits & 3) != 0, .inf = !(bits & 3), .negative = bits >> 7};
    }
    if ((bits & 0x7f) == 0x7f) {
        return (TileFp8){.nan = true};
    }
    unsigned fraction_bits = bf8 ? 2 : 3;
    unsigned exponent = (bits & 0x7f) >> fraction_bits;
    unsigned hidden = 1U << fraction_bits;
    int64_t fixed = bits & (hidden - 1);
    if (exponent) {
        fixed = (fixed | hidden) << (exponent - 1);
    }
    return (TileFp8){.fixed = bits & 0x80 ? -fixed : fixed};
}

static float32 tile_fp8_sum(__int128 sum, int scale, float_status* status) {
    __uint128_t magnitude = sum < 0 ? -sum : sum;
    if (magnitude > UINT64_MAX) {
        /* At most 64 products, each smaller than 2^64. Preserve a sticky bit
         * below the FP32 rounding position when fitting the sum into 64 bits. */
        magnitude = (magnitude >> 8) | ((magnitude & 0xff) != 0);
        scale += 8;
    }
    float32 value = uint64_to_float32_scalbn(magnitude, scale, status);
    return sum < 0 ? float32_chs(value) : value;
}

static bool tile_fp8_add_quad(TileFp8Sum* sum, uint32_t left, uint32_t right,
                              bool left_bf8, bool right_bf8) {
    for (unsigned lane = 0; lane < 4; lane++, left >>= 8, right >>= 8) {
        TileFp8 lhs = tile_fp8_fixed(left, left_bf8);
        TileFp8 rhs = tile_fp8_fixed(right, right_bf8);
        if (lhs.nan || rhs.nan ||
            (lhs.inf && !rhs.inf && !rhs.fixed) ||
            (rhs.inf && !lhs.inf && !lhs.fixed)) {
            return false;
        }
        if (lhs.inf || rhs.inf) {
            bool negative = (lhs.negative || lhs.fixed < 0) ^ (rhs.negative || rhs.fixed < 0);
            sum->infinities |= 1U << negative;
        } else {
            sum->fixed += (__int128)lhs.fixed * rhs.fixed;
        }
    }
    return sum->infinities != 3;
}

static uint32_t tile_dot_fp8(const uint8_t* left, const X86TileRow* right, unsigned column,
                             unsigned k, uint32_t acc, unsigned prefix, float_status* status) {
    bool left_bf8 = prefix == X86_PREFIX_NONE || prefix == X86_PREFIX_F2;
    bool right_bf8 = prefix == X86_PREFIX_NONE || prefix == X86_PREFIX_F3;
    int scale = -(left_bf8 ? 16 : 9) - (right_bf8 ? 16 : 9);
    TileFp8Sum sum = {0};
    if (float32_is_any_nan(acc)) {
        return float32_default_nan(status);
    }
    for (unsigned i = 0; i < k; i++) {
        if (!tile_fp8_add_quad(&sum, ldl_le_p(left + 4 * i), ldl_le_p(right[i] + column),
                               left_bf8, right_bf8)) {
            return float32_default_nan(status);
        }
    }
    float32 product = sum.infinities == 1 ? 0x7f800000 : sum.infinities == 2 ? 0xff800000
                                                                             : tile_fp8_sum(sum.fixed, scale, status);
    return float32_add(acc, product, status);
}

static X86Feature tile_dot_feature(const X86Vex* vex) {
    switch (vex->opcode) {
    case 0x5c:
        if (vex->prefix == X86_PREFIX_F3) {
            return X86_FEAT_AMX_BF16;
        }
        return vex->prefix == X86_PREFIX_F2 ? X86_FEAT_AMX_FP16 : 0;
    case 0x5e:
        return X86_FEAT_AMX_INT8;
    case 0x6c:
        return vex->prefix <= X86_PREFIX_66 ? X86_FEAT_AMX_COMPLEX : 0;
    case 0xfd:
        return X86_FEAT_AMX_FP8;
    default:
        return 0;
    }
}

static void tile_dot(DisasContext* ctx, unsigned modrm, const X86Vex* vex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned dst = ((modrm >> 3) & 7) | ((ctx->rex & 4) << 1);
    unsigned left = (modrm & 7) | x86_rex_base(ctx->rex), right = vex->vvvv;
    X86Feature feature = tile_dot_feature(vex);
    if (a->tilecfg[TILECFG_PALETTE] != PALETTE_TMUL ||
        !feature || !x86_has(a, feature) || modrm < 0xc0 ||
        dst >= X86_AMX_TILES || left >= X86_AMX_TILES || right >= X86_AMX_TILES ||
        dst == left || dst == right || left == right) {
        x86_undefined_instruction(ctx->cpu);
    }
    unsigned m = a->tilecfg[TILECFG_ROWS + dst];
    unsigned nbytes = tile_columns(a->tilecfg, dst);
    unsigned kbytes = tile_columns(a->tilecfg, left);
    unsigned k = a->tilecfg[TILECFG_ROWS + right];
    if (!m || !nbytes || !k || !kbytes || ((nbytes | kbytes) & 3) ||
        m != a->tilecfg[TILECFG_ROWS + left] || nbytes != tile_columns(a->tilecfg, right) ||
        kbytes != 4 * k) {
        x86_undefined_instruction(ctx->cpu);
    }
    x86_check_xfd(ctx->cpu, X86_XSTATE_TILEDATA);
    float_status status, half_status;
    if (feature == X86_FEAT_AMX_FP8) {
        status = x86_sse_status(0x9f80); /* FP32 RNE and FTZ, preserving input subnormals. */
    } else if (feature != X86_FEAT_AMX_INT8) {
        status = x86_sse_status(0x9fc0);       /* FP32 RNE, DAZ, FTZ; discard exception flags. */
        half_status = x86_fp16_status(0x1f80); /* Widen FP16 denormals normally. */
    }
    const X86TileRow* lhs = x86_tile(a, left);
    const X86TileRow* rhs = x86_tile(a, right);
    X86TileRow* result = x86_tile_dest(a, dst);
    for (unsigned row = 0; row < m; row++) {
        uint8_t* out = result[row];
        for (unsigned j = 0; j < nbytes; j += 4) {
            uint32_t acc = ldl_le_p(out + j);
            if (feature == X86_FEAT_AMX_INT8) {
                acc = tile_dot_int8(lhs[row], rhs, j, k, acc, vex->prefix);
            } else if (feature == X86_FEAT_AMX_FP8) {
                acc = tile_dot_fp8(lhs[row], rhs, j, k, acc, vex->prefix, &status);
            } else {
                acc = tile_dot_fp16(lhs[row], rhs, j, k, acc,
                                    feature, vex->prefix, &status, &half_status);
            }
            stl_le_p(out + j, acc);
        }
        memset(out + nbytes, 0, X86_AMX_ROW_BYTES - nbytes);
    }
    if (m < X86_AMX_ROWS) {
        uint8_t* data = (uint8_t*)result;
        memset(data + m * X86_AMX_ROW_BYTES, 0, (X86_AMX_ROWS - m) * X86_AMX_ROW_BYTES);
    }
    a->tile_in_use |= 1U << dst;
    a->tilecfg[TILECFG_START_ROW] = 0;
}

void x86_ace_check(CPUState* cpu, bool vector) {
    const CPUArchState* a = cpu_env(cpu);
    unsigned required = X86_XSTATE_ACE | (vector ? X86_XSTATE_ZMM | X86_XSTATE_AVX : 0);
    if (!x86_has(a, X86_FEAT_ACE) || a->tilecfg[TILECFG_PALETTE] != PALETTE_ACE ||
        !a->long_mode || !(a->cr[4] & X86_CR4_OSXSAVE) || (a->xcr0 & required) != required) {
        x86_undefined_instruction(cpu);
    }
    if (vector && (a->cr[0] & 8)) {
        x86_fault(cpu, 7, 0);
    }
    x86_check_xfd(cpu, X86_XSTATE_TILEDATA);
}

static float32 ace_scaled_float32(__int128 sum, int scale) {
    if (!sum) {
        return 0;
    }
    uint32_t sign = sum < 0 ? 0x80000000 : 0;
    __uint128_t magnitude = sum < 0 ? -sum : sum;
    uint64_t high = magnitude >> 64;
    unsigned leading_zeros = high ? clz64(high) : 64 + clz64((uint64_t)magnitude);
    __uint128_t normalized = magnitude << leading_zeros;
    const __uint128_t guard = (__uint128_t)1 << 103;
    uint32_t significand = normalized >> 104;
    significand += (normalized & guard) && ((significand & 1) || (normalized & (guard - 1)));
    /* ACE rounds the normalized significand before applying FTZ. */
    int exponent = 127 + (127 - (int)leading_zeros) + scale + (significand >> 24);
    if (exponent <= 0) {
        return sign;
    }
    if (exponent >= 255) {
        return sign | 0x7f800000;
    }
    return sign | ((uint32_t)exponent << 23) | (significand & 0x7fffff);
}

static float32 ace_scaled_product(uint32_t left, uint32_t right, unsigned left_scale,
                                  unsigned right_scale, bool mx_int8, unsigned prefix,
                                  float_status* status) {
    int scale = (int)left_scale + (int)right_scale - 254;
    if (left_scale == 0xff || right_scale == 0xff) {
        return 0x7fc00000; /* E8M0 NaN uses a positive quiet NaN. */
    }
    if (mx_int8) {
        int32_t sum = x86_simd_int_dot(0, left, right, 0x5e, X86_PREFIX_F2, 1);
        return ace_scaled_float32(sum, scale - 12);
    }
    bool left_bf8 = prefix == X86_PREFIX_NONE || prefix == X86_PREFIX_F2;
    bool right_bf8 = prefix == X86_PREFIX_NONE || prefix == X86_PREFIX_F3;
    TileFp8Sum sum = {0};
    if (!tile_fp8_add_quad(&sum, left, right, left_bf8, right_bf8)) {
        return float32_default_nan(status);
    }
    if (sum.infinities) {
        return sum.infinities == 1 ? 0x7f800000 : 0xff800000;
    }
    return ace_scaled_float32(sum.fixed, scale - (left_bf8 ? 16 : 9) - (right_bf8 ? 16 : 9));
}

bool x86_execute_ace_outer_product(DisasContext* ctx, const X86Evex* evex) {
    unsigned map = evex->p0 & 15;
    unsigned prefix = evex->p1 & 3;
    unsigned op = evex->opcode;
    bool bf16 = map == 2 && op == 0x5c && prefix == X86_PREFIX_F3;
    bool int8 = map == 2 && op == 0x5e;
    bool mx_int8 = map == 3 && op == 0x8f && prefix == X86_PREFIX_F2;
    bool scaled = (map == 3 && op == 0x8d) || mx_int8;
    if (!bf16 && !int8 && !scaled) {
        return false;
    }

    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    unsigned modrm = x86_fetch(ctx, 1);
    unsigned dst = (modrm >> 3) & 7;
    if (modrm < 0xc0 || (evex->p0 & 0x90) != 0x90 ||
        (evex->p1 & 0x84) != 4 || (evex->p2 & ~8U) != 0x40) {
        x86_undefined_instruction(cpu);
    }
    ctx->rex = x86_evex_rex(evex->p0, modrm);
    Operand rm = x86_decode_modrm_byte(ctx, modrm);
    unsigned src = ((~evex->p1 >> 3) & 15) | ((~evex->p2 & 8) << 1);
    unsigned immediate = scaled ? x86_fetch(ctx, 1) : 0;
    x86_ace_check(cpu, true);

    /* MXCSR is ignored. BF16 operands and FP32 accumulators use DAZ. */
    float_status product = x86_sse_status(0x1fc0);
    float_status sum = x86_sse_status(0x9f80);
    float_status accumulate = x86_sse_status(0x9fc0);
    set_default_nan_mode(true, &product);
    set_default_nan_mode(true, &sum);
    set_default_nan_mode(true, &accumulate);
    for (unsigned row = 0; row < X86_AMX_ROWS; row++) {
        uint32_t left = x86_vec(a, rm.reg)->l[row];
        uint8_t* out = x86_tile_dest(a, dst)[row];
        for (unsigned col = 0; col < X86_AMX_ROW_BYTES / 4; col++) {
            uint32_t right = x86_vec(a, src)->l[col];
            uint32_t acc = ldl_le_p(out + 4 * col);
            if (bf16) {
                float32 lo = float32_mul(left << 16, right << 16, &product);
                float32 hi = float32_mul(left & 0xffff0000, right & 0xffff0000, &product);
                acc = float32_add(acc, float32_add(lo, hi, &sum), &accumulate);
            } else if (scaled) {
                unsigned left_scale = a->scaledata[1].b[4 * row + (immediate & 3)];
                unsigned right_scale = a->scaledata[0].b[4 * col + ((immediate >> 3) & 3)];
                float32 sop = ace_scaled_product(left, right, left_scale, right_scale,
                                                 mx_int8, prefix, &accumulate);
                /* Preserve the specified E8M0 NaN sign through accumulation. */
                acc = float32_is_any_nan(sop) ? sop : float32_add(acc, sop, &accumulate);
            } else {
                acc = x86_simd_int_dot(acc, left, right, 0x5e, prefix, 1);
            }
            stl_le_p(out + 4 * col, acc);
        }
    }
    a->tile_in_use |= 1U << dst;
    return true;
}

bool x86_execute_amx(DisasContext* ctx, const X86Vex* vex, bool evex_memory) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned op = vex->opcode;
    bool control = op >= 0x49 && op <= 0x4b;
    bool amx = vex->map == 2 ? control || op == 0x5c || op == 0x5e || op == 0x6c : vex->map == 5 && op == 0xfd;
    if (!amx || !x86_has(a, X86_FEAT_AMX_TILE)) {
        return false;
    }
    if (!evex_memory && op == 0x49 && vex->wide && vex->prefix == X86_PREFIX_F2) {
        if (vex->vector256 || vex->vvvv || x86_fetch(ctx, 1) != 0xc0) {
            x86_undefined_instruction(ctx->cpu);
        }
        x86_ace_check(ctx->cpu, false);
        memset(a->scaledata, X86_ACE_SCALE_INIT, sizeof(a->scaledata));
        return true;
    }
    if (!a->long_mode || !(a->cr[4] & X86_CR4_OSXSAVE) ||
        (a->xcr0 & X86_XSTATE_AMX) != X86_XSTATE_AMX ||
        vex->wide || vex->vector256 || (control && vex->vvvv)) {
        x86_undefined_instruction(ctx->cpu);
    }
    unsigned modrm = x86_fetch(ctx, 1);
    if (evex_memory && modrm >= 0xc0) {
        x86_undefined_instruction(ctx->cpu);
    }
    switch (op) {
    case 0x49:
        tile_control(ctx, modrm, vex->prefix);
        break;
    case 0x4a:
    case 0x4b:
        /* Read-sharing and locality hints leave the transferred bytes unchanged. */
        tile_memory(ctx, modrm, vex->prefix, op == 0x4a);
        break;
    default:
        tile_dot(ctx, modrm, vex);
        break;
    }
    return true;
}

typedef enum TileRowOp {
    TILE_ROW_INVALID,
    TILE_ROW_MOVE,
    TILE_ROW_D2PS,
    TILE_ROW_BF16_HIGH,
    TILE_ROW_BF16_LOW,
    TILE_ROW_FP16_HIGH,
    TILE_ROW_FP16_LOW,
    TILE_ROW_WRITE,
    TILE_COLUMN_WRITE,
} TileRowOp;

static TileRowOp tile_row_operation(unsigned map, unsigned opcode, unsigned prefix) {
    static const TileRowOp register_converts[] = {
        [X86_PREFIX_NONE] = TILE_ROW_FP16_HIGH,
        [X86_PREFIX_66] = TILE_ROW_FP16_LOW,
        [X86_PREFIX_F3] = TILE_ROW_BF16_LOW,
        [X86_PREFIX_F2] = TILE_ROW_BF16_HIGH,
    };
    static const TileRowOp immediate_07[] = {
        [X86_PREFIX_NONE] = TILE_ROW_FP16_HIGH,
        [X86_PREFIX_66] = TILE_ROW_MOVE,
        [X86_PREFIX_F3] = TILE_ROW_D2PS,
        [X86_PREFIX_F2] = TILE_ROW_BF16_HIGH,
    };
    switch ((map << 8) | opcode) {
    case 0x24a:
        if (prefix == X86_PREFIX_66) {
            return TILE_ROW_MOVE;
        }
        return prefix == X86_PREFIX_F3 ? TILE_ROW_D2PS : TILE_ROW_INVALID;
    case 0x26d:
        return register_converts[prefix];
    case 0x307:
        return immediate_07[prefix];
    case 0x377:
        if (prefix == X86_PREFIX_F3) {
            return TILE_ROW_BF16_LOW;
        }
        return prefix == X86_PREFIX_F2 ? TILE_ROW_FP16_LOW : TILE_ROW_INVALID;
    default:
        return TILE_ROW_INVALID;
    }
}

static TileRowOp ace_write_operation(unsigned map, unsigned opcode, unsigned prefix) {
    if (prefix != X86_PREFIX_66) {
        return TILE_ROW_INVALID;
    }
    switch ((map << 8) | opcode) {
    case 0x24a:
    case 0x307:
        return TILE_ROW_WRITE;
    case 0x24b:
    case 0x32f:
        return TILE_COLUMN_WRITE;
    default:
        return TILE_ROW_INVALID;
    }
}

static uint32_t tile_row_convert(TileRowOp op, uint32_t value, float_status* status) {
    switch (op) {
    case TILE_ROW_D2PS:
        return int32_to_float32((int32_t)value, status);
    case TILE_ROW_BF16_HIGH:
        return (uint32_t)x86_bf16_from_f32(value) << 16;
    case TILE_ROW_BF16_LOW:
        return x86_bf16_from_f32(value);
    case TILE_ROW_FP16_HIGH:
        return (uint32_t)float32_to_float16(value, true, status) << 16;
    case TILE_ROW_FP16_LOW:
        return float32_to_float16(value, true, status);
    default:
        return value;
    }
}

bool x86_execute_amx_row(DisasContext* ctx, const X86Evex* evex) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    /* VL selects the ZMM forms. APX tile memory forms use VL128 instead. */
    if ((evex->p2 & 0x60) != 0x40) {
        return false;
    }
    unsigned map = evex->p0 & 15;
    unsigned prefix = evex->p1 & 3;
    bool write = evex->p1 & 0x80;
    TileRowOp op = write ? ace_write_operation(map, evex->opcode, prefix) : tile_row_operation(map, evex->opcode, prefix);
    if (op == TILE_ROW_INVALID) {
        return false;
    }
    unsigned selector = ((~evex->p1 >> 3) & 15) | ((~evex->p2 & 8) << 1);
    bool immediate = map == 3;
    bool ace = x86_has(a, X86_FEAT_ACE);
    bool palette2 = a->tilecfg[TILECFG_PALETTE] == PALETTE_ACE;
    if ((evex->p2 & ~8U) != 0x40 || !(evex->p1 & 4) || (immediate && selector) ||
        (selector >= 16 && (!ace || !x86_apx_enabled(a)))) {
        x86_undefined_instruction(cpu);
    }
    unsigned modrm = x86_fetch(ctx, 1);
    if (modrm < 0xc0) {
        x86_undefined_instruction(cpu);
    }
    ctx->rex = x86_evex_rex(evex->p0, modrm);
    Operand rm = x86_decode_modrm_byte(ctx, modrm);
    unsigned reg = reg_field(ctx, rm);
    unsigned tile = write ? reg : rm.reg;
    if (tile >= X86_AMX_TILES) {
        x86_undefined_instruction(cpu);
    }
    unsigned row = (immediate ? x86_fetch(ctx, 1) : x86_gpr(a, selector)) & 15;
    unsigned rows = tile_rows(a->tilecfg, tile);
    unsigned bytes = tile_columns(a->tilecfg, tile);
    if (write || palette2) {
        x86_ace_check(cpu, true);
    } else {
        unsigned required = X86_XSTATE_AMX | X86_XSTATE_ZMM | X86_XSTATE_AVX;
        if (!x86_has_amx_row(a) || !a->long_mode ||
            !(a->cr[4] & X86_CR4_OSXSAVE) || (a->xcr0 & required) != required ||
            a->tilecfg[TILECFG_PALETTE] != PALETTE_TMUL || !rows || (bytes & 3)) {
            x86_undefined_instruction(cpu);
        }
        if (a->cr[0] & 8) {
            x86_fault(cpu, 7, 0);
        }
        x86_check_xfd(cpu, X86_XSTATE_TILEDATA);
    }

    if (write) {
        const X86Vector* src = x86_vec(a, rm.reg);
        if (op == TILE_COLUMN_WRITE) {
            for (unsigned i = 0; i < rows; i++) {
                stl_le_p(x86_tile_dest(a, tile)[i] + 4 * row, src->l[i]);
            }
        } else {
            for (unsigned i = 0; i < bytes / 4; i++) {
                stl_le_p(x86_tile_dest(a, tile)[row] + 4 * i, src->l[i]);
            }
        }
        a->tile_in_use |= 1U << tile;
    } else {
        X86Vector result = {0};
        if (row < rows) {
            /* RNE and FP32 DAZ, with FP16 subnormal results retained. */
            float_status status = x86_sse_status(0x1fc0);
            for (unsigned i = 0; i < bytes; i += 4) {
                result.l[i / 4] = tile_row_convert(op, ldl_le_p(x86_tile(a, tile)[row] + i), &status);
            }
        }
        *x86_vec_dest(a, reg) = result;
    }
    a->tilecfg[TILECFG_START_ROW] = 0;
    return true;
}
