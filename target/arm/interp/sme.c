/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "qemu/osdep.h"
#include "qemu/host-utils.h"
#include "exec/interp-memory.h"
#include "fp.h"

static int sme_twice(DisasContext* ctx, int reg) {
    return reg * 2;
}

static int sme_four_times(DisasContext* ctx, int reg) {
    return reg * 4;
}

static int sme_mop4_zm(DisasContext* ctx, int reg) {
    return 16 + 2 * reg;
}

static int sme_tmop_zk(DisasContext* ctx, int reg) {
    return 20 + (reg & 3) + 2 * (reg & 4);
}

#include "decode-sme.c.inc"

typedef struct {
    bool requires_fa64;
} SMEAccessCheck;

#define DisasContext SMEAccessCheck
#include "decode-sme_fa64.c.inc"
#undef DisasContext

static bool trans_OK(SMEAccessCheck* ctx, arg_OK* p) {
    return true;
}

static bool trans_FAIL(SMEAccessCheck* ctx, arg_FAIL* p) {
    ctx->requires_fa64 = true;
    return true;
}

bool a64_sme_requires_fa64(uint32_t insn) {
    SMEAccessCheck ctx = {0};
    decode_sme_fa64(&ctx, insn);
    return ctx.requires_fa64;
}

enum { SME_ACTIVE = A64_SVCR_SM | A64_SVCR_ZA };

void a64_set_svcr(CPUArchState* a, unsigned value, unsigned mask) {
    unsigned change = (a->svcr ^ value) & mask;
    a->svcr ^= change;
    if (change & A64_SVCR_SM) {
        memset(a->v, 0, sizeof(a->v));
        memset(a->sve_p, 0, sizeof(a->sve_p));
        /* Match QEMU's choice for the architecturally unknown FPSR. */
        a->fpsr = 0x0800009f;
        a->fpmr = 0;
    }
    if (change & value & A64_SVCR_ZA) {
        memset(a->za, 0, a->sme_vl * a->sme_vl);
        memset(a->zt0, 0, sizeof(a->zt0));
    }
}

int a64_sme_set_vl(CPUArchState* a, uint64_t request) {
    if (!a->sme_vl || request > 8192 || request % 16) {
        return -EINVAL;
    }
    unsigned vl = a64_select_vl(a->cfg.sme_vq, request);
    if (vl != a->sme_vl) {
        a64_set_svcr(a, 0, A64_SVCR_ZA);
        a->sme_vl = vl;
    }
    return vl;
}

static bool trans_SME_RDSVL(DisasContext* ctx, arg_SME_RDSVL* p) {
    if (a64_sme_traps(ctx, 0, false)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    putreg(a, p->rd, (uint64_t)p->imm * a->sme_vl, 64);
    return true;
}

static bool trans_SME_ADDSVL(DisasContext* ctx, arg_SME_ADDSVL* p) {
    if (a64_sme_traps(ctx, 0, false)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned multiplier = p->pred ? a->sme_vl / 8 : a->sme_vl;
    putreg_sp(a, p->rd, reg_sp(a, p->rn) + (uint64_t)p->imm * multiplier, 64);
    return true;
}

static uint64_t* za_row(CPUArchState* a, unsigned row) {
    return a->za + row * (a->sme_vl / sizeof(uint64_t));
}

static unsigned sme_array_index(const CPUArchState* a, unsigned rs, unsigned off,
                                unsigned groups, unsigned slices) {
    unsigned index = (uint32_t)reg(a, rs + 8) + off;
    return (index & ~(slices - 1)) % (a->sme_vl / groups);
}

static bool trans_SME_ZERO(DisasContext* ctx, arg_SME_ZERO* p) {
    if (a64_sme_traps(ctx, A64_SVCR_ZA, false)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!(a->svcr & A64_SVCR_ZA)) {
        return false;
    }
    for (unsigned row = 0; row < a->sme_vl; row++) {
        if (p->imm & (1U << (row % 8))) {
            memset(za_row(a, row), 0, a->sme_vl);
        }
    }
    return true;
}

static bool trans_SME_ZERO_ZT(DisasContext* ctx, arg_SME_ZERO_ZT* p) {
    if (a64_sme_traps(ctx, A64_SVCR_ZA, true)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!(a->svcr & A64_SVCR_ZA)) {
        return false;
    }
    memset(a->zt0, 0, sizeof(a->zt0));
    return true;
}

static bool trans_SME_ZERO_ROWS(DisasContext* ctx, arg_SME_ZERO_ROWS* p) {
    if (a64_sme_traps(ctx, SME_ACTIVE, false)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    if ((a->svcr & SME_ACTIVE) != SME_ACTIVE) {
        return false;
    }
    unsigned stride = a->sme_vl / p->ngrp;
    unsigned base = sme_array_index(a, p->rs, p->off * p->nvec, p->ngrp, p->nvec);
    for (unsigned group = 0; group < p->ngrp; group++) {
        uint64_t* row = za_row(a, base + group * stride);
        memset(row, 0, a->sme_vl * p->nvec);
    }
    return true;
}

static bool trans_SME_LUT(DisasContext* ctx, arg_SME_LUT* p) {
    if (a64_sme_traps(ctx, SME_ACTIVE, true)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    if ((a->svcr & SME_ACTIVE) != SME_ACTIVE || p->esz > 2) {
        return false;
    }
    unsigned stride = p->strided ? 16 / p->nreg : 1;
    if (p->strided && (p->rd & (8 | (stride == 4 ? 4 : 0)))) {
        return false;
    }
    unsigned vl = a->sme_vl, bits = 8U << p->esz;
    unsigned rd = p->strided ? p->rd : p->rd * p->nreg;
    unsigned count = vl >> p->esz;
    unsigned segments = bits / (p->width * p->nreg);
    unsigned start = p->pair ? 0 : (p->index % segments) * p->nreg;
    uint64_t indices[2 * A64_SVE_MAX_VL / 8];
    unsigned rn = p->pair ? p->rn * 2 : p->rn;
    memcpy(indices, vreg(a, rn), vl);
    if (p->pair) {
        memcpy(indices + vl / 8, vreg(a, rn + 1), vl);
    }
    for (unsigned r = 0; r < p->nreg; r++) {
        aarch64_luti(vreg_dest(a, rd + r * stride), a->zt0, NULL, indices,
                     bits, 32, p->width, count, start + r);
    }
    return true;
}

static void sme_transfer_row(CPUState* cpu, uint64_t* row, unsigned bytes,
                             unsigned rn, uint64_t addr, bool store) {
    a64_check_sp(cpu, rn);
    if (store) {
        a64_check_vector_store(cpu, addr, bytes);
        for (unsigned i = 0; i < bytes; i += INTERP_MAX_ACCESS_SIZE) {
            interp_store_words(cpu, addr + i, row + i / 8, MIN(INTERP_MAX_ACCESS_SIZE, bytes - i));
        }
    } else {
        uint64_t out[A64_SVE_MAX_VL / 8];
        for (unsigned i = 0; i < bytes; i += INTERP_MAX_ACCESS_SIZE) {
            interp_load_words(cpu, addr + i, out + i / 8, MIN(INTERP_MAX_ACCESS_SIZE, bytes - i));
        }
        memcpy(row, out, bytes);
    }
}

static bool trans_SME_ROW(DisasContext* ctx, arg_SME_ROW* p) {
    if (a64_sme_traps(ctx, A64_SVCR_ZA, false)) {
        return true;
    }
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (!(a->svcr & A64_SVCR_ZA)) {
        return false;
    }
    unsigned slice = (reg(a, p->rs + 12) + p->imm) % a->sme_vl;
    uint64_t addr = reg_sp(a, p->rn) + p->imm * a->sme_vl;
    sme_transfer_row(cpu, za_row(a, slice), a->sme_vl, p->rn, addr, p->st);
    return true;
}

static bool trans_SME_ZT_MEM(DisasContext* ctx, arg_SME_ZT_MEM* p) {
    if (a64_sme_traps(ctx, A64_SVCR_ZA, true)) {
        return true;
    }
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (!(a->svcr & A64_SVCR_ZA)) {
        return false;
    }
    sme_transfer_row(cpu, a->zt0, sizeof(a->zt0), p->rn, reg_sp(a, p->rn), p->st);
    return true;
}

static bool trans_SME_ZT_MOVE(DisasContext* ctx, arg_SME_ZT_MOVE* p) {
    if (a64_sme_traps(ctx, A64_SVCR_ZA, true)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!(a->svcr & A64_SVCR_ZA)) {
        return false;
    }
    if (p->st) {
        a->zt0[p->off] = reg(a, p->rt);
    } else {
        putreg(a, p->rt, a->zt0[p->off], 64);
    }
    return true;
}

static bool trans_SME_ZT_FROM_Z(DisasContext* ctx, arg_SME_ZT_FROM_Z* p) {
    if (a64_sme_traps(ctx, SME_ACTIVE, true)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    if ((a->svcr & SME_ACTIVE) != SME_ACTIVE) {
        return false;
    }
    unsigned bytes = MIN(a->sme_vl, sizeof(a->zt0));
    unsigned offset = (p->off * bytes) % sizeof(a->zt0);
    memcpy(a->zt0 + offset / 8, vreg(a, p->zn), bytes);
    if (!offset) {
        memset(a->zt0 + bytes / 8, 0, sizeof(a->zt0) - bytes);
    }
    return true;
}

/* A tile's rows are interleaved with the other tiles of the same element size. */
static void sme_transfer_slice(CPUArchState* a, unsigned esz, unsigned tile, unsigned slice,
                               bool vertical, uint64_t* out, const uint64_t* in,
                               const uint64_t* pg, bool clear) {
    unsigned bytes = 1U << esz;
    for (unsigned i = 0; i < a->sme_vl / bytes; i++) {
        if (pg && !a64_predicate_active(pg, i * bytes)) {
            continue;
        }
        unsigned row = (vertical ? i : slice) * bytes + tile;
        unsigned col = vertical ? slice : i;
        uint64_t* cells = za_row(a, row);
        if (bytes == 16) {
            const uint64_t* src = out ? cells + 2 * col : in + 2 * i;
            uint64_t* dst = out ? out + 2 * i : cells + 2 * col;
            memcpy(dst, src, 16);
            if (clear) {
                memset(cells + 2 * col, 0, 16);
            }
        } else if (out) {
            set_lane(out, i, bytes * 8, lane(cells, col, bytes * 8));
            if (clear) {
                set_lane(cells, col, bytes * 8, 0);
            }
        } else {
            set_lane(cells, col, bytes * 8, lane(in, i, bytes * 8));
        }
    }
}

static bool trans_SME_TILE_MOVE(DisasContext* ctx, arg_SME_TILE_MOVE* p) {
    if (a64_sme_traps(ctx, SME_ACTIVE, false)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned lanes = a->sme_vl >> p->esz;
    if ((a->svcr & SME_ACTIVE) != SME_ACTIVE || p->nreg > lanes) {
        return false;
    }
    unsigned base = (reg(a, p->rs + 12) & ~(uint64_t)(p->nreg - 1)) + p->off * p->nreg;
    const uint64_t* pg = p->pg < 0 ? NULL : preg(a, p->pg);
    for (unsigned i = 0; i < p->nreg; i++) {
        unsigned r = p->zr * p->nreg + i;
        sme_transfer_slice(a, p->esz, p->za, (base + i) % lanes, p->v,
                           p->to_vec ? vreg_dest(a, r) : NULL,
                           p->to_vec ? NULL : vreg(a, r), pg, p->clear);
    }
    return true;
}

static bool trans_SME_ARRAY_MOVE(DisasContext* ctx, arg_SME_ARRAY_MOVE* p) {
    if (a64_sme_traps(ctx, SME_ACTIVE, false)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    if ((a->svcr & SME_ACTIVE) != SME_ACTIVE) {
        return false;
    }
    unsigned stride = a->sme_vl / p->nreg;
    unsigned base = sme_array_index(a, p->rs, p->off, p->nreg, 1);
    for (unsigned i = 0; i < p->nreg; i++) {
        uint64_t* row = za_row(a, base + i * stride);
        unsigned r = p->zr * p->nreg + i;
        if (p->to_vec) {
            memcpy(vreg_dest(a, r), row, a->sme_vl);
            if (p->clear) {
                memset(row, 0, a->sme_vl);
            }
        } else {
            memcpy(row, vreg(a, r), a->sme_vl);
        }
    }
    return true;
}

static bool trans_SME_TILE_MEM(DisasContext* ctx, arg_SME_TILE_MEM* p) {
    if (a64_sme_traps(ctx, SME_ACTIVE, false)) {
        return true;
    }
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if ((a->svcr & SME_ACTIVE) != SME_ACTIVE) {
        return false;
    }
    unsigned bytes = 1U << p->esz, lanes = a->sme_vl / bytes;
    unsigned slice = (reg(a, p->rs + 12) + p->off) % lanes;
    uint64_t addr = reg_sp(a, p->rn) + (reg(a, p->rm) << p->esz);
    const uint64_t* pg = preg(a, p->pg);
    uint64_t vec[A64_SVE_MAX_VL / 8] = {0};

    a64_check_sp(cpu, p->rn);
    if (p->st) {
        for (unsigned i = 0; i < lanes; i++) {
            if (a64_predicate_active(pg, i * bytes)) {
                a64_check_vector_store(cpu, addr + i * bytes, bytes);
            }
        }
        sme_transfer_slice(a, p->esz, p->za, slice, p->v, vec, NULL, pg, false);
        for (unsigned i = 0; i < lanes; i++) {
            if (a64_predicate_active(pg, i * bytes)) {
                a64_store_vector_element(cpu, vec, i, p->esz, bytes, addr + i * bytes);
            }
        }
    } else {
        for (unsigned i = 0; i < lanes; i++) {
            if (a64_predicate_active(pg, i * bytes)) {
                a64_load_vector_element(cpu, vec, i, p->esz, bytes, false, addr + i * bytes);
            }
        }
        sme_transfer_slice(a, p->esz, p->za, slice, p->v, NULL, vec, NULL, false);
    }
    return true;
}

static bool trans_SME_ADDA(DisasContext* ctx, arg_SME_ADDA* p) {
    if (a64_sme_traps(ctx, SME_ACTIVE, false)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    if ((a->svcr & SME_ACTIVE) != SME_ACTIVE) {
        return false;
    }
    unsigned bytes = 1U << p->esz, bits = bytes * 8, lanes = a->sme_vl / bytes;
    for (unsigned i = 0; i < lanes; i++) {
        if (!a64_predicate_active(preg(a, p->pn), i * bytes)) {
            continue;
        }
        uint64_t* row = za_row(a, i * bytes + p->zad);
        for (unsigned j = 0; j < lanes; j++) {
            if (a64_predicate_active(preg(a, p->pm), j * bytes)) {
                uint64_t delta = lane(vreg(a, p->zn), p->v ? i : j, bits);
                set_lane(row, j, bits, lane(row, j, bits) + delta);
            }
        }
    }
    return true;
}

static float_status sme_fp_status(const CPUArchState* a, unsigned bits) {
    /* ZA uses default NaNs and discards floating-point exceptions. */
    float_status status = aarch64_fp_lane_status(a, bits);
    status.default_nan_mode = true;
    return status;
}

typedef enum {
    SME_IEEE,
    SME_BFLOAT,
    SME_FP8,
    SME_INTEGER,
    SME_BINARY,
} SMEProductKind;

typedef struct {
    SMEProductKind kind;
    unsigned bits, terms;
    bool subtract, unsigned_n, unsigned_m;
    bool extended;
    float_status status, half_status;
    A64FP8Multiply fp8;
} SMEProduct;

static void sme_product_status(SMEProduct* p, const CPUArchState* a) {
    if (p->kind == SME_FP8) {
        p->fp8 = aarch64_fp8_multiply_status(a, p->bits == 16);
    } else if (p->kind == SME_BFLOAT && p->terms == 2) {
        p->extended = a->fpcr & (1U << 13);
        p->status = aarch64_bfdot_status(a, p->extended);
    } else if (p->kind == SME_IEEE || p->kind == SME_BFLOAT) {
        p->status = sme_fp_status(a, p->kind == SME_BFLOAT ? 32 : p->bits);
        p->half_status = sme_fp_status(a, 16);
    }
}

static uint64_t sme_product_add(SMEProduct* p, uint64_t acc, uint64_t n, uint64_t m) {
    if (p->kind == SME_FP8) {
        return float8_dotadd(n, m, p->terms, p->fp8.format_n, p->fp8.format_m,
                             p->fp8.scale, acc, p->bits == 16, &p->fp8.status);
    }
    if (p->kind == SME_INTEGER || p->kind == SME_BINARY) {
        uint64_t sum = p->kind == SME_BINARY ? ctpop32(~(uint32_t)(n ^ m)) : aarch64_int_dot_product(n, m, p->terms, p->bits / p->terms, p->unsigned_n, p->unsigned_m);
        return p->subtract ? acc - sum : acc + sum;
    }
    if (p->terms == 2) {
        if (p->subtract) {
            n ^= 0x80008000u;
        }
        return p->kind == SME_BFLOAT ? aarch64_bfdot_add(acc, n, m, p->extended, &p->status) : float32_add(acc, float16_dot2(n, m, &p->half_status), &p->status);
    }
    n ^= p->subtract ? UINT64_C(1) << (p->bits - 1) : 0;
    return p->kind == SME_BFLOAT ? bfloat16_muladd(n, m, acc, 0, &p->status) : FP_LANE(p->bits, muladd, n, m, acc, 0, &p->status);
}

static uint64_t sme_mask_product_operand(uint64_t operand, unsigned mask, unsigned element_bytes,
                                         unsigned terms) {
    if (terms == 1) {
        return operand;
    }
    for (unsigned k = 0; k < terms; k++) {
        if (!(mask & (1U << (k * element_bytes)))) {
            operand &= ~(ones(element_bytes * 8) << (k * element_bytes * 8));
        }
    }
    return operand;
}

static bool sme_product_enabled(DisasContext* ctx, SMEProductKind kind) {
    return (cpu_env(ctx->cpu)->svcr & SME_ACTIVE) == SME_ACTIVE &&
           (kind != SME_FP8 || dc_isar_feature(aa64_f8cvt, ctx)) &&
           (kind != SME_BFLOAT || dc_isar_feature(aa64_bf16, ctx));
}

static bool sme_outer_product(DisasContext* ctx, const arg_sme_product* p, SMEProductKind kind) {
    if (!sme_product_enabled(ctx, kind)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bytes = 1U << p->esz, element_bytes = 1U << p->size;
    unsigned bits = bytes * 8;
    unsigned predicate_mask = 0;
    for (unsigned k = 0; k < bytes; k += element_bytes) {
        predicate_mask |= 1U << k;
    }
    const uint64_t *pn = preg(a, p->pn), *pm = preg(a, p->pm);
    SMEProduct product = {
        .kind = kind,
        .bits = bits,
        .terms = bytes / element_bytes,
        .subtract = p->sub,
        .unsigned_n = p->uns_n,
        .unsigned_m = p->uns_m < 0 ? p->uns_n : p->uns_m,
    };
    sme_product_status(&product, a);

    for (unsigned i = 0; i < a->sme_vl; i += bytes) {
        unsigned p_row = lane(pn, i / bytes, bytes) & predicate_mask;
        if (!p_row) {
            continue;
        }
        uint64_t* row = za_row(a, i + p->zad);
        uint64_t n = lane(vreg(a, p->zn), i / bytes, bits);
        n = sme_mask_product_operand(n, p_row, element_bytes, product.terms);
        for (unsigned j = 0; j < a->sme_vl; j += bytes) {
            unsigned col = j / bytes;
            unsigned p_col = lane(pm, col, bytes) & predicate_mask;
            if (p_row & p_col) {
                uint64_t m = sme_mask_product_operand(lane(vreg(a, p->zm), col, bits), p_col,
                                                      element_bytes, product.terms);
                uint64_t acc = lane(row, col, bits);
                set_lane(row, col, bits, sme_product_add(&product, acc, n, m));
            }
        }
    }
    return true;
}

#define SME_OUTER(name, kind)                                    \
    static bool trans_##name(DisasContext* ctx, arg_##name* p) { \
        return sme_outer_product(ctx, p, kind);                  \
    }

SME_OUTER(SME_FMOPA, SME_IEEE)
SME_OUTER(SME_BFMOPA, SME_BFLOAT)
SME_OUTER(SME_FMOPA_FP8, SME_FP8)
SME_OUTER(SME_IMOPA, SME_INTEGER)
SME_OUTER(SME_BMOPA, SME_BINARY)
#undef SME_OUTER

static bool trans_SME_MOP4(DisasContext* ctx, arg_SME_MOP4* p) {
    if (a64_sme_traps(ctx, SME_ACTIVE, false)) {
        return true;
    }
    if (!sme_product_enabled(ctx, p->kind)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bytes = 1U << p->esz, count = a->sme_vl >> p->esz;
    SMEProduct product = {
        .kind = p->kind,
        .bits = bytes * 8,
        .terms = p->terms,
        .subtract = p->sub,
        .unsigned_n = p->uns & 1,
        .unsigned_m = p->uns & 2,
    };
    sme_product_status(&product, a);

    for (unsigned i = 0; i < count; i++) {
        uint64_t* row = za_row(a, i * bytes + p->zad);
        const uint64_t* m = vreg(a, p->zm + (i >= count / 2 && p->pair_m));
        for (unsigned j = 0; j < count; j++) {
            const uint64_t* n = vreg(a, p->zn + (j >= count / 2 && p->pair_n));
            uint64_t acc = lane(row, j, product.bits);
            uint64_t x = lane(n, i, product.bits), y = lane(m, j, product.bits);
            set_lane(row, j, product.bits, sme_product_add(&product, acc, x, y));
        }
    }
    return true;
}

static uint64_t sme_sparse_operand(const CPUArchState* a, unsigned rn, unsigned row,
                                   unsigned mask, unsigned terms, unsigned bits) {
    uint64_t packed = 0;
    /* Four-way TMOP packs two lanes from each source independently. */
    unsigned per_group = MIN(terms, 2);
    for (unsigned base = 0; base < terms; base += per_group) {
        unsigned out = base;
        for (unsigned i = 0; i < per_group * 2 && out < base + per_group; i++) {
            if (mask & (1U << (2 * base + i))) {
                unsigned reg = rn + base / per_group + i / terms;
                uint64_t value = lane(vreg(a, reg), row * terms + i % terms, bits);
                packed |= value << (out++ * bits);
            }
        }
    }
    return packed;
}

static bool trans_SME_TMOP(DisasContext* ctx, arg_SME_TMOP* p) {
    if (a64_sme_traps(ctx, SME_ACTIVE, false)) {
        return true;
    }
    if (!sme_product_enabled(ctx, p->kind)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bytes = 1U << p->esz, count = a->sme_vl >> p->esz;
    SMEProduct product = {
        .kind = p->kind,
        .bits = bytes * 8,
        .terms = p->terms,
        .unsigned_n = p->uns & 1,
        .unsigned_m = p->uns & 2,
    };
    sme_product_status(&product, a);

    for (unsigned i = 0; i < count; i++) {
        uint64_t* row = za_row(a, i * bytes + p->zad);
        for (unsigned j = 0; j < count; j++) {
            unsigned control = lane(vreg(a, p->zk), p->idx * count + j, 2 * p->terms);
            uint64_t n = sme_sparse_operand(a, p->zn, i, control, p->terms,
                                            product.bits / p->terms);
            uint64_t m = lane(vreg(a, p->zm), j, product.bits), acc = lane(row, j, product.bits);
            set_lane(row, j, product.bits, sme_product_add(&product, acc, n, m));
        }
    }
    return true;
}

static bool trans_SME_ZA_ADD(DisasContext* ctx, arg_SME_ZA_ADD* p) {
    if (a64_sme_traps(ctx, SME_ACTIVE, false)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    if ((a->svcr & SME_ACTIVE) != SME_ACTIVE) {
        return false;
    }
    unsigned stride = a->sme_vl / p->nreg;
    unsigned base = sme_array_index(a, p->rs, p->off, p->nreg, 1);
    unsigned bits = 8U << p->esz, count = a->sme_vl >> p->esz;
    float_status status = sme_fp_status(a, p->fp == 2 ? 32 : bits);
    for (unsigned r = 0; r < p->nreg; r++) {
        uint64_t* row = za_row(a, base + r * stride);
        const uint64_t* rn = p->rn < 0 ? row : vreg(a, (p->rn + r) % 32);
        const uint64_t* rm = vreg(a, p->rm + p->multi * r);
        for (unsigned i = 0; i < count; i++) {
            uint64_t n = lane(rn, i, bits), m = lane(rm, i, bits), value;
            if (p->fp == 2) {
                value = aarch64_bfloat_binary(2 + p->sub, n, m, &status);
            } else if (p->fp) {
                value = p->sub ? FP_LANE(bits, sub, n, m, &status) : FP_LANE(bits, add, n, m, &status);
            } else {
                value = p->sub ? n - m : n + m;
            }
            set_lane(row, i, bits, value);
        }
    }
    return true;
}

static int64_t sme_dot_operand(const uint64_t* z, unsigned element, unsigned bits, bool uns) {
    uint64_t value = lane(z, element, bits);
    return uns ? (int64_t)value : sext(value, bits);
}

static unsigned sme_indexed_lane(unsigned lane, unsigned segment, unsigned elements, int index) {
    return (lane & ~(segment - 1)) * elements + index;
}

static void sme_vertical_dot(CPUArchState* a, uint64_t* row, const arg_sme_za_dot* p, unsigned r) {
    unsigned bits = 8U << p->esz, src_bits = bits / p->terms, segment = 128 / bits;
    const uint64_t* rm = vreg(a, p->rm);
    for (unsigned i = 0; i < a->sme_vl >> p->esz; i++) {
        unsigned j = sme_indexed_lane(i, segment, p->terms, p->idx * p->terms);
        uint64_t value = lane(row, i, bits);
        for (unsigned term = 0; term < p->terms; term++) {
            int64_t n = sme_dot_operand(vreg(a, p->rn + term), i * p->terms + r, src_bits, p->uns & 1);
            int64_t m = sme_dot_operand(rm, j + term, src_bits, p->uns & 2);
            value += n * m;
        }
        set_lane(row, i, bits, value);
    }
}

static bool trans_SME_ZA_DOT(DisasContext* ctx, arg_SME_ZA_DOT* p) {
    if (a64_sme_traps(ctx, SME_ACTIVE, false)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    if ((a->svcr & SME_ACTIVE) != SME_ACTIVE) {
        return false;
    }
    unsigned stride = a->sme_vl / p->nreg;
    unsigned base = sme_array_index(a, p->rs, p->off, p->nreg, 1);
    for (unsigned r = 0; r < p->nreg; r++) {
        uint64_t* row = za_row(a, base + r * stride);
        if (p->vertical) {
            sme_vertical_dot(a, row, p, r);
        } else {
            aarch64_int_dot(row, vreg(a, (p->rn + r) % 32), vreg(a, p->rm + p->multi * r),
                            a->sme_vl, 8U << p->esz, p->terms, p->idx, p->uns & 1, p->uns & 2);
        }
    }
    return true;
}

static bool trans_SME_ZA_MAC(DisasContext* ctx, arg_SME_ZA_MAC* p) {
    if (a64_sme_traps(ctx, SME_ACTIVE, false)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    if ((a->svcr & SME_ACTIVE) != SME_ACTIVE) {
        return false;
    }
    unsigned stride = a->sme_vl / p->nreg;
    unsigned base = sme_array_index(a, p->rs, p->off, p->nreg, p->slices);
    unsigned bits = 8U << p->esz, src_bits = bits / p->slices, segment = 128 / bits;
    for (unsigned r = 0; r < p->nreg; r++) {
        const uint64_t *rn = vreg(a, (p->rn + r) % 32), *rm = vreg(a, p->rm + p->multi * r);
        for (unsigned k = 0; k < p->slices; k++) {
            uint64_t* row = za_row(a, base + r * stride + k);
            for (unsigned i = 0; i < a->sme_vl >> p->esz; i++) {
                unsigned j = i * p->slices + k;
                unsigned m_elem = p->idx < 0 ? j : sme_indexed_lane(i, segment, p->slices, p->idx);
                int64_t n = sme_dot_operand(rn, j, src_bits, p->uns & 1);
                int64_t m = sme_dot_operand(rm, m_elem, src_bits, p->uns & 2);
                uint64_t acc = lane(row, i, bits), product = n * m;
                set_lane(row, i, bits, p->sub ? acc - product : acc + product);
            }
        }
    }
    return true;
}

static bool trans_SME_ZA_FP(DisasContext* ctx, arg_SME_ZA_FP* p) {
    if (a64_sme_traps(ctx, SME_ACTIVE, false)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    bool bfloat = p->kind == SME_BFLOAT, fp8 = p->kind == SME_FP8;
    if (!sme_product_enabled(ctx, p->kind)) {
        return false;
    }
    unsigned bits = 8U << p->esz, count = a->sme_vl >> p->esz, segment = 128 / bits;
    unsigned src_bits = bits / p->slices;
    unsigned stride = a->sme_vl / p->nreg;
    unsigned base = sme_array_index(a, p->rs, p->off, p->nreg, p->slices);
    bool flush_half = a->fpcr & (1U << 19);
    SMEProduct product = {
        .kind = p->kind,
        .bits = bits,
        .terms = p->terms,
        .subtract = p->sub,
    };
    sme_product_status(&product, a);

    for (unsigned r = 0; r < p->nreg; r++) {
        const uint64_t *rn = vreg(a, (p->rn + r) % 32), *rm = vreg(a, p->rm + p->multi * r);
        for (unsigned k = 0; k < p->slices; k++) {
            uint64_t* row = za_row(a, base + r * stride + k);
            for (unsigned i = 0; i < count; i++) {
                unsigned j = i * p->slices + k;
                unsigned m_elem = p->idx < 0 ? j : sme_indexed_lane(i, segment, p->slices, p->idx);
                uint64_t n, m;
                uint64_t value, acc = lane(row, i, bits);
                if (p->vertical) {
                    /* Gather one element from each source vector. */
                    unsigned element = i * p->nreg + r;
                    unsigned width = fp8 ? 8 : 16;
                    unsigned pairs_per_lane = bits / (2 * width);
                    unsigned indexed_pair = pairs_per_lane * p->idx + p->vertical - 1;
                    unsigned pair = sme_indexed_lane(i, segment, pairs_per_lane, indexed_pair);
                    n = lane(vreg(a, p->rn), element, width) |
                        (lane(vreg(a, p->rn + 1), element, width) << width);
                    m = lane(rm, pair, 2 * width);
                } else {
                    n = lane(rn, j, src_bits);
                    m = lane(rm, m_elem, src_bits);
                }
                if (p->slices > 1 && !fp8) {
                    value = aarch64_fp_widening_mac(acc, n, m, flush_half, p->sub, bfloat,
                                                    &product.status);
                } else {
                    value = sme_product_add(&product, acc, n, m);
                }
                set_lane(row, i, bits, value);
            }
        }
    }
    return true;
}

typedef uint64_t SMEVector[A64_SVE_MAX_VL / 8];

enum {
    SME_SMAX,
    SME_UMAX,
    SME_SMIN,
    SME_UMIN,
    SME_ADD,
    SME_SRSHL,
    SME_URSHL,
    SME_SQDMULH,
};

static void sme_write_vectors(CPUArchState* a, unsigned rd, unsigned nreg, const SMEVector* out) {
    for (unsigned r = 0; r < nreg; r++) {
        memcpy(vreg_dest(a, rd + r), out[r], a->sme_vl);
    }
}

static uint64_t sme_int_arithmetic(unsigned op, unsigned bits, uint64_t n, uint64_t m) {
    switch (op) {
    case SME_SMAX ... SME_UMIN:
        return aarch64_int_minmax(n, m, bits, op & 1, op >= SME_SMIN);
    case SME_ADD:
        return n + m;
    case SME_SRSHL:
    case SME_URSHL:
        return aarch64_int_shift(NULL, op == SME_URSHL ? (__int128)n : sext(n, bits),
                                 sext(m, bits), bits, op == SME_URSHL, true, false);
    case SME_SQDMULH:
        return aarch64_saturating_mul_high(NULL, sext(n, bits), sext(m, bits),
                                           0, bits, false, false);
    default:
        g_assert_not_reached();
    }
}

static bool trans_SME_VEC_INT(DisasContext* ctx, arg_SME_VEC_INT* p) {
    if (a64_sme_traps(ctx, A64_SVCR_SM, false)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!(a->svcr & A64_SVCR_SM)) {
        return false;
    }
    unsigned bits = 8U << p->esz, count = a->sme_vl >> p->esz;
    SMEVector out[4] = {0};
    for (unsigned r = 0; r < p->nreg; r++) {
        const uint64_t *rn = vreg(a, p->rn + r), *rm = vreg(a, p->rm + p->multi * r);
        for (unsigned i = 0; i < count; i++) {
            uint64_t value = sme_int_arithmetic(p->op, bits, lane(rn, i, bits), lane(rm, i, bits));
            set_lane(out[r], i, bits, value);
        }
    }
    sme_write_vectors(a, p->rd, p->nreg, out);
    return true;
}

static bool trans_SME_VEC_FP(DisasContext* ctx, arg_SME_VEC_FP* p) {
    if (a64_sme_traps(ctx, A64_SVCR_SM, false)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    bool bf = p->esz == 0;
    bool absolute = p->op == 8 || p->op == 9;
    if (!(a->svcr & A64_SVCR_SM) || (bf && !dc_isar_feature(aa64_bf16, ctx)) ||
        (absolute && (bf || !dc_isar_feature(aa64_faminmax, ctx))) ||
        (p->op == 10 && !bf && !dc_isar_feature(aa64_f8cvt, ctx))) {
        return false;
    }
    unsigned bits = bf ? 16 : 8U << p->esz;
    unsigned status_bits = bf ? 32 : bits;
    float_status status = aarch64_fp_lane_status(a, status_bits);
    SMEVector out[4] = {0};
    for (unsigned r = 0; r < p->nreg; r++) {
        const uint64_t *rn = vreg(a, p->rn + r), *rm = vreg(a, p->rm + p->multi * r);
        for (unsigned i = 0; i < a->sme_vl * 8 / bits; i++) {
            uint64_t n = lane(rn, i, bits), m = lane(rm, i, bits);
            uint64_t value;
            if (bf) {
                value = aarch64_bfloat_binary(p->op, n, m, &status);
            } else if (absolute) {
                value = aarch64_fp_abs_minmax(bits, p->op == 9, n, m, &status);
            } else if (p->op == 10) {
                value = aarch64_fp_scale(bits, n, m, &status);
            } else if (!aarch64_fp_binary(bits, p->op, n, m, &status, &value)) {
                g_assert_not_reached();
            }
            set_lane(out[r], i, bits, value);
        }
    }
    sme_write_vectors(a, p->rd, p->nreg, out);
    aarch64_fp_accumulate_lanes(a, &status, status_bits);
    return true;
}

static bool trans_SME_CLAMP(DisasContext* ctx, arg_SME_CLAMP* p) {
    if (a64_sme_traps(ctx, A64_SVCR_SM, false)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    bool fp = p->op == 2, bf = fp && p->esz == 0;
    if (!(a->svcr & A64_SVCR_SM) || (bf && !dc_isar_feature(aa64_bf16, ctx))) {
        return false;
    }
    unsigned bits = bf ? 16 : 8U << p->esz, status_bits = bf ? 32 : bits;
    float_status status = aarch64_fp_lane_status(a, status_bits);
    for (unsigned i = 0; i < a->sme_vl * 8 / bits; i++) {
        uint64_t low = lane(vreg(a, p->rn), i, bits), high = lane(vreg(a, p->rm), i, bits);
        for (unsigned r = 0; r < p->nreg; r++) {
            uint64_t* dst = vreg_dest(a, p->rd + r);
            uint64_t value = lane(dst, i, bits);
            if (fp) {
                value = aarch64_fp_clamp(bits, bf, value, low, high, &status);
            } else {
                value = aarch64_int_minmax(value, low, bits, p->op != 0, false);
                value = aarch64_int_minmax(value, high, bits, p->op != 0, true);
            }
            set_lane(dst, i, bits, value);
        }
    }
    if (fp) {
        aarch64_fp_accumulate_lanes(a, &status, status_bits);
    }
    return true;
}

static bool trans_SME_VEC_SEL(DisasContext* ctx, arg_SME_VEC_SEL* p) {
    if (a64_sme_traps(ctx, A64_SVCR_SM, false)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!(a->svcr & A64_SVCR_SM)) {
        return false;
    }
    A64PredicateCounter counter = a64_read_predicate_counter(a, p->pg + 8);
    unsigned bits = 8U << p->esz, count = a->sme_vl >> p->esz;
    unsigned stride = 1U << MAX(counter.esz, p->esz);
    for (unsigned r = 0; r < p->nreg; r++) {
        for (unsigned i = 0; i < count; i++) {
            unsigned byte = r * a->sme_vl + (i << p->esz);
            bool select = !(byte & (stride - 1)) && ((byte < counter.bytes) != counter.invert);
            unsigned rn = select ? p->rn : p->rm;
            set_lane(vreg_dest(a, p->rd + r), i, bits, lane(vreg(a, rn + r), i, bits));
        }
    }
    return true;
}

static bool trans_SME_ZIP(DisasContext* ctx, arg_SME_ZIP* p) {
    if (a64_sme_traps(ctx, A64_SVCR_SM, false)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bytes = 1U << p->esz, count = a->sme_vl / bytes;
    if (!(a->svcr & A64_SVCR_SM) || count < p->nreg) {
        return false;
    }
    unsigned part = count / p->nreg;
    SMEVector out[4] = {0};
    for (unsigned r = 0; r < p->nreg; r++) {
        for (unsigned i = 0; i < count; i++) {
            unsigned reg = p->unzip ? i / part : i % p->nreg;
            unsigned elem = p->unzip ? (i % part) * p->nreg + r : r * part + i / p->nreg;
            const uint64_t* src = vreg(a, p->nreg == 4 ? p->rn + reg : reg ? p->rm
                                                                           : p->rn);
            if (bytes == 16) {
                memcpy(out[r] + 2 * i, src + 2 * elem, 16);
            } else {
                set_lane(out[r], i, bytes * 8, lane(src, elem, bytes * 8));
            }
        }
    }
    sme_write_vectors(a, p->rd, p->nreg, out);
    return true;
}

static unsigned sme_packed_lane(unsigned r, unsigned i, unsigned count, unsigned nreg, bool interleave) {
    return interleave ? i * nreg + r : r * count + i;
}

static bool trans_SME_NARROW(DisasContext* ctx, arg_SME_NARROW* p) {
    if (a64_sme_traps(ctx, A64_SVCR_SM, false)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!(a->svcr & A64_SVCR_SM)) {
        return false;
    }
    unsigned bits = p->nreg * p->bits, count = a->sme_vl * 8 / bits;
    bool round = p->imm >= 0;
    unsigned shift = round ? (p->nreg == 2 ? p->bits : bits) - p->imm : 0;
    SMEVector out = {0};
    for (unsigned r = 0; r < p->nreg; r++) {
        for (unsigned i = 0; i < count; i++) {
            uint64_t value = aarch64_narrow_lane(lane(vreg(a, p->rn + r), i, bits), bits, p->bits,
                                                 shift, round, p->mode);
            set_lane(out, sme_packed_lane(r, i, count, p->nreg, p->interleave), p->bits, value);
        }
    }
    memcpy(vreg_dest(a, p->rd), out, a->sme_vl);
    return true;
}

static bool trans_SME_UNPACK(DisasContext* ctx, arg_SME_UNPACK* p) {
    if (a64_sme_traps(ctx, A64_SVCR_SM, false)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!(a->svcr & A64_SVCR_SM)) {
        return false;
    }
    unsigned bits = 8U << p->esz, count = a->sme_vl * 4 / bits;
    SMEVector out[4] = {0};
    for (unsigned r = 0; r < p->nreg; r++) {
        for (unsigned i = 0; i < count; i++) {
            uint64_t value = lane(vreg(a, p->rn + r / 2), i + (r % 2) * count, bits);
            set_lane(out[r], i, 2 * bits, p->uns ? value : (uint64_t)sext(value, bits));
        }
    }
    sme_write_vectors(a, p->rd, p->nreg, out);
    return true;
}

static bool trans_SME_PRECISION(DisasContext* ctx, arg_SME_PRECISION* p) {
    if (a64_sme_traps(ctx, A64_SVCR_SM, false)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!(a->svcr & A64_SVCR_SM)) {
        return false;
    }
    unsigned count = a->sme_vl / 4, status_bits = p->widen ? 16 : 32;
    float_status status = aarch64_fp_lane_status(a, status_bits);
    SMEVector out[2] = {0};
    for (unsigned r = 0; r < 2; r++) {
        for (unsigned i = 0; i < count; i++) {
            unsigned packed = sme_packed_lane(r, i, count, 2, p->interleave);
            if (p->widen) {
                uint64_t value = lane(vreg(a, p->rn), packed, 16);
                set_lane(out[r], i, 32, aarch64_fp_convert_precision(16, 32, value, true, &status));
            } else {
                uint64_t value = lane(vreg(a, p->rn + r), i, 32);
                value = p->bf ? float32_to_bfloat16(value, &status) : aarch64_fp_convert_precision(32, 16, value, true, &status);
                set_lane(out[0], packed, 16, value);
            }
        }
    }
    sme_write_vectors(a, p->rd, 1 + p->widen, out);
    aarch64_fp_accumulate_lanes(a, &status, status_bits);
    return true;
}

static bool trans_SME_ZCONVERT(DisasContext* ctx, arg_SME_ZCONVERT* p) {
    if (a64_sme_traps(ctx, A64_SVCR_SM, false)) {
        return true;
    }
    static const FloatRoundMode rounding[] = {
        float_round_nearest_even,
        float_round_up,
        float_round_down,
        float_round_ties_away,
    };
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!(a->svcr & A64_SVCR_SM)) {
        return false;
    }
    float_status status = aarch64_fp_status(a);
    if (p->op >= 4) {
        set_float_rounding_mode(rounding[p->op - 4], &status);
    }
    for (unsigned r = 0; r < p->nreg; r++) {
        for (unsigned i = 0; i < a->sme_vl / 4; i++) {
            uint64_t value = lane(vreg(a, p->rn + r), i, 32);
            if (p->op < 2) {
                value = aarch64_fp_to_int(32, value, p->op & 1, 32, float_round_to_zero, 0, &status);
            } else if (p->op < 4) {
                bool uns = p->op & 1;
                value = aarch64_int_to_fp(32, uns ? value : (uint64_t)sext(value, 32), uns, 0, &status);
            } else {
                value = aarch64_fp_round_integral(32, value, false, &status);
            }
            set_lane(vreg_dest(a, p->rd + r), i, 32, value);
        }
    }
    aarch64_fp_accumulate(a, &status);
    return true;
}

static bool trans_SME_FP8_CVT(DisasContext* ctx, arg_SME_FP8_CVT* p) {
    if (a64_sme_traps(ctx, A64_SVCR_SM, false)) {
        return true;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!(a->svcr & A64_SVCR_SM) || !dc_isar_feature(aa64_f8cvt, ctx)) {
        return false;
    }
    bool half = p->esz == 1;
    A64FP8Conversion conv = p->widen ? aarch64_fp8_source(a, p->second, p->bf) : aarch64_fp8_destination(a, half);
    unsigned count = a->sme_vl >> p->esz;
    SMEVector out[2] = {0};
    for (unsigned r = 0; r < p->nreg; r++) {
        for (unsigned i = 0; i < count; i++) {
            unsigned packed = sme_packed_lane(r, i, count, p->nreg, p->interleave);
            if (p->widen) {
                uint8_t value = lane(vreg(a, p->rn), packed, 8);
                uint16_t result = p->bf ? float8_to_bfloat16(value, conv.format, conv.scale, &conv.status) : float8_to_float16(value, conv.format, conv.scale, &conv.status);
                set_lane(out[r], i, 16, result);
            } else {
                uint32_t value = lane(vreg(a, p->rn + r), i, 8U << p->esz);
                uint8_t result = half ? float16_to_float8(value, conv.format, conv.scale, conv.saturate, &conv.status) : float32_to_float8(value, conv.format, conv.scale, conv.saturate, &conv.status);
                set_lane(out[0], packed, 8, result);
            }
        }
    }
    /* These streaming FP8 conversions leave FPSR unchanged. */
    sme_write_vectors(a, p->rd, p->widen ? p->nreg : 1, out);
    return true;
}

bool a64_execute_sme(DisasContext* ctx, uint32_t insn) {
    return decode_sme(ctx, insn);
}
