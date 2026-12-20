#include "qemu/osdep.h"
#include "insns.h"
#include "internals.h"
#include "fpu/softfloat.h"

/* bit0(signaling/quiet) bit1(lt) bit2(eq) bit3(un) bit4(neq) */
uint32_t loongarch_fcmp_flags(int cond) {
    uint32_t flags = 0;

    if (cond & 0x1) {
        flags |= FCMP_LT;
    }
    if (cond & 0x2) {
        flags |= FCMP_EQ;
    }
    if (cond & 0x4) {
        flags |= FCMP_UN;
    }
    if (cond & 0x8) {
        flags |= FCMP_GT | FCMP_LT;
    }
    return flags;
}

static bool gen_fff(CPULoongArchState* env, arg_fff* restrict a,
                    uint64_t (*func)(CPULoongArchState*, uint64_t, uint64_t)) {
    int64_t src1 = get_fpr(env, a->fj);
    int64_t src2 = get_fpr(env, a->fk);
    int64_t dest = func(env, src1, src2);
    set_fpr(env, a->fd, dest);
    return true;
}
bool trans_fadd_s(CPULoongArchState* env, arg_fadd_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_fff(env, a, helper_fadd_s);
}
bool trans_fadd_d(CPULoongArchState* env, arg_fadd_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_fff(env, a, helper_fadd_d);
}
bool trans_fsub_s(CPULoongArchState* env, arg_fadd_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_fff(env, a, helper_fsub_s);
}
bool trans_fsub_d(CPULoongArchState* env, arg_fadd_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_fff(env, a, helper_fsub_d);
}
bool trans_fmul_s(CPULoongArchState* env, arg_fadd_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_fff(env, a, helper_fmul_s);
}
bool trans_fmul_d(CPULoongArchState* env, arg_fadd_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_fff(env, a, helper_fmul_d);
}
bool trans_fdiv_s(CPULoongArchState* env, arg_fadd_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_fff(env, a, helper_fdiv_s);
}
bool trans_fdiv_d(CPULoongArchState* env, arg_fadd_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_fff(env, a, helper_fdiv_d);
}
bool trans_fmax_s(CPULoongArchState* env, arg_fmax_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_fff(env, a, helper_fmax_s);
}
bool trans_fmax_d(CPULoongArchState* env, arg_fmax_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_fff(env, a, helper_fmax_d);
}
bool trans_fmin_s(CPULoongArchState* env, arg_fmin_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_fff(env, a, helper_fmin_s);
}
bool trans_fmin_d(CPULoongArchState* env, arg_fmin_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_fff(env, a, helper_fmin_d);
}
bool trans_fmaxa_s(CPULoongArchState* env, arg_fmaxa_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_fff(env, a, helper_fmaxa_s);
}
bool trans_fmaxa_d(CPULoongArchState* env, arg_fmaxa_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_fff(env, a, helper_fmaxa_d);
}
bool trans_fmina_s(CPULoongArchState* env, arg_fmina_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_fff(env, a, helper_fmina_s);
}
bool trans_fmina_d(CPULoongArchState* env, arg_fmina_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_fff(env, a, helper_fmina_d);
}
bool trans_fscaleb_s(CPULoongArchState* env, arg_fscaleb_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_fff(env, a, helper_fscaleb_s);
}
bool trans_fscaleb_d(CPULoongArchState* env, arg_fscaleb_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_fff(env, a, helper_fscaleb_d);
}

static bool gen_ffff(CPULoongArchState* env, arg_ffff* restrict a,
                     uint64_t (*func)(CPULoongArchState*, uint64_t, uint64_t, uint64_t,
                                      uint32_t),
                     uint32_t flag) {
    int64_t src1 = get_fpr(env, a->fj);
    int64_t src2 = get_fpr(env, a->fk);
    int64_t src3 = get_fpr(env, a->fa);
    int64_t dest = func(env, src1, src2, src3, flag);
    set_fpr(env, a->fd, dest);
    return true;
}
bool trans_fmadd_s(CPULoongArchState* env, arg_fmadd_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ffff(env, a, helper_fmuladd_s, 0);
}
bool trans_fmadd_d(CPULoongArchState* env, arg_fmadd_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ffff(env, a, helper_fmuladd_d, 0);
}
bool trans_fmsub_s(CPULoongArchState* env, arg_fmsub_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ffff(env, a, helper_fmuladd_s, float_muladd_negate_c);
}
bool trans_fmsub_d(CPULoongArchState* env, arg_fmsub_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ffff(env, a, helper_fmuladd_d, float_muladd_negate_c);
}
bool trans_fnmadd_s(CPULoongArchState* env, arg_fnmadd_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ffff(env, a, helper_fmuladd_s, float_muladd_negate_result);
}
bool trans_fnmadd_d(CPULoongArchState* env, arg_fnmadd_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ffff(env, a, helper_fmuladd_d, float_muladd_negate_result);
}
bool trans_fnmsub_s(CPULoongArchState* env, arg_fnmsub_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ffff(env, a, helper_fmuladd_s, float_muladd_negate_c | float_muladd_negate_result);
}
bool trans_fnmsub_d(CPULoongArchState* env, arg_fnmsub_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ffff(env, a, helper_fmuladd_d, float_muladd_negate_c | float_muladd_negate_result);
}

bool trans_fabs_s(CPULoongArchState* env, arg_fabs_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    int64_t src = get_fpr(env, a->fj);
    int64_t dest = nanbox_word(src & MAKE_64BIT_MASK(0, 31));
    set_fpr(env, a->fd, dest);
    return true;
}
bool trans_fabs_d(CPULoongArchState* env, arg_fabs_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    int64_t src = get_fpr(env, a->fj);
    int64_t dest = src & MAKE_64BIT_MASK(0, 63);
    set_fpr(env, a->fd, dest);
    return true;
}
bool trans_fneg_s(CPULoongArchState* env, arg_fneg_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    int64_t src = get_fpr(env, a->fj);
    int64_t dest = nanbox_word(src ^ 0x80000000ULL);
    set_fpr(env, a->fd, dest);
    return true;
}
bool trans_fneg_d(CPULoongArchState* env, arg_fneg_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    int64_t src = get_fpr(env, a->fj);
    int64_t dest = src ^ 0x8000000000000000ULL;
    set_fpr(env, a->fd, dest);
    return true;
}
static bool gen_ff(CPULoongArchState* env, arg_ff* restrict a,
                   uint64_t (*func)(CPULoongArchState*, uint64_t)) {
    int64_t src1 = get_fpr(env, a->fj);
    int64_t dest = func(env, src1);
    set_fpr(env, a->fd, dest);
    return true;
}
bool trans_fsqrt_s(CPULoongArchState* env, arg_fsqrt_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_fsqrt_s);
}
bool trans_fsqrt_d(CPULoongArchState* env, arg_fsqrt_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_fsqrt_d);
}
bool trans_frecip_s(CPULoongArchState* env, arg_frecip_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_frecip_s);
}
bool trans_frecip_d(CPULoongArchState* env, arg_frecip_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_frecip_d);
}
bool trans_frsqrt_s(CPULoongArchState* env, arg_frsqrt_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_frsqrt_s);
}
bool trans_frsqrt_d(CPULoongArchState* env, arg_frsqrt_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_frsqrt_d);
}
bool trans_flogb_s(CPULoongArchState* env, arg_flogb_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_flogb_s);
}
bool trans_flogb_d(CPULoongArchState* env, arg_flogb_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_flogb_d);
}
bool trans_fclass_s(CPULoongArchState* env, arg_fclass_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_fclass_s);
}
bool trans_fclass_d(CPULoongArchState* env, arg_fclass_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_fclass_d);
}
bool trans_fcvt_s_d(CPULoongArchState* env, arg_fcvt_s_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_fcvt_s_d);
}
bool trans_fcvt_d_s(CPULoongArchState* env, arg_fcvt_d_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_fcvt_d_s);
}
bool trans_ftintrm_w_s(CPULoongArchState* env, arg_ftintrm_w_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ftintrm_w_s);
}
bool trans_ftintrm_w_d(CPULoongArchState* env, arg_ftintrm_w_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ftintrm_w_d);
}
bool trans_ftintrm_l_s(CPULoongArchState* env, arg_ftintrm_l_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ftintrm_l_s);
}
bool trans_ftintrm_l_d(CPULoongArchState* env, arg_ftintrm_l_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ftintrm_l_d);
}
bool trans_ftintrp_w_s(CPULoongArchState* env, arg_ftintrp_w_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ftintrp_w_s);
}
bool trans_ftintrp_w_d(CPULoongArchState* env, arg_ftintrp_w_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ftintrp_w_d);
}
bool trans_ftintrp_l_s(CPULoongArchState* env, arg_ftintrp_l_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ftintrp_l_s);
}
bool trans_ftintrp_l_d(CPULoongArchState* env, arg_ftintrp_l_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ftintrp_l_d);
}
bool trans_ftintrz_w_s(CPULoongArchState* env, arg_ftintrz_w_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ftintrz_w_s);
}
bool trans_ftintrz_w_d(CPULoongArchState* env, arg_ftintrz_w_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ftintrz_w_d);
}
bool trans_ftintrz_l_s(CPULoongArchState* env, arg_ftintrz_l_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ftintrz_l_s);
}
bool trans_ftintrz_l_d(CPULoongArchState* env, arg_ftintrz_l_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ftintrz_l_d);
}
bool trans_ftintrne_w_s(CPULoongArchState* env, arg_ftintrne_w_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ftintrne_w_s);
}
bool trans_ftintrne_w_d(CPULoongArchState* env, arg_ftintrne_w_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ftintrne_w_d);
}
bool trans_ftintrne_l_s(CPULoongArchState* env, arg_ftintrne_l_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ftintrne_l_s);
}
bool trans_ftintrne_l_d(CPULoongArchState* env, arg_ftintrne_l_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ftintrne_l_d);
}
bool trans_ftint_w_s(CPULoongArchState* env, arg_ftint_w_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ftint_w_s);
}
bool trans_ftint_w_d(CPULoongArchState* env, arg_ftint_w_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ftint_w_d);
}
bool trans_ftint_l_s(CPULoongArchState* env, arg_ftint_l_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ftint_l_s);
}
bool trans_ftint_l_d(CPULoongArchState* env, arg_ftint_l_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ftint_l_d);
}
bool trans_ffint_s_w(CPULoongArchState* env, arg_ffint_s_w* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ffint_s_w);
}
bool trans_ffint_s_l(CPULoongArchState* env, arg_ffint_s_l* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ffint_s_l);
}
bool trans_ffint_d_w(CPULoongArchState* env, arg_ffint_d_w* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ffint_d_w);
}
bool trans_ffint_d_l(CPULoongArchState* env, arg_ffint_d_l* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_ffint_d_l);
}
bool trans_frint_s(CPULoongArchState* env, arg_frint_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_frint_s);
}
bool trans_frint_d(CPULoongArchState* env, arg_frint_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return gen_ff(env, a, helper_frint_d);
}
bool trans_fcopysign_s(CPULoongArchState* env, arg_fcopysign_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    int64_t src1 = get_fpr(env, a->fj);
    int64_t src2 = get_fpr(env, a->fk);
    int64_t dest = deposit64(src2, 0, 31, src1);
    set_fpr(env, a->fd, dest);
    return true;
}
bool trans_fcopysign_d(CPULoongArchState* env, arg_fcopysign_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    int64_t src1 = get_fpr(env, a->fj);
    int64_t src2 = get_fpr(env, a->fk);
    int64_t dest = deposit64(src2, 0, 63, src1);
    set_fpr(env, a->fd, dest);
    return true;
}
bool trans_fcmp_cond_s(CPULoongArchState* env, arg_fcmp_cond_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    int64_t src1 = get_fpr(env, a->fj);
    int64_t src2 = get_fpr(env, a->fk);
    uint32_t flags = loongarch_fcmp_flags(a->fcond >> 1);
    int r = (a->fcond & 1) ? helper_fcmp_s_s(env, src1, src2, flags)
                           : helper_fcmp_c_s(env, src1, src2, flags);
    set_fcc(env, a->cd, r);
    return true;
}
bool trans_fcmp_cond_d(CPULoongArchState* env, arg_fcmp_cond_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    int64_t src1 = get_fpr(env, a->fj);
    int64_t src2 = get_fpr(env, a->fk);
    uint32_t flags = loongarch_fcmp_flags(a->fcond >> 1);
    int r = (a->fcond & 1) ? helper_fcmp_s_d(env, src1, src2, flags)
                           : helper_fcmp_c_d(env, src1, src2, flags);
    set_fcc(env, a->cd, r);
    return true;
}
bool trans_fmov_s(CPULoongArchState* env, arg_fmov_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    set_fpr(env, a->fd, nanbox_word(get_fpr(env, a->fj)));
    return true;
}
bool trans_fmov_d(CPULoongArchState* env, arg_fmov_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    set_fpr(env, a->fd, get_fpr(env, a->fj));
    return true;
}
bool trans_fsel(CPULoongArchState* env, arg_fsel* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    int64_t src1 = get_fpr(env, a->fj);
    int64_t src2 = get_fpr(env, a->fk);
    int64_t dest = get_fcc(env, a->ca) == 0 ? src1 : src2;
    set_fpr(env, a->fd, dest);
    return true;
}
bool trans_movgr2fr_w(CPULoongArchState* env, arg_movgr2fr_w* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    set_fpr(env, a->fd, deposit64(get_fpr(env, a->fd), 0, 32, RJ));
    return true;
}
bool trans_movgr2fr_d(CPULoongArchState* env, arg_movgr2fr_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    set_fpr(env, a->fd, RJ);
    return true;
}
bool trans_movgr2frh_w(CPULoongArchState* env, arg_movgr2frh_w* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    set_fpr(env, a->fd, (RJ << 32) | (get_fpr(env, a->fd) & 0x00000000ffffffff));
    return true;
}
bool trans_movfr2gr_s(CPULoongArchState* env, arg_movfr2gr_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    WRITE_RD((int64_t)(int32_t)get_fpr(env, a->fj));
    return true;
}
bool trans_movfr2gr_d(CPULoongArchState* env, arg_movfr2gr_d* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    int64_t src = get_fpr(env, a->fj);
    int64_t dest = src;
    WRITE_RD(dest);
    return true;
}
bool trans_movfrh2gr_s(CPULoongArchState* env, arg_movfrh2gr_s* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    WRITE_RD(sext32((uint64_t)get_fpr(env, a->fj) >> 32));
    return true;
}

static const uint32_t fcsr_mask[4] = {UINT32_MAX, FCSR0_M1, FCSR0_M2, FCSR0_M3};
bool trans_movgr2fcsr(CPULoongArchState* env, arg_movgr2fcsr* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    if (a->fcsrd >= ARRAY_SIZE(fcsr_mask)) {
        return false;
    }
    uint32_t mask = fcsr_mask[a->fcsrd];
    env->fcsr0 = (env->fcsr0 & ~mask) | ((uint32_t)RJ & mask);

    if (mask & FCSR0_M3) {
        helper_set_rounding_mode(env);
    }
    return true;
}
bool trans_movfcsr2gr(CPULoongArchState* env, arg_movfcsr2gr* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    if (a->fcsrs >= ARRAY_SIZE(fcsr_mask)) {
        return false;
    }
    WRITE_RD(env->fcsr0 & fcsr_mask[a->fcsrs]);
    return true;
}
bool trans_movfr2cf(CPULoongArchState* env, arg_movfr2cf* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    set_fcc(env, a->cd, get_fpr(env, a->fj) & 1);
    return true;
}
bool trans_movcf2fr(CPULoongArchState* env, arg_movcf2fr* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    set_fpr(env, a->fd, get_fcc(env, a->cj) & 1);
    return true;
}
bool trans_movgr2cf(CPULoongArchState* env, arg_movgr2cf* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    set_fcc(env, a->cd, RJ & 1);
    return true;
}
bool trans_movcf2gr(CPULoongArchState* env, arg_movcf2gr* restrict a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    WRITE_RD(get_fcc(env, a->cj) & 1);
    return true;
}
