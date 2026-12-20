/*
 * ARM v8.3-PAuth Operations
 *
 * Copyright (c) 2019 Linaro, Ltd.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/xxhash.h"
#include "exec/interp-memory.h"
#include "linux-user/interp.h"
#include "insns.h"

static uint64_t pac_cell_shuffle(uint64_t i)
{
    uint64_t o = 0;

    o |= extract64(i, 52, 4);
    o |= extract64(i, 24, 4) << 4;
    o |= extract64(i, 44, 4) << 8;
    o |= extract64(i,  0, 4) << 12;

    o |= extract64(i, 28, 4) << 16;
    o |= extract64(i, 48, 4) << 20;
    o |= extract64(i,  4, 4) << 24;
    o |= extract64(i, 40, 4) << 28;

    o |= extract64(i, 32, 4) << 32;
    o |= extract64(i, 12, 4) << 36;
    o |= extract64(i, 56, 4) << 40;
    o |= extract64(i, 20, 4) << 44;

    o |= extract64(i,  8, 4) << 48;
    o |= extract64(i, 36, 4) << 52;
    o |= extract64(i, 16, 4) << 56;
    o |= extract64(i, 60, 4) << 60;

    return o;
}

static uint64_t pac_cell_inv_shuffle(uint64_t i)
{
    uint64_t o = 0;

    o |= extract64(i, 12, 4);
    o |= extract64(i, 24, 4) << 4;
    o |= extract64(i, 48, 4) << 8;
    o |= extract64(i, 36, 4) << 12;

    o |= extract64(i, 56, 4) << 16;
    o |= extract64(i, 44, 4) << 20;
    o |= extract64(i,  4, 4) << 24;
    o |= extract64(i, 16, 4) << 28;

    o |= i & MAKE_64BIT_MASK(32, 4);
    o |= extract64(i, 52, 4) << 36;
    o |= extract64(i, 28, 4) << 40;
    o |= extract64(i,  8, 4) << 44;

    o |= extract64(i, 20, 4) << 48;
    o |= extract64(i,  0, 4) << 52;
    o |= extract64(i, 40, 4) << 56;
    o |= i & MAKE_64BIT_MASK(60, 4);

    return o;
}

static uint64_t pac_sub(uint64_t i)
{
    static const uint8_t sub[16] = {
        0xb, 0x6, 0x8, 0xf, 0xc, 0x0, 0x9, 0xe,
        0x3, 0x7, 0x4, 0x5, 0xd, 0x2, 0x1, 0xa,
    };
    uint64_t o = 0;
    int b;

    for (b = 0; b < 64; b += 4) {
        o |= (uint64_t)sub[(i >> b) & 0xf] << b;
    }
    return o;
}

static uint64_t pac_sub1(uint64_t i)
{
    static const uint8_t sub1[16] = {
        0xa, 0xd, 0xe, 0x6, 0xf, 0x7, 0x3, 0x5,
        0x9, 0x8, 0x0, 0xc, 0xb, 0x1, 0x2, 0x4,
    };
    uint64_t o = 0;
    int b;

    for (b = 0; b < 64; b += 4) {
        o |= (uint64_t)sub1[(i >> b) & 0xf] << b;
    }
    return o;
}

static uint64_t pac_inv_sub(uint64_t i)
{
    static const uint8_t inv_sub[16] = {
        0x5, 0xe, 0xd, 0x8, 0xa, 0xb, 0x1, 0x9,
        0x2, 0x6, 0xf, 0x0, 0x4, 0xc, 0x7, 0x3,
    };
    uint64_t o = 0;
    int b;

    for (b = 0; b < 64; b += 4) {
        o |= (uint64_t)inv_sub[(i >> b) & 0xf] << b;
    }
    return o;
}

static int rot_cell(int cell, int n)
{
    /* 4-bit rotate left by n.  */
    cell |= cell << 4;
    return extract32(cell, 4 - n, 4);
}

static uint64_t pac_mult(uint64_t i)
{
    uint64_t o = 0;
    int b;

    for (b = 0; b < 4 * 4; b += 4) {
        int i0, i4, i8, ic, t0, t1, t2, t3;

        i0 = extract64(i, b, 4);
        i4 = extract64(i, b + 4 * 4, 4);
        i8 = extract64(i, b + 8 * 4, 4);
        ic = extract64(i, b + 12 * 4, 4);

        t0 = rot_cell(i8, 1) ^ rot_cell(i4, 2) ^ rot_cell(i0, 1);
        t1 = rot_cell(ic, 1) ^ rot_cell(i4, 1) ^ rot_cell(i0, 2);
        t2 = rot_cell(ic, 2) ^ rot_cell(i8, 1) ^ rot_cell(i0, 1);
        t3 = rot_cell(ic, 1) ^ rot_cell(i8, 2) ^ rot_cell(i4, 1);

        o |= (uint64_t)t3 << b;
        o |= (uint64_t)t2 << (b + 4 * 4);
        o |= (uint64_t)t1 << (b + 8 * 4);
        o |= (uint64_t)t0 << (b + 12 * 4);
    }
    return o;
}

static uint64_t tweak_cell_rot(uint64_t cell)
{
    return (cell >> 1) | (((cell ^ (cell >> 1)) & 1) << 3);
}

static uint64_t tweak_shuffle(uint64_t i)
{
    uint64_t o = 0;

    o |= extract64(i, 16, 4) << 0;
    o |= extract64(i, 20, 4) << 4;
    o |= tweak_cell_rot(extract64(i, 24, 4)) << 8;
    o |= extract64(i, 28, 4) << 12;

    o |= tweak_cell_rot(extract64(i, 44, 4)) << 16;
    o |= extract64(i,  8, 4) << 20;
    o |= extract64(i, 12, 4) << 24;
    o |= tweak_cell_rot(extract64(i, 32, 4)) << 28;

    o |= extract64(i, 48, 4) << 32;
    o |= extract64(i, 52, 4) << 36;
    o |= extract64(i, 56, 4) << 40;
    o |= tweak_cell_rot(extract64(i, 60, 4)) << 44;

    o |= tweak_cell_rot(extract64(i,  0, 4)) << 48;
    o |= extract64(i,  4, 4) << 52;
    o |= tweak_cell_rot(extract64(i, 40, 4)) << 56;
    o |= tweak_cell_rot(extract64(i, 36, 4)) << 60;

    return o;
}

static uint64_t tweak_cell_inv_rot(uint64_t cell)
{
    return ((cell << 1) & 0xf) | ((cell & 1) ^ (cell >> 3));
}

static uint64_t tweak_inv_shuffle(uint64_t i)
{
    uint64_t o = 0;

    o |= tweak_cell_inv_rot(extract64(i, 48, 4));
    o |= extract64(i, 52, 4) << 4;
    o |= extract64(i, 20, 4) << 8;
    o |= extract64(i, 24, 4) << 12;

    o |= extract64(i,  0, 4) << 16;
    o |= extract64(i,  4, 4) << 20;
    o |= tweak_cell_inv_rot(extract64(i,  8, 4)) << 24;
    o |= extract64(i, 12, 4) << 28;

    o |= tweak_cell_inv_rot(extract64(i, 28, 4)) << 32;
    o |= tweak_cell_inv_rot(extract64(i, 60, 4)) << 36;
    o |= tweak_cell_inv_rot(extract64(i, 56, 4)) << 40;
    o |= tweak_cell_inv_rot(extract64(i, 16, 4)) << 44;

    o |= extract64(i, 32, 4) << 48;
    o |= extract64(i, 36, 4) << 52;
    o |= extract64(i, 40, 4) << 56;
    o |= tweak_cell_inv_rot(extract64(i, 44, 4)) << 60;

    return o;
}

static uint64_t pauth_computepac_architected(uint64_t data, uint64_t modifier,
                                             ARMPACKey key, bool isqarma3)
{
    static const uint64_t RC[5] = {
        0x0000000000000000ull,
        0x13198A2E03707344ull,
        0xA4093822299F31D0ull,
        0x082EFA98EC4E6C89ull,
        0x452821E638D01377ull,
    };
    const uint64_t alpha = 0xC0AC29B7C97C50DDull;
    int iterations = isqarma3 ? 2 : 4;
    /*
     * Note that in the ARM pseudocode, key0 contains bits <127:64>
     * and key1 contains bits <63:0> of the 128-bit key.
     */
    uint64_t key0 = key.hi, key1 = key.lo;
    uint64_t workingval, runningmod, roundkey, modk0;
    int i;

    modk0 = (key0 << 63) | ((key0 >> 1) ^ (key0 >> 63));
    runningmod = modifier;
    workingval = data ^ key0;

    for (i = 0; i <= iterations; ++i) {
        roundkey = key1 ^ runningmod;
        workingval ^= roundkey;
        workingval ^= RC[i];
        if (i > 0) {
            workingval = pac_cell_shuffle(workingval);
            workingval = pac_mult(workingval);
        }
        if (isqarma3) {
            workingval = pac_sub1(workingval);
        } else {
            workingval = pac_sub(workingval);
        }
        runningmod = tweak_shuffle(runningmod);
    }
    roundkey = modk0 ^ runningmod;
    workingval ^= roundkey;
    workingval = pac_cell_shuffle(workingval);
    workingval = pac_mult(workingval);
    if (isqarma3) {
        workingval = pac_sub1(workingval);
    } else {
        workingval = pac_sub(workingval);
    }
    workingval = pac_cell_shuffle(workingval);
    workingval = pac_mult(workingval);
    workingval ^= key1;
    workingval = pac_cell_inv_shuffle(workingval);
    if (isqarma3) {
        workingval = pac_sub1(workingval);
    } else {
        workingval = pac_inv_sub(workingval);
    }
    workingval = pac_mult(workingval);
    workingval = pac_cell_inv_shuffle(workingval);
    workingval ^= key0;
    workingval ^= runningmod;
    for (i = 0; i <= iterations; ++i) {
        if (isqarma3) {
            workingval = pac_sub1(workingval);
        } else {
            workingval = pac_inv_sub(workingval);
        }
        if (i < iterations) {
            workingval = pac_mult(workingval);
            workingval = pac_cell_inv_shuffle(workingval);
        }
        runningmod = tweak_inv_shuffle(runningmod);
        roundkey = key1 ^ runningmod;
        workingval ^= RC[iterations - i];
        workingval ^= roundkey;
        workingval ^= alpha;
    }
    workingval ^= modk0;

    return workingval;
}

static uint64_t compute_pac(const CPUArchState *a, uint64_t ptr, uint64_t modifier, unsigned key)
{
    ARMPACKey k = a->pac_keys[key];
    if (cpu_isar_feature(aa64_pauth_impdef, a)) {
        return qemu_xxhash64_4(ptr, modifier, k.lo, k.hi);
    }
    return pauth_computepac_architected(ptr, modifier, k, false);
}

/* EL0 and EL1 share a stage-1 address regime. Address bit 55 selects
 * the range even when a PAC occupies bits above it. */
static uint64_t pac_mask(const CPUArchState *a, uint64_t ptr, bool data, unsigned *top)
{
    bool upper = extract64(ptr, 55, 1);
    bool tbi = extract64(a->tcr, upper ? 38 : 37, 1) &&
               (data || !extract64(a->tcr, upper ? 52 : 51, 1));
    unsigned tsz = extract64(a->tcr, upper ? 16 : 0, 6);
    tsz = MIN(MAX(tsz, 16), 39);
    *top = tbi ? 56 : 64;
    return MAKE_64BIT_MASK(64 - tsz, *top - (64 - tsz));
}

static uint64_t pac_strip(uint64_t ptr, uint64_t mask)
{
    return ptr & BIT_ULL(55) ? ptr | mask : ptr & ~mask;
}

uint64_t a64_pac_pointer(CPUState *cpu, uint64_t ptr, uint64_t modifier, unsigned key, bool auth)
{
    CPUArchState *a = cpu_env(cpu);
    if (!(a->sctlr & a64_pac_enable_bit(key))) {
        return ptr;
    }
    unsigned top;
    uint64_t mask = pac_mask(a, ptr, key >= A64_APDA, &top);
    uint64_t ext = auth ? ptr & BIT_ULL(55) : ptr & BIT_ULL(top - 1);
    uint64_t original = ext ? ptr | mask : ptr & ~mask;
    uint64_t signature = compute_pac(a, original, modifier, key);
    uint64_t signed_bits = mask & ~BIT_ULL(55);
    uint64_t result = ptr ^ (signature & signed_bits);
    if (auth && cpu_isar_feature(aa64_fpaccombine, a) && ((result ^ original) & signed_bits)) {
        /* FEAT_FPACCOMBINE faults for both AUT and combined operations. */
#ifdef CONFIG_USER_ONLY
        cpu_user_fault(cpu, SIGILL, (LinuxUserFault){
            .address = cpu_env(cpu)->pc, .code = ILL_ILLOPN, .trap = (0x1cU << 26) | (1U << 25) | key,
        });
#else
        aarch64_exception(cpu, 0x1c, key, 0);
#endif
    }
    return (result & signed_bits) | (original & ~signed_bits);
}

static bool pac_reg(DisasContext *ctx, unsigned rd, unsigned key, uint64_t mod, bool auth)
{
    CPUArchState *a = cpu_env(ctx->cpu);
    if (!dc_isar_feature(aa64_pauth, ctx)) {
        return false;
    }
    putreg(a, rd, a64_pac_pointer(ctx->cpu, reg(a, rd), mod, key, auth), 64);
    return true;
}

#define PAC_REG(name, key, auth) \
    TRANS(name, (!p->z || p->rn == 31) && pac_reg(ctx, p->rd, key, \
                p->z ? 0 : reg_sp(cpu_env(ctx->cpu), p->rn), auth))

PAC_REG(PACIA, A64_APIA, false)
PAC_REG(PACIB, A64_APIB, false)
PAC_REG(PACDA, A64_APDA, false)
PAC_REG(PACDB, A64_APDB, false)
PAC_REG(AUTIA, A64_APIA, true)
PAC_REG(AUTIB, A64_APIB, true)
PAC_REG(AUTDA, A64_APDA, true)
PAC_REG(AUTDB, A64_APDB, true)

TRANS(PACIA1716, pac_reg(ctx, 17, A64_APIA, reg(cpu_env(ctx->cpu), 16), false))
TRANS(PACIB1716, pac_reg(ctx, 17, A64_APIB, reg(cpu_env(ctx->cpu), 16), false))
TRANS(AUTIA1716, pac_reg(ctx, 17, A64_APIA, reg(cpu_env(ctx->cpu), 16), true))
TRANS(AUTIB1716, pac_reg(ctx, 17, A64_APIB, reg(cpu_env(ctx->cpu), 16), true))
TRANS(PACIAZ, pac_reg(ctx, 30, A64_APIA, 0, false))
TRANS(PACIBZ, pac_reg(ctx, 30, A64_APIB, 0, false))
TRANS(AUTIAZ, pac_reg(ctx, 30, A64_APIA, 0, true))
TRANS(AUTIBZ, pac_reg(ctx, 30, A64_APIB, 0, true))
TRANS(PACIASP, pac_reg(ctx, 30, A64_APIA, reg_sp(cpu_env(ctx->cpu), 31), false))
TRANS(PACIBSP, pac_reg(ctx, 30, A64_APIB, reg_sp(cpu_env(ctx->cpu), 31), false))
TRANS(AUTIASP, pac_reg(ctx, 30, A64_APIA, reg_sp(cpu_env(ctx->cpu), 31), true))
TRANS(AUTIBSP, pac_reg(ctx, 30, A64_APIB, reg_sp(cpu_env(ctx->cpu), 31), true))

static bool strip_reg(DisasContext *ctx, unsigned rd, bool data)
{
    CPUArchState *a = cpu_env(ctx->cpu);
    if (!dc_isar_feature(aa64_pauth, ctx)) {
        return false;
    }
    unsigned top;
    uint64_t ptr = reg(a, rd);
    putreg(a, rd, pac_strip(ptr, pac_mask(a, ptr, data, &top)), 64);
    return true;
}

TRANS(XPACI, strip_reg(ctx, p->rd, false))
TRANS(XPACD, strip_reg(ctx, p->rd, true))
TRANS(XPACLRI, strip_reg(ctx, 30, false))

A64_HANDLER(PACGA)
{
    CPUArchState *a = cpu_env(ctx->cpu);
    if (!dc_isar_feature(aa64_pauth, ctx)) {
        return false;
    }
    uint64_t code = compute_pac(a, reg(a, p->rn), reg_sp(a, p->rm), A64_APGA);
    putreg(a, p->rd, code & UINT64_C(0xffffffff00000000), 64);
    return true;
}

static bool pac_branch(DisasContext *ctx, unsigned rn, uint64_t mod, unsigned key, bool link, bool ret)
{
    CPUState *cpu = ctx->cpu;
    if (!dc_isar_feature(aa64_pauth, ctx)) {
        return false;
    }
    uint64_t dest = a64_pac_pointer(cpu, reg(cpu_env(cpu), rn), mod, key, true);
    if (link || ret) {
        a64_gcs_branch(ctx, link ? ctx->next_pc : dest, link);
    }
    if (!ret) {
        a64_branch_btype(ctx, rn, link);
    }
    if (link) {
        putreg(cpu_env(cpu), 30, ctx->next_pc, 64);
    }
    ctx->next_pc = INTERP_USER_ONLY ? aarch64_untag_user(dest) : dest;
    return true;
}

TRANS(BRAZ, pac_branch(ctx, p->rn, 0, p->m, false, false))
TRANS(BLRAZ, pac_branch(ctx, p->rn, 0, p->m, true, false))
TRANS(BRA, pac_branch(ctx, p->rn, reg_sp(cpu_env(ctx->cpu), p->rm), p->m, false, false))
TRANS(BLRA, pac_branch(ctx, p->rn, reg_sp(cpu_env(ctx->cpu), p->rm), p->m, true, false))
TRANS(RETA, pac_branch(ctx, 30, reg_sp(cpu_env(ctx->cpu), 31), p->m, false, true))

A64_HANDLER(LDRA)
{
    CPUState *cpu = ctx->cpu;
    CPUArchState *a = cpu_env(cpu);
    if (!dc_isar_feature(aa64_pauth, ctx)) {
        return false;
    }
    a64_check_sp(cpu, p->rn);
    uint64_t addr = a64_pac_pointer(cpu, reg_sp(a, p->rn), 0, A64_APDA + p->m, true) + p->imm;
    uint64_t value = cpu_ld(cpu, INTERP_USER_ONLY ? aarch64_untag_user(addr) : addr, 8);
    putreg(a, p->rt, value, 64);
    if (p->w) {
        putreg_sp(a, p->rn, addr, 64);
    }
    return true;
}
