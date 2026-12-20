/*
 *
 * Copyright (c) 2020 T-Head Semiconductor Co., Ltd. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License,
 * version 2 or later, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "vector-dispatch.h"

static inline bool is_overlapped(const int8_t astart, int8_t asize,
                                 const int8_t bstart, int8_t bsize)
{
    const int8_t aend = astart + asize;
    const int8_t bend = bstart + bsize;

    return MAX(aend, bend) - MIN(astart, bstart) < asize + bsize;
}

static bool require_rvv(const RVVConfig *s)
{
    return s->mstatus_vs != EXT_STATUS_DISABLED;
}

static bool require_rvf(const RVVConfig *s)
{
    if (s->mstatus_fs == EXT_STATUS_DISABLED) {
        return false;
    }

    switch (s->sew) {
    case MO_16:
        return s->altfmt ? s->cfg_ptr->ext_zvfbfa : s->cfg_ptr->ext_zvfh;
    case MO_32:
        return s->cfg_ptr->ext_zve32f;
    case MO_64:
        return s->cfg_ptr->ext_zve64d;
    default:
        return false;
    }
}

static bool require_rvfmin(const RVVConfig *s)
{
    if (s->mstatus_fs == EXT_STATUS_DISABLED) {
        return false;
    }

    switch (s->sew) {
    case MO_16:
        return s->altfmt ? s->cfg_ptr->ext_zvfbfa : s->cfg_ptr->ext_zvfhmin;
    case MO_32:
        return s->cfg_ptr->ext_zve32f;
    default:
        return false;
    }
}

static bool require_scale_rvf(const RVVConfig *s)
{
    if (s->mstatus_fs == EXT_STATUS_DISABLED) {
        return false;
    }

    switch (s->sew) {
    case MO_8:
        return s->altfmt ? s->cfg_ptr->ext_zvfbfa : s->cfg_ptr->ext_zvfh;
    case MO_16:
        return s->cfg_ptr->ext_zve32f;
    case MO_32:
        return s->cfg_ptr->ext_zve64d;
    default:
        return false;
    }
}

static bool require_scale_rvfmin(const RVVConfig *s)
{
    if (s->mstatus_fs == EXT_STATUS_DISABLED) {
        return false;
    }

    switch (s->sew) {
    case MO_16:
        return s->cfg_ptr->ext_zve32f;
    case MO_32:
        return s->cfg_ptr->ext_zve64d;
    default:
        return false;
    }
}

static bool require_vm(int vm, int vd)
{
    return (vm != 0 || vd != 0);
}

static bool require_nf(int vd, int nf, int lmul)
{
    int size = nf << MAX(lmul, 0);
    return size <= 8 && vd + size <= 32;
}

static bool require_align(const int8_t val, const int8_t lmul)
{
    return lmul <= 0 || extract32(val, 0, lmul) == 0;
}

static bool require_noover(const int8_t dst, const int8_t dst_lmul,
                           const int8_t src, const int8_t src_lmul)
{
    int8_t dst_size = dst_lmul <= 0 ? 1 : 1 << dst_lmul;
    int8_t src_size = src_lmul <= 0 ? 1 : 1 << src_lmul;

    /* Destination EEW is greater than the source EEW, check rule 3. */
    if (dst_size > src_size) {
        if (dst < src &&
            src_lmul >= 0 &&
            is_overlapped(dst, dst_size, src, src_size) &&
            !is_overlapped(dst, dst_size, src + src_size, src_size)) {
            return true;
        }
    }

    return !is_overlapped(dst, dst_size, src, src_size);
}

static bool vext_check_inputs(const RVVConfig *s, int vs1, int eew1,
                              int vs2, int eew2, int vm)
{
    int emul1 = eew1 - s->sew + s->lmul;
    int emul2 = eew2 - s->sew + s->lmul;

    /* The mask and the data operands each have their own element width. */
    return require_vm(vm, vs1) && require_vm(vm, vs2) &&
           (eew1 == eew2 || !is_overlapped(vs1, 1 << MAX(emul1, 0),
                                           vs2, 1 << MAX(emul2, 0)));
}

static bool vext_check_store(const RVVConfig *s, int vd, int nf, uint8_t eew)
{
    int8_t emul = eew - s->sew + s->lmul;
    return (emul >= -3 && emul <= 3) &&
           require_align(vd, emul) &&
           require_nf(vd, nf, emul);
}

static bool vext_check_load(const RVVConfig *s, int vd, int nf, int vm,
                            uint8_t eew)
{
    return vext_check_store(s, vd, nf, eew) && require_vm(vm, vd);
}

static bool vext_check_st_index(const RVVConfig *s, int vd, int vs2, int nf,
                                uint8_t eew)
{
    int8_t emul = eew - s->sew + s->lmul;
    bool ret = (emul >= -3 && emul <= 3) &&
               require_align(vs2, emul) &&
               require_align(vd, s->lmul) &&
               require_nf(vd, nf, s->lmul);

    return ret;
}

static bool vext_check_ld_index(const RVVConfig *s, int vd, int vs2,
                                int nf, int vm, uint8_t eew)
{
    int8_t seg_vd;
    int8_t emul = eew - s->sew + s->lmul;
    bool ret = vext_check_st_index(s, vd, vs2, nf, eew) &&
               require_vm(vm, vd);

    /* Each segment register group has to follow overlap rules. */
    for (int i = 0; i < nf; ++i) {
        seg_vd = vd + (1 << MAX(s->lmul, 0)) * i;

        if (eew > s->sew) {
            if (seg_vd != vs2) {
                ret &= require_noover(seg_vd, s->lmul, vs2, emul);
            }
        } else if (eew < s->sew) {
            ret &= require_noover(seg_vd, s->lmul, vs2, emul);
        }

        /*
         * Destination vector register groups cannot overlap
         * the source vector register (vs2) group for
         * indexed segment load instructions.
         */
        if (nf > 1) {
            ret &= !is_overlapped(seg_vd, 1 << MAX(s->lmul, 0),
                                  vs2, 1 << MAX(emul, 0));
        }
    }
    return ret;
}

static bool vext_check_ss(const RVVConfig *s, int vd, int vs, int vm)
{
    return require_vm(vm, vd) &&
           require_vm(vm, vs) &&
           require_align(vd, s->lmul) &&
           require_align(vs, s->lmul);
}

static bool vext_check_sss(const RVVConfig *s, int vd, int vs1, int vs2, int vm)
{
    return vext_check_ss(s, vd, vs2, vm) &&
           require_vm(vm, vs1) &&
           require_align(vs1, s->lmul);
}

static bool vext_check_ms(const RVVConfig *s, int vd, int vs)
{
    bool ret = require_align(vs, s->lmul);
    if (vd != vs) {
        ret &= require_noover(vd, 0, vs, s->lmul);
    }
    return ret;
}

static bool vext_check_mss(const RVVConfig *s, int vd, int vs1, int vs2)
{
    bool ret = vext_check_ms(s, vd, vs2) &&
               require_align(vs1, s->lmul);
    if (vd != vs1) {
        ret &= require_noover(vd, 0, vs1, s->lmul);
    }
    return ret;
}

static bool vext_wide_check_common(const RVVConfig *s, int vd, int vm)
{
    return (s->lmul <= 2) &&
           (s->sew < MO_64) &&
           ((s->sew + 1) <= (s->cfg_ptr->elen >> 4)) &&
           require_align(vd, s->lmul + 1) &&
           require_vm(vm, vd);
}

static bool vext_narrow_check_common(const RVVConfig *s, int vd, int vs2,
                                     int vm)
{
    return (s->lmul <= 2) &&
           (s->sew < MO_64) &&
           ((s->sew + 1) <= (s->cfg_ptr->elen >> 4)) &&
           require_align(vs2, s->lmul + 1) &&
           require_align(vd, s->lmul) &&
           require_vm(vm, vd);
}

static bool vext_check_ds(const RVVConfig *s, int vd, int vs, int vm)
{
    return vext_wide_check_common(s, vd, vm) &&
           require_vm(vm, vs) &&
           require_align(vs, s->lmul) &&
           require_noover(vd, s->lmul + 1, vs, s->lmul);
}

static bool vext_check_dd(const RVVConfig *s, int vd, int vs, int vm)
{
    return vext_wide_check_common(s, vd, vm) &&
           require_vm(vm, vs) &&
           require_align(vs, s->lmul + 1);
}

static bool vext_check_dss(const RVVConfig *s, int vd, int vs1, int vs2, int vm)
{
    return vext_check_ds(s, vd, vs2, vm) &&
           require_vm(vm, vs1) &&
           require_align(vs1, s->lmul) &&
           require_noover(vd, s->lmul + 1, vs1, s->lmul);
}

static bool vext_check_dds(const RVVConfig *s, int vd, int vs1, int vs2, int vm)
{
    return vext_check_ds(s, vd, vs1, vm) &&
           vext_check_inputs(s, vs1, s->sew, vs2, s->sew + 1, vm) &&
           require_align(vs2, s->lmul + 1);
}

static bool vext_check_sd(const RVVConfig *s, int vd, int vs, int vm)
{
    bool ret = vext_narrow_check_common(s, vd, vs, vm) && require_vm(vm, vs);
    if (vd != vs) {
        ret &= require_noover(vd, s->lmul, vs, s->lmul + 1);
    }
    return ret;
}

static bool vext_check_sds(const RVVConfig *s, int vd, int vs1, int vs2, int vm)
{
    return vext_check_sd(s, vd, vs2, vm) &&
           vext_check_inputs(s, vs1, s->sew, vs2, s->sew + 1, vm) &&
           require_align(vs1, s->lmul);
}

static bool vext_check_reduction(const RVVConfig *s, int vs2)
{
    return require_align(vs2, s->lmul) && s->vstart_eq_zero;
}

static bool vext_check_slide(const RVVConfig *s, int vd, int vs2,
                             int vm, bool is_over)
{
    bool ret = require_align(vs2, s->lmul) &&
               require_align(vd, s->lmul) &&
               require_vm(vm, vd) && require_vm(vm, vs2);
    if (is_over) {
        ret &= (vd != vs2);
    }
    return ret;
}

static bool vext_check_isa_ill(const RVVConfig *s)
{
    return !s->vill;
}

static bool ld_us_check(const RVVConfig *s, const RVVOperands *a, uint8_t eew)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_load(s, a->rd, a->nf, a->vm, eew);
}

static bool st_us_check(const RVVConfig *s, const RVVOperands *a, uint8_t eew)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_store(s, a->rd, a->nf, eew);
}

static bool ld_us_mask_check(const RVVConfig *s, const RVVOperands *a, uint8_t eew)
{
    /* EMUL = 1, NFIELDS = 1 */
    return require_rvv(s) && vext_check_isa_ill(s);
}

static bool st_us_mask_check(const RVVConfig *s, const RVVOperands *a, uint8_t eew)
{
    /* EMUL = 1, NFIELDS = 1 */
    return require_rvv(s) && vext_check_isa_ill(s);
}

static bool ld_stride_check(const RVVConfig *s, const RVVOperands *a, uint8_t eew)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_load(s, a->rd, a->nf, a->vm, eew);
}

static bool st_stride_check(const RVVConfig *s, const RVVOperands *a, uint8_t eew)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_store(s, a->rd, a->nf, eew);
}

static bool ld_index_check(const RVVConfig *s, const RVVOperands *a, uint8_t eew)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_ld_index(s, a->rd, a->rs2, a->nf, a->vm, eew) &&
           require_vm(a->vm, a->rs2);
}

static bool st_index_check(const RVVConfig *s, const RVVOperands *a, uint8_t eew)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_st_index(s, a->rd, a->rs2, a->nf, eew) &&
           vext_check_inputs(s, a->rd, s->sew, a->rs2, eew, a->vm);
}

static bool opivv_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_sss(s, a->rd, a->rs1, a->rs2, a->vm);
}

static bool opivx_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_ss(s, a->rd, a->rs2, a->vm);
}

static bool opivv_widen_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_dss(s, a->rd, a->rs1, a->rs2, a->vm);
}

static bool opivx_widen_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_ds(s, a->rd, a->rs2, a->vm);
}

static bool opiwv_widen_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_dds(s, a->rd, a->rs1, a->rs2, a->vm);
}

static bool opiwx_widen_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_dd(s, a->rd, a->rs2, a->vm);
}

static bool opivv_vadc_check(const RVVConfig *s, const RVVOperands *a)
{
    /* v0 supplies carry bits, and is also allowed as a data source. */
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           (a->rd != 0) &&
           vext_check_sss(s, a->rd, a->rs1, a->rs2, 1);
}

static bool opivv_vmadc_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_mss(s, a->rd, a->rs1, a->rs2);
}

static bool opivx_vadc_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           (a->rd != 0) &&
           vext_check_ss(s, a->rd, a->rs2, 1);
}

static bool opivx_vmadc_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_ms(s, a->rd, a->rs2);
}

static bool opiwv_narrow_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_sds(s, a->rd, a->rs1, a->rs2, a->vm);
}

static bool opiwx_narrow_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_sd(s, a->rd, a->rs2, a->vm);
}

static bool opivv_cmp_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_mss(s, a->rd, a->rs1, a->rs2);
}

static bool opivx_cmp_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_ms(s, a->rd, a->rs2);
}

static bool opfvv_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           require_rvf(s) &&
           vext_check_isa_ill(s) &&
           vext_check_sss(s, a->rd, a->rs1, a->rs2, a->vm);
}

static bool opfvf_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           require_rvf(s) &&
           vext_check_isa_ill(s) &&
           vext_check_ss(s, a->rd, a->rs2, a->vm);
}

static bool opfvv_widen_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           require_rvf(s) &&
           require_scale_rvf(s) &&
           vext_check_isa_ill(s) &&
           vext_check_dss(s, a->rd, a->rs1, a->rs2, a->vm);
}

static bool opfvf_widen_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           require_rvf(s) &&
           require_scale_rvf(s) &&
           vext_check_isa_ill(s) &&
           vext_check_ds(s, a->rd, a->rs2, a->vm);
}

static bool opfwv_widen_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           require_rvf(s) &&
           require_scale_rvf(s) &&
           vext_check_isa_ill(s) &&
           vext_check_dds(s, a->rd, a->rs1, a->rs2, a->vm);
}

static bool opfwf_widen_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           require_rvf(s) &&
           require_scale_rvf(s) &&
           vext_check_isa_ill(s) &&
           vext_check_dd(s, a->rd, a->rs2, a->vm);
}

static bool opfv_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           require_rvf(s) &&
           vext_check_isa_ill(s) &&
           /* OPFV instructions ignore vs1 check */
           vext_check_ss(s, a->rd, a->rs2, a->vm);
}

static bool opfvv_cmp_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           require_rvf(s) &&
           vext_check_isa_ill(s) &&
           vext_check_mss(s, a->rd, a->rs1, a->rs2);
}

static bool opfvf_cmp_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           require_rvf(s) &&
           vext_check_isa_ill(s) &&
           vext_check_ms(s, a->rd, a->rs2);
}

static bool opfv_widen_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_ds(s, a->rd, a->rs2, a->vm);
}

static bool opxfv_widen_check(const RVVConfig *s, const RVVOperands *a)
{
    return opfv_widen_check(s, a) &&
           require_rvf(s);
}

static bool opffv_widen_check(const RVVConfig *s, const RVVOperands *a)
{
    return opfv_widen_check(s, a) &&
           require_rvfmin(s) &&
           require_scale_rvfmin(s);
}

static bool opfxv_widen_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           require_scale_rvf(s) &&
           vext_check_isa_ill(s) &&
           /* OPFV widening instructions ignore vs1 check */
           vext_check_ds(s, a->rd, a->rs2, a->vm);
}

static bool opfv_narrow_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           /* OPFV narrowing instructions ignore vs1 check */
           vext_check_sd(s, a->rd, a->rs2, a->vm);
}

static bool opfxv_narrow_check(const RVVConfig *s, const RVVOperands *a)
{
    return opfv_narrow_check(s, a) &&
           require_rvf(s) &&
           (s->sew != MO_64);
}

static bool opffv_narrow_check(const RVVConfig *s, const RVVOperands *a)
{
    return opfv_narrow_check(s, a) &&
           require_rvfmin(s) &&
           require_scale_rvfmin(s);
}

static bool opffv_rod_narrow_check(const RVVConfig *s, const RVVOperands *a)
{
    return opfv_narrow_check(s, a) &&
           require_rvf(s) &&
           require_scale_rvf(s);
}

static bool vclmul_vx_check(const RVVConfig *s, const RVVOperands *a)
{
    return s->cfg_ptr->ext_zvbc && s->sew == MO_64 && opivx_check(s, a);
}

static bool vclmul_vv_check(const RVVConfig *s, const RVVOperands *a)
{
    return s->cfg_ptr->ext_zvbc && s->sew == MO_64 && opivv_check(s, a);
}

static bool vector_group_check(const RVVConfig *s, unsigned bytes)
{
    unsigned group_bytes = s->cfg_ptr->vlenb << MAX(s->lmul, 0);
    group_bytes >>= MAX(-s->lmul, 0);
    return require_rvv(s) && vext_check_isa_ill(s) && group_bytes >= bytes;
}

static bool zvkg_check(const RVVConfig *s)
{
    return s->cfg_ptr->ext_zvkg && s->sew == MO_32 && vector_group_check(s, 16);
}

static bool vaes_check(const RVVConfig *s, const RVVOperands *a)
{
    return s->cfg_ptr->ext_zvkned && s->sew == MO_32 && vector_group_check(s, 16) &&
           require_align(a->rd, s->lmul);
}

static bool vaes_vv_check(const RVVConfig *s, const RVVOperands *a)
{
    return vaes_check(s, a) && require_align(a->rs2, s->lmul);
}

static bool crypto_noover_broadcast(const RVVConfig *s, const RVVOperands *a)
{
    return !is_overlapped(a->rd, 1 << MAX(s->lmul, 0), a->rs2, 1);
}

static bool vaes_vs_check(const RVVConfig *s, const RVVOperands *a)
{
    return vaes_check(s, a) && crypto_noover_broadcast(s, a);
}

static bool vsm4_check(const RVVConfig *s, const RVVOperands *a)
{
    return s->cfg_ptr->ext_zvksed && s->sew == MO_32 && vector_group_check(s, 16) &&
           require_align(a->rd, s->lmul);
}

static bool vsm4_vv_check(const RVVConfig *s, const RVVOperands *a)
{
    return vsm4_check(s, a) && require_align(a->rs2, s->lmul);
}

static bool vsm4_vs_check(const RVVConfig *s, const RVVOperands *a)
{
    return vsm4_check(s, a) && crypto_noover_broadcast(s, a);
}

static bool vsha_check(const RVVConfig *s, const RVVOperands *a)
{
    bool sha256 = s->sew == MO_32 && (s->cfg_ptr->ext_zvknha || s->cfg_ptr->ext_zvknhb);
    bool sha512 = s->sew == MO_64 && s->cfg_ptr->ext_zvknhb;

    return (sha256 || sha512) && vector_group_check(s, sha512 ? 32 : 16) &&
           opivv_check(s, a) &&
           require_noover(a->rd, s->lmul, a->rs1, s->lmul) &&
           require_noover(a->rd, s->lmul, a->rs2, s->lmul);
}

static bool vsm3_check(const RVVConfig *s, const RVVOperands *a)
{
    return s->cfg_ptr->ext_zvksh && s->sew == MO_32 && vector_group_check(s, 32) &&
           opivx_check(s, a) && require_noover(a->rd, s->lmul, a->rs2, s->lmul);
}

static bool bf16_narrow_check(const RVVConfig *s, const RVVOperands *a)
{
    return s->cfg_ptr->ext_zvfbfmin && s->mstatus_fs && s->sew == MO_16 &&
           opfv_narrow_check(s, a) && require_vm(a->vm, a->rs2);
}

static bool bf16_widen_check(const RVVConfig *s, const RVVOperands *a)
{
    return s->cfg_ptr->ext_zvfbfmin && s->mstatus_fs && s->sew == MO_16 &&
           opfv_widen_check(s, a) && require_vm(a->vm, a->rs2);
}

static bool accum_widen_src_check(const RVVConfig *s, const RVVOperands *a, unsigned src)
{
    return vext_check_inputs(s, a->rd, s->sew + 1, src, s->sew, a->vm);
}

static bool opivv_accumulate_widen_check(const RVVConfig *s, const RVVOperands *a)
{
    return opivv_widen_check(s, a) &&
           accum_widen_src_check(s, a, a->rs1) &&
           accum_widen_src_check(s, a, a->rs2);
}

static bool opivx_accumulate_widen_check(const RVVConfig *s, const RVVOperands *a)
{
    return opivx_widen_check(s, a) && accum_widen_src_check(s, a, a->rs2);
}

static bool opfvv_accumulate_widen_check(const RVVConfig *s, const RVVOperands *a)
{
    return opfvv_widen_check(s, a) &&
           accum_widen_src_check(s, a, a->rs1) &&
           accum_widen_src_check(s, a, a->rs2);
}

static bool opfvf_accumulate_widen_check(const RVVConfig *s, const RVVOperands *a)
{
    return opfvf_widen_check(s, a) && accum_widen_src_check(s, a, a->rs2);
}

static bool bf16_wmacc_vf_check(const RVVConfig *s, const RVVOperands *a)
{
    return s->cfg_ptr->ext_zvfbfwma && s->mstatus_fs && s->sew == MO_16 &&
           opfv_widen_check(s, a) && accum_widen_src_check(s, a, a->rs2);
}

static bool bf16_wmacc_vv_check(const RVVConfig *s, const RVVOperands *a)
{
    return bf16_wmacc_vf_check(s, a) &&
           vext_check_dss(s, a->rd, a->rs1, a->rs2, a->vm) &&
           accum_widen_src_check(s, a, a->rs1);
}

static bool vabd_vx_check(const RVVConfig *s, const RVVOperands *a)
{
    return s->cfg_ptr->ext_zvabd && s->sew <= MO_64 &&
           (s->sew != MO_64 || s->cfg_ptr->ext_zve64x) &&
           opivx_check(s, a);
}

static bool vabd_vv_check(const RVVConfig *s, const RVVOperands *a)
{
    return vabd_vx_check(s, a) && require_align(a->rs1, s->lmul) &&
           require_vm(a->vm, a->rs1);
}

static bool vwabd_vx_check(const RVVConfig *s, const RVVOperands *a)
{
    return s->cfg_ptr->ext_zvabd && s->sew <= MO_16 && opivx_widen_check(s, a) &&
           accum_widen_src_check(s, a, a->rs2);
}

static bool vwabd_vv_check(const RVVConfig *s, const RVVOperands *a)
{
    return vwabd_vx_check(s, a) && require_align(a->rs1, s->lmul) &&
           accum_widen_src_check(s, a, a->rs1);
}

static bool opxfv_narrow_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           require_scale_rvf(s) &&
           vext_check_isa_ill(s) &&
           /* OPFV narrowing instructions ignore vs1 check */
           vext_check_sd(s, a->rd, a->rs2, a->vm);
}

static bool reduction_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           require_vm(a->vm, a->rs1) && require_vm(a->vm, a->rs2) &&
           vext_check_reduction(s, a->rs2);
}

static bool reduction_widen_check(const RVVConfig *s, const RVVOperands *a)
{
    return reduction_check(s, a) && (s->sew < MO_64) &&
           !is_overlapped(a->rs1, 1, a->rs2, 1 << MAX(s->lmul, 0)) &&
           ((s->sew + 1) <= (s->cfg_ptr->elen >> 4));
}

static bool freduction_check(const RVVConfig *s, const RVVOperands *a)
{
    return reduction_check(s, a) &&
           require_rvf(s);
}

static bool freduction_widen_check(const RVVConfig *s, const RVVOperands *a)
{
    return reduction_widen_check(s, a) &&
           require_rvf(s) &&
           require_scale_rvf(s);
}

static bool slideup_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_slide(s, a->rd, a->rs2, a->vm, true);
}

static bool slidedown_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           vext_check_slide(s, a->rd, a->rs2, a->vm, false);
}

static bool fslideup_check(const RVVConfig *s, const RVVOperands *a)
{
    return slideup_check(s, a) &&
           require_rvf(s);
}

static bool fslidedown_check(const RVVConfig *s, const RVVOperands *a)
{
    return slidedown_check(s, a) &&
           require_rvf(s);
}

static bool vrgather_vv_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           require_align(a->rd, s->lmul) &&
           require_align(a->rs1, s->lmul) &&
           require_align(a->rs2, s->lmul) &&
           (a->rd != a->rs2 && a->rd != a->rs1) &&
           require_vm(a->vm, a->rd) &&
           require_vm(a->vm, a->rs1) && require_vm(a->vm, a->rs2);
}

static bool vrgatherei16_vv_check(const RVVConfig *s, const RVVOperands *a)
{
    int8_t emul = MO_16 - s->sew + s->lmul;
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           (emul >= -3 && emul <= 3) &&
           vext_check_inputs(s, a->rs1, MO_16, a->rs2, s->sew, a->vm) &&
           require_align(a->rd, s->lmul) &&
           require_align(a->rs1, emul) &&
           require_align(a->rs2, s->lmul) &&
           (a->rd != a->rs2 && a->rd != a->rs1) &&
           !is_overlapped(a->rd, 1 << MAX(s->lmul, 0),
                          a->rs1, 1 << MAX(emul, 0)) &&
           !is_overlapped(a->rd, 1 << MAX(s->lmul, 0),
                          a->rs2, 1 << MAX(s->lmul, 0)) &&
           require_vm(a->vm, a->rd);
}

static bool vrgather_vx_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           require_align(a->rd, s->lmul) &&
           require_align(a->rs2, s->lmul) &&
           (a->rd != a->rs2) &&
           require_vm(a->vm, a->rd) && require_vm(a->vm, a->rs2);
}

static bool vcompress_vm_check(const RVVConfig *s, const RVVOperands *a)
{
    return require_rvv(s) &&
           vext_check_isa_ill(s) &&
           require_align(a->rd, s->lmul) &&
           require_align(a->rs2, s->lmul) &&
           (a->rd != a->rs2) &&
           !is_overlapped(a->rd, 1 << MAX(s->lmul, 0), a->rs1, 1) &&
           s->vstart_eq_zero;
}

static bool int_ext_check(const RVVConfig *s, const RVVOperands *a, uint8_t div)
{
    uint8_t from = (s->sew + 3) - div;
    bool ret = require_rvv(s) &&
               (from >= 3 && from <= 8) &&
               (a->rd != a->rs2) &&
               require_align(a->rd, s->lmul) &&
               require_align(a->rs2, s->lmul - div) &&
               require_vm(a->vm, a->rd) && require_vm(a->vm, a->rs2) &&
               require_noover(a->rd, s->lmul, a->rs2, s->lmul - div);
    return ret;
}

bool rvv_check(RVVOpcode op, const RVVConfig *s, const RVVOperands *a)
{
    switch (op) {
#define VECTOR(name, check, ...) case RVV_OP_##name: return (check);
#include "vector-table.c.inc"
#undef VECTOR
    }
    return false;
}
