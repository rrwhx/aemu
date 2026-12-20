#include "qemu/osdep.h"
#include "insns.h"
#include "internals.h"
#include "fpu/softfloat.h"
#include "tcg/tcg-gvec-desc.h"

#include <stdalign.h>

#define VD vreg(env, a->vd)
#define VJ vreg(env, a->vj)
#define VK vreg(env, a->vk)
#define VA vreg(env, a->va)

#define SAFE_DIV_MOD(numerator, denominator, op) \
    ((denominator) == 0 ? 0 : (__int128)(numerator)op(denominator))

/* Bind vector width at decode time. Permissions are checked on every
 * execution, including replay. The decoder supplies the operand types. */
#define TRANS_VECTOR(insn, bytes, execute)                                \
    bool trans_##insn(CPULoongArchState* env, arg_##insn* restrict a) {   \
        return loongarch_begin_fpu(env, bytes) && execute(env, a, bytes); \
    }

#define TRANS_VECTOR_PAIR(op) \
    TRANS_VECTOR(op, 16, op)  \
    TRANS_VECTOR(x##op, 32, op)

/* Helpers take the SIMD descriptor after their explicit operands. */
#define VECTOR_HELPER(insn, bytes, helper, ...)                         \
    bool trans_##insn(CPULoongArchState* env, arg_##insn* restrict a) { \
        if (!loongarch_begin_fpu(env, bytes)) {                         \
            return false;                                               \
        }                                                               \
        helper_##helper(__VA_ARGS__, simd_desc(bytes, bytes, 0));       \
        return true;                                                    \
    }

#define VECTOR_HELPER_PAIR(op, helper, ...)    \
    VECTOR_HELPER(op, 16, helper, __VA_ARGS__) \
    VECTOR_HELPER(x##op, 32, helper, __VA_ARGS__)

static inline bool vadd_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = VJ->B[i] + VK->B[i];
    }
    return true;
}

static inline bool vadd_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] = VJ->H[i] + VK->H[i];
    }
    return true;
}

static inline bool vadd_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] = VJ->W[i] + VK->W[i];
    }
    return true;
}

static inline bool vadd_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = VJ->D[i] + VK->D[i];
    }
    return true;
}

TRANS_VECTOR_PAIR(vadd_b)
TRANS_VECTOR_PAIR(vadd_h)
TRANS_VECTOR_PAIR(vadd_w)
TRANS_VECTOR_PAIR(vadd_d)

bool trans_vadd_q(CPULoongArchState* env, arg_vadd_q* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    VD->Q[0] = VJ->Q[0] + VK->Q[0];
    return true;
}

static inline bool vsub_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = VJ->B[i] - VK->B[i];
    }
    return true;
}

static inline bool vsub_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] = VJ->H[i] - VK->H[i];
    }
    return true;
}

static inline bool vsub_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] = VJ->W[i] - VK->W[i];
    }
    return true;
}

static inline bool vsub_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = VJ->D[i] - VK->D[i];
    }
    return true;
}

TRANS_VECTOR_PAIR(vsub_b)
TRANS_VECTOR_PAIR(vsub_h)
TRANS_VECTOR_PAIR(vsub_w)
TRANS_VECTOR_PAIR(vsub_d)

bool trans_vsub_q(CPULoongArchState* env, arg_vsub_q* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    VD->Q[0] = VJ->Q[0] - VK->Q[0];
    return true;
}

static inline bool vaddi_bu(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = VJ->B[i] + a->imm;
    }
    return true;
}

static inline bool vaddi_hu(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] = VJ->H[i] + a->imm;
    }
    return true;
}

static inline bool vaddi_wu(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] = VJ->W[i] + a->imm;
    }
    return true;
}

static inline bool vaddi_du(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = VJ->D[i] + a->imm;
    }
    return true;
}

TRANS_VECTOR_PAIR(vaddi_bu)
TRANS_VECTOR_PAIR(vaddi_hu)
TRANS_VECTOR_PAIR(vaddi_wu)
TRANS_VECTOR_PAIR(vaddi_du)

static inline bool vsubi_bu(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = VJ->B[i] - a->imm;
    }
    return true;
}

static inline bool vsubi_hu(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] = VJ->H[i] - a->imm;
    }
    return true;
}

static inline bool vsubi_wu(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] = VJ->W[i] - a->imm;
    }
    return true;
}

static inline bool vsubi_du(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = VJ->D[i] - a->imm;
    }
    return true;
}

TRANS_VECTOR_PAIR(vsubi_bu)
TRANS_VECTOR_PAIR(vsubi_hu)
TRANS_VECTOR_PAIR(vsubi_wu)
TRANS_VECTOR_PAIR(vsubi_du)

static inline bool vneg_b(CPULoongArchState* env, arg_vv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = -VJ->B[i];
    }
    return true;
}

static inline bool vneg_h(CPULoongArchState* env, arg_vv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] = -VJ->H[i];
    }
    return true;
}

static inline bool vneg_w(CPULoongArchState* env, arg_vv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] = -VJ->W[i];
    }
    return true;
}

static inline bool vneg_d(CPULoongArchState* env, arg_vv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = -VJ->D[i];
    }
    return true;
}

TRANS_VECTOR_PAIR(vneg_b)
TRANS_VECTOR_PAIR(vneg_h)
TRANS_VECTOR_PAIR(vneg_w)
TRANS_VECTOR_PAIR(vneg_d)

VECTOR_HELPER_PAIR(vsadd_b, gvec_ssadd8, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsadd_h, gvec_ssadd16, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsadd_w, gvec_ssadd32, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsadd_d, gvec_ssadd64, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsadd_bu, gvec_usadd8, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsadd_hu, gvec_usadd16, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsadd_wu, gvec_usadd32, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsadd_du, gvec_usadd64, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssub_b, gvec_sssub8, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssub_h, gvec_sssub16, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssub_w, gvec_sssub32, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssub_d, gvec_sssub64, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssub_bu, gvec_ussub8, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssub_hu, gvec_ussub16, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssub_wu, gvec_ussub32, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssub_du, gvec_ussub64, VD, VJ, VK)
VECTOR_HELPER_PAIR(vhaddw_h_b, vhaddw_h_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vhaddw_w_h, vhaddw_w_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vhaddw_d_w, vhaddw_d_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vhaddw_q_d, vhaddw_q_d, VD, VJ, VK)
VECTOR_HELPER_PAIR(vhaddw_hu_bu, vhaddw_hu_bu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vhaddw_wu_hu, vhaddw_wu_hu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vhaddw_du_wu, vhaddw_du_wu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vhaddw_qu_du, vhaddw_qu_du, VD, VJ, VK)
VECTOR_HELPER_PAIR(vhsubw_h_b, vhsubw_h_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vhsubw_w_h, vhsubw_w_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vhsubw_d_w, vhsubw_d_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vhsubw_q_d, vhsubw_q_d, VD, VJ, VK)
VECTOR_HELPER_PAIR(vhsubw_hu_bu, vhsubw_hu_bu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vhsubw_wu_hu, vhsubw_wu_hu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vhsubw_du_wu, vhsubw_du_wu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vhsubw_qu_du, vhsubw_qu_du, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwev_h_b, vaddwev_h_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwev_w_h, vaddwev_w_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwev_d_w, vaddwev_d_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwev_q_d, vaddwev_q_d, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwod_h_b, vaddwod_h_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwod_w_h, vaddwod_w_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwod_d_w, vaddwod_d_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwod_q_d, vaddwod_q_d, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsubwev_h_b, vsubwev_h_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsubwev_w_h, vsubwev_w_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsubwev_d_w, vsubwev_d_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsubwev_q_d, vsubwev_q_d, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsubwod_h_b, vsubwod_h_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsubwod_w_h, vsubwod_w_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsubwod_d_w, vsubwod_d_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsubwod_q_d, vsubwod_q_d, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwev_h_bu, vaddwev_h_bu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwev_w_hu, vaddwev_w_hu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwev_d_wu, vaddwev_d_wu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwev_q_du, vaddwev_q_du, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwod_h_bu, vaddwod_h_bu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwod_w_hu, vaddwod_w_hu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwod_d_wu, vaddwod_d_wu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwod_q_du, vaddwod_q_du, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsubwev_h_bu, vsubwev_h_bu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsubwev_w_hu, vsubwev_w_hu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsubwev_d_wu, vsubwev_d_wu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsubwev_q_du, vsubwev_q_du, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsubwod_h_bu, vsubwod_h_bu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsubwod_w_hu, vsubwod_w_hu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsubwod_d_wu, vsubwod_d_wu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsubwod_q_du, vsubwod_q_du, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwev_h_bu_b, vaddwev_h_bu_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwev_w_hu_h, vaddwev_w_hu_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwev_d_wu_w, vaddwev_d_wu_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwev_q_du_d, vaddwev_q_du_d, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwod_h_bu_b, vaddwod_h_bu_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwod_w_hu_h, vaddwod_w_hu_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwod_d_wu_w, vaddwod_d_wu_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vaddwod_q_du_d, vaddwod_q_du_d, VD, VJ, VK)

#define DO_VAVG(a, b) ((a >> 1) + (b >> 1) + (a & b & 1))
#define DO_VAVGR(a, b) ((a >> 1) + (b >> 1) + ((a | b) & 1))

static inline bool vavg_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = DO_VAVG(VJ->B[i], VK->B[i]);
    }
    return true;
}

static inline bool vavg_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] = DO_VAVG(VJ->H[i], VK->H[i]);
    }
    return true;
}

static inline bool vavg_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] = DO_VAVG(VJ->W[i], VK->W[i]);
    }
    return true;
}

static inline bool vavg_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = DO_VAVG(VJ->D[i], VK->D[i]);
    }
    return true;
}

TRANS_VECTOR_PAIR(vavg_b)
TRANS_VECTOR_PAIR(vavg_h)
TRANS_VECTOR_PAIR(vavg_w)
TRANS_VECTOR_PAIR(vavg_d)

static inline bool vavg_bu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] =
            DO_VAVG(VJ->UB[i], VK->UB[i]);
    }
    return true;
}

static inline bool vavg_hu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] =
            DO_VAVG(VJ->UH[i], VK->UH[i]);
    }
    return true;
}

static inline bool vavg_wu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] =
            DO_VAVG(VJ->UW[i], VK->UW[i]);
    }
    return true;
}

static inline bool vavg_du(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] =
            DO_VAVG(VJ->UD[i], VK->UD[i]);
    }
    return true;
}

TRANS_VECTOR_PAIR(vavg_bu)
TRANS_VECTOR_PAIR(vavg_hu)
TRANS_VECTOR_PAIR(vavg_wu)
TRANS_VECTOR_PAIR(vavg_du)

static inline bool vavgr_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] =
            DO_VAVGR(VJ->B[i], VK->B[i]);
    }
    return true;
}

static inline bool vavgr_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] =
            DO_VAVGR(VJ->H[i], VK->H[i]);
    }
    return true;
}

static inline bool vavgr_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] =
            DO_VAVGR(VJ->W[i], VK->W[i]);
    }
    return true;
}

static inline bool vavgr_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] =
            DO_VAVGR(VJ->D[i], VK->D[i]);
    }
    return true;
}

TRANS_VECTOR_PAIR(vavgr_b)
TRANS_VECTOR_PAIR(vavgr_h)
TRANS_VECTOR_PAIR(vavgr_w)
TRANS_VECTOR_PAIR(vavgr_d)

static inline bool vavgr_bu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] =
            DO_VAVGR(VJ->UB[i], VK->UB[i]);
    }
    return true;
}

static inline bool vavgr_hu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] =
            DO_VAVGR(VJ->UH[i], VK->UH[i]);
    }
    return true;
}

static inline bool vavgr_wu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] =
            DO_VAVGR(VJ->UW[i], VK->UW[i]);
    }
    return true;
}

static inline bool vavgr_du(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] =
            DO_VAVGR(VJ->UD[i], VK->UD[i]);
    }
    return true;
}

TRANS_VECTOR_PAIR(vavgr_bu)
TRANS_VECTOR_PAIR(vavgr_hu)
TRANS_VECTOR_PAIR(vavgr_wu)
TRANS_VECTOR_PAIR(vavgr_du)

#define DO_VABSD(a, b) ((a > b) ? (a - b) : (b - a))

static inline bool vabsd_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] =
            DO_VABSD(VJ->B[i], VK->B[i]);
    }
    return true;
}

static inline bool vabsd_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] =
            DO_VABSD(VJ->H[i], VK->H[i]);
    }
    return true;
}

static inline bool vabsd_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] =
            DO_VABSD(VJ->W[i], VK->W[i]);
    }
    return true;
}

static inline bool vabsd_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] =
            DO_VABSD(VJ->D[i], VK->D[i]);
    }
    return true;
}

TRANS_VECTOR_PAIR(vabsd_b)
TRANS_VECTOR_PAIR(vabsd_h)
TRANS_VECTOR_PAIR(vabsd_w)
TRANS_VECTOR_PAIR(vabsd_d)

static inline bool vabsd_bu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] =
            DO_VABSD(VJ->UB[i], VK->UB[i]);
    }
    return true;
}

static inline bool vabsd_hu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] =
            DO_VABSD(VJ->UH[i], VK->UH[i]);
    }
    return true;
}

static inline bool vabsd_wu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] =
            DO_VABSD(VJ->UW[i], VK->UW[i]);
    }
    return true;
}

static inline bool vabsd_du(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] =
            DO_VABSD(VJ->UD[i], VK->UD[i]);
    }
    return true;
}

TRANS_VECTOR_PAIR(vabsd_bu)
TRANS_VECTOR_PAIR(vabsd_hu)
TRANS_VECTOR_PAIR(vabsd_wu)
TRANS_VECTOR_PAIR(vabsd_du)

#define DO_VABS(a) ((a < 0) ? (-a) : (a))

static inline bool vadda_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] =
            DO_VABS(VJ->B[i]) + DO_VABS(VK->B[i]);
    }
    return true;
}

static inline bool vadda_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] =
            DO_VABS(VJ->H[i]) + DO_VABS(VK->H[i]);
    }
    return true;
}

static inline bool vadda_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] =
            DO_VABS(VJ->W[i]) + DO_VABS(VK->W[i]);
    }
    return true;
}

static inline bool vadda_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] =
            DO_VABS(VJ->D[i]) + DO_VABS(VK->D[i]);
    }
    return true;
}

TRANS_VECTOR_PAIR(vadda_b)
TRANS_VECTOR_PAIR(vadda_h)
TRANS_VECTOR_PAIR(vadda_w)
TRANS_VECTOR_PAIR(vadda_d)

static inline bool vmax_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = MAX(VJ->B[i], VK->B[i]);
    }
    return true;
}

static inline bool vmax_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] = MAX(VJ->H[i], VK->H[i]);
    }
    return true;
}

static inline bool vmax_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] = MAX(VJ->W[i], VK->W[i]);
    }
    return true;
}

static inline bool vmax_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = MAX(VJ->D[i], VK->D[i]);
    }
    return true;
}

TRANS_VECTOR_PAIR(vmax_b)
TRANS_VECTOR_PAIR(vmax_h)
TRANS_VECTOR_PAIR(vmax_w)
TRANS_VECTOR_PAIR(vmax_d)

static inline bool vmaxi_b(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = MAX(VJ->B[i], a->imm);
    }
    return true;
}

static inline bool vmaxi_h(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] = MAX(VJ->H[i], a->imm);
    }
    return true;
}

static inline bool vmaxi_w(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] = MAX(VJ->W[i], a->imm);
    }
    return true;
}

static inline bool vmaxi_d(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = MAX(VJ->D[i], a->imm);
    }
    return true;
}

TRANS_VECTOR_PAIR(vmaxi_b)
TRANS_VECTOR_PAIR(vmaxi_h)
TRANS_VECTOR_PAIR(vmaxi_w)
TRANS_VECTOR_PAIR(vmaxi_d)

static inline bool vmax_bu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] = MAX(VJ->UB[i], VK->UB[i]);
    }
    return true;
}

static inline bool vmax_hu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] = MAX(VJ->UH[i], VK->UH[i]);
    }
    return true;
}

static inline bool vmax_wu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] = MAX(VJ->UW[i], VK->UW[i]);
    }
    return true;
}

static inline bool vmax_du(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] = MAX(VJ->UD[i], VK->UD[i]);
    }
    return true;
}

TRANS_VECTOR_PAIR(vmax_bu)
TRANS_VECTOR_PAIR(vmax_hu)
TRANS_VECTOR_PAIR(vmax_wu)
TRANS_VECTOR_PAIR(vmax_du)

static inline bool vmaxi_bu(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] = MAX(VJ->UB[i], (uint64_t)a->imm);
    }
    return true;
}

static inline bool vmaxi_hu(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] = MAX(VJ->UH[i], (uint64_t)a->imm);
    }
    return true;
}

static inline bool vmaxi_wu(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] = MAX(VJ->UW[i], (uint64_t)a->imm);
    }
    return true;
}

static inline bool vmaxi_du(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] = MAX(VJ->UD[i], (uint64_t)a->imm);
    }
    return true;
}

TRANS_VECTOR_PAIR(vmaxi_bu)
TRANS_VECTOR_PAIR(vmaxi_hu)
TRANS_VECTOR_PAIR(vmaxi_wu)
TRANS_VECTOR_PAIR(vmaxi_du)

static inline bool vmin_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = MIN(VJ->B[i], VK->B[i]);
    }
    return true;
}

static inline bool vmin_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] = MIN(VJ->H[i], VK->H[i]);
    }
    return true;
}

static inline bool vmin_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] = MIN(VJ->W[i], VK->W[i]);
    }
    return true;
}

static inline bool vmin_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = MIN(VJ->D[i], VK->D[i]);
    }
    return true;
}

TRANS_VECTOR_PAIR(vmin_b)
TRANS_VECTOR_PAIR(vmin_h)
TRANS_VECTOR_PAIR(vmin_w)
TRANS_VECTOR_PAIR(vmin_d)

static inline bool vmini_b(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = MIN(VJ->B[i], a->imm);
    }
    return true;
}

static inline bool vmini_h(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] = MIN(VJ->H[i], a->imm);
    }
    return true;
}

static inline bool vmini_w(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] = MIN(VJ->W[i], a->imm);
    }
    return true;
}

static inline bool vmini_d(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = MIN(VJ->D[i], a->imm);
    }
    return true;
}

TRANS_VECTOR_PAIR(vmini_b)
TRANS_VECTOR_PAIR(vmini_h)
TRANS_VECTOR_PAIR(vmini_w)
TRANS_VECTOR_PAIR(vmini_d)

static inline bool vmin_bu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] = MIN(VJ->UB[i], VK->UB[i]);
    }
    return true;
}

static inline bool vmin_hu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] = MIN(VJ->UH[i], VK->UH[i]);
    }
    return true;
}

static inline bool vmin_wu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] = MIN(VJ->UW[i], VK->UW[i]);
    }
    return true;
}

static inline bool vmin_du(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] = MIN(VJ->UD[i], VK->UD[i]);
    }
    return true;
}

TRANS_VECTOR_PAIR(vmin_bu)
TRANS_VECTOR_PAIR(vmin_hu)
TRANS_VECTOR_PAIR(vmin_wu)
TRANS_VECTOR_PAIR(vmin_du)

static inline bool vmini_bu(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] = MIN(VJ->UB[i], (uint64_t)a->imm);
    }
    return true;
}

static inline bool vmini_hu(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] = MIN(VJ->UH[i], (uint64_t)a->imm);
    }
    return true;
}

static inline bool vmini_wu(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] = MIN(VJ->UW[i], (uint64_t)a->imm);
    }
    return true;
}

static inline bool vmini_du(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] = MIN(VJ->UD[i], (uint64_t)a->imm);
    }
    return true;
}

TRANS_VECTOR_PAIR(vmini_bu)
TRANS_VECTOR_PAIR(vmini_hu)
TRANS_VECTOR_PAIR(vmini_wu)
TRANS_VECTOR_PAIR(vmini_du)

static inline bool vmul_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = (VJ->B[i] * VK->B[i]);
    }
    return true;
}

static inline bool vmul_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] = (VJ->H[i] * VK->H[i]);
    }
    return true;
}

static inline bool vmul_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] = (VJ->W[i] * VK->W[i]);
    }
    return true;
}

static inline bool vmul_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = (VJ->D[i] * VK->D[i]);
    }
    return true;
}

TRANS_VECTOR_PAIR(vmul_b)
TRANS_VECTOR_PAIR(vmul_h)
TRANS_VECTOR_PAIR(vmul_w)
TRANS_VECTOR_PAIR(vmul_d)

VECTOR_HELPER_PAIR(vmuh_b, vmuh_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmuh_bu, vmuh_bu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmuh_d, vmuh_d, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmuh_du, vmuh_du, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmuh_h, vmuh_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmuh_hu, vmuh_hu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmuh_w, vmuh_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmuh_wu, vmuh_wu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmulwev_h_b, vmulwev_h_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmulwev_w_h, vmulwev_w_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmulwev_d_w, vmulwev_d_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmulwod_h_b, vmulwod_h_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmulwod_w_h, vmulwod_w_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmulwod_d_w, vmulwod_d_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmulwev_h_bu, vmulwev_h_bu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmulwev_w_hu, vmulwev_w_hu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmulwev_d_wu, vmulwev_d_wu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmulwod_h_bu, vmulwod_h_bu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmulwod_w_hu, vmulwod_w_hu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmulwod_d_wu, vmulwod_d_wu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmulwev_h_bu_b, vmulwev_h_bu_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmulwev_w_hu_h, vmulwev_w_hu_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmulwev_d_wu_w, vmulwev_d_wu_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmulwod_h_bu_b, vmulwod_h_bu_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmulwod_w_hu_h, vmulwod_w_hu_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmulwod_d_wu_w, vmulwod_d_wu_w, VD, VJ, VK)

/* Each 128-bit group selects one even or odd doubleword. Convert the
 * signed or unsigned source lanes before multiplication. The sum wraps. */
#define WIDEN_MUL(op, odd, lhs, rhs, accumulate)                              \
    static inline bool op(CPULoongArchState* env, arg_vvv* restrict a,        \
                          unsigned bytes) {                                   \
        for (unsigned i = 0; i < bytes / 16; i++) {                           \
            unsigned lane = 2 * i + (odd);                                    \
            __uint128_t product = (__uint128_t)VJ->lhs[lane] * VK->rhs[lane]; \
            VD->Q[i] = (accumulate) ? VD->Q[i] + product : product;           \
        }                                                                     \
        return true;                                                          \
    }                                                                         \
    TRANS_VECTOR_PAIR(op)

WIDEN_MUL(vmulwev_q_d, 0, D, D, false)
WIDEN_MUL(vmulwod_q_d, 1, D, D, false)
WIDEN_MUL(vmulwev_q_du, 0, UD, UD, false)
WIDEN_MUL(vmulwod_q_du, 1, UD, UD, false)
WIDEN_MUL(vmulwev_q_du_d, 0, UD, D, false)
WIDEN_MUL(vmulwod_q_du_d, 1, UD, D, false)

static inline bool vmadd_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] =
            VD->B[i] + (VJ->B[i] * VK->B[i]);
    }
    return true;
}

static inline bool vmadd_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] =
            VD->H[i] + (VJ->H[i] * VK->H[i]);
    }
    return true;
}

static inline bool vmadd_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] =
            VD->W[i] + (VJ->W[i] * VK->W[i]);
    }
    return true;
}

static inline bool vmadd_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] =
            VD->D[i] + (VJ->D[i] * VK->D[i]);
    }
    return true;
}

TRANS_VECTOR_PAIR(vmadd_b)
TRANS_VECTOR_PAIR(vmadd_h)
TRANS_VECTOR_PAIR(vmadd_w)
TRANS_VECTOR_PAIR(vmadd_d)

static inline bool vmsub_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] =
            VD->B[i] - (VJ->B[i] * VK->B[i]);
    }
    return true;
}

static inline bool vmsub_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] =
            VD->H[i] - (VJ->H[i] * VK->H[i]);
    }
    return true;
}

static inline bool vmsub_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] =
            VD->W[i] - (VJ->W[i] * VK->W[i]);
    }
    return true;
}

static inline bool vmsub_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] =
            VD->D[i] - (VJ->D[i] * VK->D[i]);
    }
    return true;
}

TRANS_VECTOR_PAIR(vmsub_b)
TRANS_VECTOR_PAIR(vmsub_h)
TRANS_VECTOR_PAIR(vmsub_w)
TRANS_VECTOR_PAIR(vmsub_d)

VECTOR_HELPER_PAIR(vmaddwev_h_b, vmaddwev_h_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmaddwev_w_h, vmaddwev_w_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmaddwev_d_w, vmaddwev_d_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmaddwod_h_b, vmaddwod_h_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmaddwod_w_h, vmaddwod_w_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmaddwod_d_w, vmaddwod_d_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmaddwev_h_bu, vmaddwev_h_bu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmaddwev_w_hu, vmaddwev_w_hu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmaddwev_d_wu, vmaddwev_d_wu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmaddwod_h_bu, vmaddwod_h_bu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmaddwod_w_hu, vmaddwod_w_hu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmaddwod_d_wu, vmaddwod_d_wu, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmaddwev_h_bu_b, vmaddwev_h_bu_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmaddwev_w_hu_h, vmaddwev_w_hu_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmaddwev_d_wu_w, vmaddwev_d_wu_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmaddwod_h_bu_b, vmaddwod_h_bu_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmaddwod_w_hu_h, vmaddwod_w_hu_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vmaddwod_d_wu_w, vmaddwod_d_wu_w, VD, VJ, VK)

WIDEN_MUL(vmaddwev_q_d, 0, D, D, true)
WIDEN_MUL(vmaddwod_q_d, 1, D, D, true)
WIDEN_MUL(vmaddwev_q_du, 0, UD, UD, true)
WIDEN_MUL(vmaddwod_q_du, 1, UD, UD, true)
WIDEN_MUL(vmaddwev_q_du_d, 0, UD, D, true)
WIDEN_MUL(vmaddwod_q_du_d, 1, UD, D, true)

#undef WIDEN_MUL

static inline bool vdiv_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] =
            SAFE_DIV_MOD(VJ->B[i], VK->B[i], /);
    }
    return true;
}

static inline bool vdiv_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] =
            SAFE_DIV_MOD(VJ->H[i], VK->H[i], /);
    }
    return true;
}

static inline bool vdiv_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] =
            SAFE_DIV_MOD(VJ->W[i], VK->W[i], /);
    }
    return true;
}

static inline bool vdiv_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] =
            SAFE_DIV_MOD(VJ->D[i], VK->D[i], /);
    }
    return true;
}

TRANS_VECTOR_PAIR(vdiv_b)
TRANS_VECTOR_PAIR(vdiv_h)
TRANS_VECTOR_PAIR(vdiv_w)
TRANS_VECTOR_PAIR(vdiv_d)

static inline bool vdiv_bu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] =
            SAFE_DIV_MOD(VJ->UB[i], VK->UB[i], /);
    }
    return true;
}

static inline bool vdiv_hu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] =
            SAFE_DIV_MOD(VJ->UH[i], VK->UH[i], /);
    }
    return true;
}

static inline bool vdiv_wu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] =
            SAFE_DIV_MOD(VJ->UW[i], VK->UW[i], /);
    }
    return true;
}

static inline bool vdiv_du(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] =
            SAFE_DIV_MOD(VJ->UD[i], VK->UD[i], /);
    }
    return true;
}

TRANS_VECTOR_PAIR(vdiv_bu)
TRANS_VECTOR_PAIR(vdiv_hu)
TRANS_VECTOR_PAIR(vdiv_wu)
TRANS_VECTOR_PAIR(vdiv_du)

static inline bool vmod_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] =
            SAFE_DIV_MOD(VJ->B[i], VK->B[i], %);
    }
    return true;
}

static inline bool vmod_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] =
            SAFE_DIV_MOD(VJ->H[i], VK->H[i], %);
    }
    return true;
}

static inline bool vmod_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] =
            SAFE_DIV_MOD(VJ->W[i], VK->W[i], %);
    }
    return true;
}

static inline bool vmod_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] =
            SAFE_DIV_MOD(VJ->D[i], VK->D[i], %);
    }
    return true;
}

TRANS_VECTOR_PAIR(vmod_b)
TRANS_VECTOR_PAIR(vmod_h)
TRANS_VECTOR_PAIR(vmod_w)
TRANS_VECTOR_PAIR(vmod_d)

static inline bool vmod_bu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] =
            SAFE_DIV_MOD(VJ->UB[i], VK->UB[i], %);
    }
    return true;
}

static inline bool vmod_hu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] =
            SAFE_DIV_MOD(VJ->UH[i], VK->UH[i], %);
    }
    return true;
}

static inline bool vmod_wu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] =
            SAFE_DIV_MOD(VJ->UW[i], VK->UW[i], %);
    }
    return true;
}

static inline bool vmod_du(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] =
            SAFE_DIV_MOD(VJ->UD[i], VK->UD[i], %);
    }
    return true;
}

TRANS_VECTOR_PAIR(vmod_bu)
TRANS_VECTOR_PAIR(vmod_hu)
TRANS_VECTOR_PAIR(vmod_wu)
TRANS_VECTOR_PAIR(vmod_du)

static inline uint64_t sat_max(unsigned bits) {
    return bits == 64 ? UINT64_MAX : (UINT64_C(1) << bits) - 1;
}

VECTOR_HELPER_PAIR(vsat_b, vsat_b, VD, VJ, sat_max(a->imm))
VECTOR_HELPER_PAIR(vsat_h, vsat_h, VD, VJ, sat_max(a->imm))
VECTOR_HELPER_PAIR(vsat_w, vsat_w, VD, VJ, sat_max(a->imm))
VECTOR_HELPER_PAIR(vsat_d, vsat_d, VD, VJ, sat_max(a->imm))
VECTOR_HELPER_PAIR(vsat_bu, vsat_bu, VD, VJ, sat_max(a->imm + 1))
VECTOR_HELPER_PAIR(vsat_hu, vsat_hu, VD, VJ, sat_max(a->imm + 1))
VECTOR_HELPER_PAIR(vsat_wu, vsat_wu, VD, VJ, sat_max(a->imm + 1))
VECTOR_HELPER_PAIR(vsat_du, vsat_du, VD, VJ, sat_max(a->imm + 1))

VECTOR_HELPER_PAIR(vexth_h_b, vexth_h_b, VD, VJ)
VECTOR_HELPER_PAIR(vexth_w_h, vexth_w_h, VD, VJ)
VECTOR_HELPER_PAIR(vexth_d_w, vexth_d_w, VD, VJ)
VECTOR_HELPER_PAIR(vexth_q_d, vexth_q_d, VD, VJ)

VECTOR_HELPER_PAIR(vextl_q_d, vextl_q_d, VD, VJ)

VECTOR_HELPER_PAIR(vexth_hu_bu, vexth_hu_bu, VD, VJ)
VECTOR_HELPER_PAIR(vexth_wu_hu, vexth_wu_hu, VD, VJ)
VECTOR_HELPER_PAIR(vexth_du_wu, vexth_du_wu, VD, VJ)
VECTOR_HELPER_PAIR(vexth_qu_du, vexth_qu_du, VD, VJ)

VECTOR_HELPER_PAIR(vextl_qu_du, vextl_qu_du, VD, VJ)

VECTOR_HELPER_PAIR(vsigncov_b, vsigncov_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsigncov_h, vsigncov_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsigncov_w, vsigncov_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsigncov_d, vsigncov_d, VD, VJ, VK)

VECTOR_HELPER_PAIR(vmskltz_b, vmskltz_b, VD, VJ)
VECTOR_HELPER_PAIR(vmskltz_h, vmskltz_h, VD, VJ)
VECTOR_HELPER_PAIR(vmskltz_w, vmskltz_w, VD, VJ)
VECTOR_HELPER_PAIR(vmskltz_d, vmskltz_d, VD, VJ)

bool trans_vmskgez_b(CPULoongArchState* env, arg_vmskgez_b* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    int oprsz = 16;
    uint32_t desc = simd_desc(oprsz, oprsz, 0);
    helper_vmskgez_b(VD, VJ, desc);
    return true;
}

bool trans_vmsknz_b(CPULoongArchState* env, arg_vmsknz_b* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    int oprsz = 16;
    uint32_t desc = simd_desc(oprsz, oprsz, 0);
    helper_vmsknz_b(VD, VJ, desc);
    return true;
}

#define EXPAND_BYTE(bit) ((uint64_t)(bit ? 0xff : 0))

static uint64_t vldi_get_value(DisasContext* env, uint32_t imm) {
    int mode;
    uint64_t data, t;

    /*
     * imm bit [11:8] is mode, mode value is 0-12.
     * other values are invalid.
     */
    mode = (imm >> 8) & 0xf;
    t = imm & 0xff;
    switch (mode) {
    case 0:
        /* data: {2{24'0, imm[7:0]}} */
        data = (t << 32) | t;
        break;
    case 1:
        /* data: {2{16'0, imm[7:0], 8'0}} */
        data = (t << 40) | (t << 8);
        break;
    case 2:
        /* data: {2{8'0, imm[7:0], 16'0}} */
        data = (t << 48) | (t << 16);
        break;
    case 3:
        /* data: {2{imm[7:0], 24'0}} */
        data = (t << 56) | (t << 24);
        break;
    case 4:
        /* data: {4{8'0, imm[7:0]}} */
        data = (t << 48) | (t << 32) | (t << 16) | t;
        break;
    case 5:
        /* data: {4{imm[7:0], 8'0}} */
        data = (t << 56) | (t << 40) | (t << 24) | (t << 8);
        break;
    case 6:
        /* data: {2{16'0, imm[7:0], 8'1}} */
        data = (t << 40) | ((uint64_t)0xff << 32) | (t << 8) | 0xff;
        break;
    case 7:
        /* data: {2{8'0, imm[7:0], 16'1}} */
        data = (t << 48) | ((uint64_t)0xffff << 32) | (t << 16) | 0xffff;
        break;
    case 8:
        /* data: {8{imm[7:0]}} */
        data =
            (t << 56) | (t << 48) | (t << 40) | (t << 32) | (t << 24) | (t << 16) | (t << 8) | t;
        break;
    case 9:
        /* data: {{8{imm[7]}, ..., 8{imm[0]}}} */
        {
            uint64_t b0, b1, b2, b3, b4, b5, b6, b7;
            b0 = t & 0x1;
            b1 = (t & 0x2) >> 1;
            b2 = (t & 0x4) >> 2;
            b3 = (t & 0x8) >> 3;
            b4 = (t & 0x10) >> 4;
            b5 = (t & 0x20) >> 5;
            b6 = (t & 0x40) >> 6;
            b7 = (t & 0x80) >> 7;
            data = (EXPAND_BYTE(b7) << 56) | (EXPAND_BYTE(b6) << 48) | (EXPAND_BYTE(b5) << 40) |
                   (EXPAND_BYTE(b4) << 32) | (EXPAND_BYTE(b3) << 24) | (EXPAND_BYTE(b2) << 16) |
                   (EXPAND_BYTE(b1) << 8) | EXPAND_BYTE(b0);
        }
        break;
    case 10:
        /* data: {2{imm[7], ~imm[6], {5{imm[6]}}, imm[5:0], 19'0}} */
        {
            uint64_t b6, b7;
            uint64_t t0, t1;
            b6 = (imm & 0x40) >> 6;
            b7 = (imm & 0x80) >> 7;
            t0 = (imm & 0x3f);
            t1 = (b7 << 6) | ((1 - b6) << 5) | (uint64_t)(b6 ? 0x1f : 0);
            data = (t1 << 57) | (t0 << 51) | (t1 << 25) | (t0 << 19);
        }
        break;
    case 11:
        /* data: {32'0, imm[7], ~{imm[6]}, 5{imm[6]}, imm[5:0], 19'0} */
        {
            uint64_t b6, b7;
            uint64_t t0, t1;
            b6 = (imm & 0x40) >> 6;
            b7 = (imm & 0x80) >> 7;
            t0 = (imm & 0x3f);
            t1 = (b7 << 6) | ((1 - b6) << 5) | (b6 ? 0x1f : 0);
            data = (t1 << 25) | (t0 << 19);
        }
        break;
    case 12:
        /* data: {imm[7], ~imm[6], 8{imm[6]}, imm[5:0], 48'0} */
        {
            uint64_t b6, b7;
            uint64_t t0, t1;
            b6 = (imm & 0x40) >> 6;
            b7 = (imm & 0x80) >> 7;
            t0 = (imm & 0x3f);
            t1 = (b7 << 9) | ((1 - b6) << 8) | (b6 ? 0xff : 0);
            data = (t1 << 54) | (t0 << 48);
        }
        break;
    default:
        g_assert_not_reached();
    }
    return data;
}

static bool vldi(CPULoongArchState* env, arg_vldi* restrict a, uint32_t vlen) {
    int sel;
    uint64_t value;
    uint32_t ele_cnt = vlen / 8;

    sel = (a->imm >> 12) & 0x1;

    if (sel) {
        if (extract32(a->imm, 8, 4) > 12) {
            return false;
        }
        value = vldi_get_value(env, a->imm);
        for (uint32_t i = 0; i < ele_cnt; i++) {
            VD->UD[i] = value;
        }
    } else {
        value = sextract32(a->imm, 0, 10);
        switch ((a->imm >> 10) & 0x3) {
        case 0:
            for (uint32_t i = 0; i < (ele_cnt * 8); i++) {
                VD->B[i] = value;
            }
            break;
        case 1:
            for (uint32_t i = 0; i < (ele_cnt * 4); i++) {
                VD->H[i] = value;
            }
            break;
        case 2:
            for (uint32_t i = 0; i < (ele_cnt * 2); i++) {
                VD->W[i] = value;
            }
            break;
        case 3:
            for (uint32_t i = 0; i < (ele_cnt * 1); i++) {
                VD->D[i] = value;
            }
            break;
        default:
            g_assert_not_reached();
        }
    }
    return true;
}

TRANS_VECTOR_PAIR(vldi)

static inline bool vand_v(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = VJ->D[i] & VK->D[i];
    }
    return true;
}

static inline bool vor_v(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = VJ->D[i] | VK->D[i];
    }
    return true;
}

static inline bool vxor_v(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = VJ->D[i] ^ VK->D[i];
    }
    return true;
}

static inline bool vnor_v(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = ~(VJ->D[i] | VK->D[i]);
    }
    return true;
}

static inline bool vandn_v(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = (~VJ->D[i]) & VK->D[i];
    }
    return true;
}

static inline bool vorn_v(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = VJ->D[i] | (~VK->D[i]);
    }
    return true;
}

TRANS_VECTOR_PAIR(vand_v)
TRANS_VECTOR_PAIR(vor_v)
TRANS_VECTOR_PAIR(vxor_v)
TRANS_VECTOR_PAIR(vnor_v)
TRANS_VECTOR_PAIR(vandn_v)
TRANS_VECTOR_PAIR(vorn_v)

static inline bool vandi_b(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = VJ->B[i] & a->imm;
    }
    return true;
}

static inline bool vori_b(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = VJ->B[i] | a->imm;
    }
    return true;
}

static inline bool vxori_b(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = VJ->B[i] ^ a->imm;
    }
    return true;
}

static inline bool vnori_b(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = ~(VJ->B[i] | a->imm);
    }
    return true;
}

TRANS_VECTOR_PAIR(vandi_b)
TRANS_VECTOR_PAIR(vori_b)
TRANS_VECTOR_PAIR(vxori_b)
TRANS_VECTOR_PAIR(vnori_b)

static inline bool vsll_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = VJ->B[i] << (VK->B[i] & 0x7);
    }
    return true;
}

static inline bool vsll_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] = VJ->H[i] << (VK->H[i] & 0xf);
    }
    return true;
}

static inline bool vsll_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] = VJ->W[i] << (VK->W[i] & 0x1f);
    }
    return true;
}

static inline bool vsll_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = VJ->D[i] << (VK->D[i] & 0x3f);
    }
    return true;
}

TRANS_VECTOR_PAIR(vsll_b)
TRANS_VECTOR_PAIR(vsll_h)
TRANS_VECTOR_PAIR(vsll_w)
TRANS_VECTOR_PAIR(vsll_d)

static inline bool vslli_b(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = VJ->B[i] << a->imm;
    }
    return true;
}

static inline bool vslli_h(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] = VJ->H[i] << a->imm;
    }
    return true;
}

static inline bool vslli_w(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] = VJ->W[i] << a->imm;
    }
    return true;
}

static inline bool vslli_d(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = VJ->D[i] << a->imm;
    }
    return true;
}

TRANS_VECTOR_PAIR(vslli_b)
TRANS_VECTOR_PAIR(vslli_h)
TRANS_VECTOR_PAIR(vslli_w)
TRANS_VECTOR_PAIR(vslli_d)

static inline bool vsrl_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] =
            VJ->UB[i] >> (VK->B[i] & 0x7);
    }
    return true;
}

static inline bool vsrl_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] =
            VJ->UH[i] >> (VK->H[i] & 0xf);
    }
    return true;
}

static inline bool vsrl_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] =
            VJ->UW[i] >> (VK->W[i] & 0x1f);
    }
    return true;
}

static inline bool vsrl_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] =
            VJ->UD[i] >> (VK->D[i] & 0x3f);
    }
    return true;
}

TRANS_VECTOR_PAIR(vsrl_b)
TRANS_VECTOR_PAIR(vsrl_h)
TRANS_VECTOR_PAIR(vsrl_w)
TRANS_VECTOR_PAIR(vsrl_d)

static inline bool vsrli_b(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] = VJ->UB[i] >> a->imm;
    }
    return true;
}

static inline bool vsrli_h(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] = VJ->UH[i] >> a->imm;
    }
    return true;
}

static inline bool vsrli_w(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] = VJ->UW[i] >> a->imm;
    }
    return true;
}

static inline bool vsrli_d(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] = VJ->UD[i] >> a->imm;
    }
    return true;
}

TRANS_VECTOR_PAIR(vsrli_b)
TRANS_VECTOR_PAIR(vsrli_h)
TRANS_VECTOR_PAIR(vsrli_w)
TRANS_VECTOR_PAIR(vsrli_d)

static inline bool vsra_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] =
            VJ->B[i] >> (VK->B[i] & 0x7);
    }
    return true;
}

static inline bool vsra_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] =
            VJ->H[i] >> (VK->H[i] & 0xf);
    }
    return true;
}

static inline bool vsra_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] =
            VJ->W[i] >> (VK->W[i] & 0x1f);
    }
    return true;
}

static inline bool vsra_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] =
            VJ->D[i] >> (VK->D[i] & 0x3f);
    }
    return true;
}

TRANS_VECTOR_PAIR(vsra_b)
TRANS_VECTOR_PAIR(vsra_h)
TRANS_VECTOR_PAIR(vsra_w)
TRANS_VECTOR_PAIR(vsra_d)

static inline bool vsrai_b(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = VJ->B[i] >> a->imm;
    }
    return true;
}

static inline bool vsrai_h(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] = VJ->H[i] >> a->imm;
    }
    return true;
}

static inline bool vsrai_w(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] = VJ->W[i] >> a->imm;
    }
    return true;
}

static inline bool vsrai_d(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = VJ->D[i] >> a->imm;
    }
    return true;
}

TRANS_VECTOR_PAIR(vsrai_b)
TRANS_VECTOR_PAIR(vsrai_h)
TRANS_VECTOR_PAIR(vsrai_w)
TRANS_VECTOR_PAIR(vsrai_d)

VECTOR_HELPER_PAIR(vrotr_b, gvec_rotr8v, VD, VJ, VK)
VECTOR_HELPER_PAIR(vrotr_h, gvec_rotr16v, VD, VJ, VK)
VECTOR_HELPER_PAIR(vrotr_w, gvec_rotr32v, VD, VJ, VK)
VECTOR_HELPER_PAIR(vrotr_d, gvec_rotr64v, VD, VJ, VK)

#define ROTATE_RIGHT_IMM(op, bits)                                      \
    static inline bool op(CPULoongArchState* env, arg_vv_i* restrict a, \
                          unsigned bytes) {                             \
        uint32_t desc = simd_desc(bytes, bytes, bits - a->imm);         \
        helper_gvec_rotl##bits##i(VD, VJ, desc);                        \
        return true;                                                    \
    }                                                                   \
    TRANS_VECTOR_PAIR(op)

ROTATE_RIGHT_IMM(vrotri_b, 8)
ROTATE_RIGHT_IMM(vrotri_h, 16)
ROTATE_RIGHT_IMM(vrotri_w, 32)
ROTATE_RIGHT_IMM(vrotri_d, 64)

#undef ROTATE_RIGHT_IMM

VECTOR_HELPER_PAIR(vsllwil_h_b, vsllwil_h_b, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsllwil_w_h, vsllwil_w_h, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsllwil_d_w, vsllwil_d_w, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsllwil_hu_bu, vsllwil_hu_bu, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsllwil_wu_hu, vsllwil_wu_hu, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsllwil_du_wu, vsllwil_du_wu, VD, VJ, a->imm)

VECTOR_HELPER_PAIR(vsrlr_b, vsrlr_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsrlr_h, vsrlr_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsrlr_w, vsrlr_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsrlr_d, vsrlr_d, VD, VJ, VK)

VECTOR_HELPER_PAIR(vsrlri_b, vsrlri_b, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsrlri_h, vsrlri_h, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsrlri_w, vsrlri_w, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsrlri_d, vsrlri_d, VD, VJ, a->imm)

VECTOR_HELPER_PAIR(vsrar_b, vsrar_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsrar_h, vsrar_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsrar_w, vsrar_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsrar_d, vsrar_d, VD, VJ, VK)

VECTOR_HELPER_PAIR(vsrari_b, vsrari_b, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsrari_h, vsrari_h, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsrari_w, vsrari_w, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsrari_d, vsrari_d, VD, VJ, a->imm)

VECTOR_HELPER_PAIR(vsrln_b_h, vsrln_b_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsrln_h_w, vsrln_h_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsrln_w_d, vsrln_w_d, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsran_b_h, vsran_b_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsran_h_w, vsran_h_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsran_w_d, vsran_w_d, VD, VJ, VK)

VECTOR_HELPER_PAIR(vsrlni_b_h, vsrlni_b_h, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsrlni_h_w, vsrlni_h_w, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsrlni_w_d, vsrlni_w_d, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsrlni_d_q, vsrlni_d_q, VD, VJ, a->imm)

VECTOR_HELPER_PAIR(vsrani_b_h, vsrani_b_h, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsrani_h_w, vsrani_h_w, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsrani_w_d, vsrani_w_d, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsrani_d_q, vsrani_d_q, VD, VJ, a->imm)

VECTOR_HELPER_PAIR(vsrlrn_b_h, vsrlrn_b_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsrlrn_h_w, vsrlrn_h_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsrlrn_w_d, vsrlrn_w_d, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsrarn_b_h, vsrarn_b_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsrarn_h_w, vsrarn_h_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vsrarn_w_d, vsrarn_w_d, VD, VJ, VK)

VECTOR_HELPER_PAIR(vsrlrni_b_h, vsrlrni_b_h, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsrlrni_h_w, vsrlrni_h_w, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsrlrni_w_d, vsrlrni_w_d, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsrlrni_d_q, vsrlrni_d_q, VD, VJ, a->imm)

VECTOR_HELPER_PAIR(vsrarni_b_h, vsrarni_b_h, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsrarni_h_w, vsrarni_h_w, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsrarni_w_d, vsrarni_w_d, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vsrarni_d_q, vsrarni_d_q, VD, VJ, a->imm)

VECTOR_HELPER_PAIR(vssrln_b_h, vssrln_b_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssrln_h_w, vssrln_h_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssrln_w_d, vssrln_w_d, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssran_b_h, vssran_b_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssran_h_w, vssran_h_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssran_w_d, vssran_w_d, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssrln_bu_h, vssrln_bu_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssrln_hu_w, vssrln_hu_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssrln_wu_d, vssrln_wu_d, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssran_bu_h, vssran_bu_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssran_hu_w, vssran_hu_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssran_wu_d, vssran_wu_d, VD, VJ, VK)

VECTOR_HELPER_PAIR(vssrlni_b_h, vssrlni_b_h, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrlni_h_w, vssrlni_h_w, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrlni_w_d, vssrlni_w_d, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrlni_d_q, vssrlni_d_q, VD, VJ, a->imm)

VECTOR_HELPER_PAIR(vssrani_b_h, vssrani_b_h, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrani_h_w, vssrani_h_w, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrani_w_d, vssrani_w_d, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrani_d_q, vssrani_d_q, VD, VJ, a->imm)

VECTOR_HELPER_PAIR(vssrlni_bu_h, vssrlni_bu_h, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrlni_hu_w, vssrlni_hu_w, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrlni_wu_d, vssrlni_wu_d, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrlni_du_q, vssrlni_du_q, VD, VJ, a->imm)

VECTOR_HELPER_PAIR(vssrani_bu_h, vssrani_bu_h, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrani_hu_w, vssrani_hu_w, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrani_wu_d, vssrani_wu_d, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrani_du_q, vssrani_du_q, VD, VJ, a->imm)

VECTOR_HELPER_PAIR(vssrlrn_b_h, vssrlrn_b_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssrlrn_h_w, vssrlrn_h_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssrlrn_w_d, vssrlrn_w_d, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssrarn_b_h, vssrarn_b_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssrarn_h_w, vssrarn_h_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssrarn_w_d, vssrarn_w_d, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssrlrn_bu_h, vssrlrn_bu_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssrlrn_hu_w, vssrlrn_hu_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssrlrn_wu_d, vssrlrn_wu_d, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssrarn_bu_h, vssrarn_bu_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssrarn_hu_w, vssrarn_hu_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vssrarn_wu_d, vssrarn_wu_d, VD, VJ, VK)

VECTOR_HELPER_PAIR(vssrlrni_b_h, vssrlrni_b_h, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrlrni_h_w, vssrlrni_h_w, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrlrni_w_d, vssrlrni_w_d, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrlrni_d_q, vssrlrni_d_q, VD, VJ, a->imm)

VECTOR_HELPER_PAIR(vssrarni_b_h, vssrarni_b_h, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrarni_h_w, vssrarni_h_w, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrarni_w_d, vssrarni_w_d, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrarni_d_q, vssrarni_d_q, VD, VJ, a->imm)

VECTOR_HELPER_PAIR(vssrlrni_bu_h, vssrlrni_bu_h, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrlrni_hu_w, vssrlrni_hu_w, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrlrni_wu_d, vssrlrni_wu_d, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrlrni_du_q, vssrlrni_du_q, VD, VJ, a->imm)

VECTOR_HELPER_PAIR(vssrarni_bu_h, vssrarni_bu_h, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrarni_hu_w, vssrarni_hu_w, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrarni_wu_d, vssrarni_wu_d, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vssrarni_du_q, vssrarni_du_q, VD, VJ, a->imm)

VECTOR_HELPER_PAIR(vclo_b, vclo_b, VD, VJ)
VECTOR_HELPER_PAIR(vclo_h, vclo_h, VD, VJ)
VECTOR_HELPER_PAIR(vclo_w, vclo_w, VD, VJ)
VECTOR_HELPER_PAIR(vclo_d, vclo_d, VD, VJ)

VECTOR_HELPER_PAIR(vclz_b, vclz_b, VD, VJ)
VECTOR_HELPER_PAIR(vclz_h, vclz_h, VD, VJ)
VECTOR_HELPER_PAIR(vclz_w, vclz_w, VD, VJ)
VECTOR_HELPER_PAIR(vclz_d, vclz_d, VD, VJ)

VECTOR_HELPER_PAIR(vpcnt_b, vpcnt_b, VD, VJ)
VECTOR_HELPER_PAIR(vpcnt_h, vpcnt_h, VD, VJ)
VECTOR_HELPER_PAIR(vpcnt_w, vpcnt_w, VD, VJ)
VECTOR_HELPER_PAIR(vpcnt_d, vpcnt_d, VD, VJ)

static inline bool vbitclr_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] =
            VJ->UB[i] & (~(1ull << (VK->UB[i] & 0x7)));
    }
    return true;
}

static inline bool vbitclr_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] =
            VJ->UH[i] & (~(1ull << (VK->UH[i] & 0xf)));
    }
    return true;
}

static inline bool vbitclr_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] =
            VJ->UW[i] & (~(1ull << (VK->UW[i] & 0x1f)));
    }
    return true;
}

static inline bool vbitclr_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] =
            VJ->UD[i] & (~(1ull << (VK->UD[i] & 0x3f)));
    }
    return true;
}

TRANS_VECTOR_PAIR(vbitclr_b)
TRANS_VECTOR_PAIR(vbitclr_h)
TRANS_VECTOR_PAIR(vbitclr_w)
TRANS_VECTOR_PAIR(vbitclr_d)

static inline bool vbitclri_b(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] = VJ->UB[i] & (~(1ull << a->imm));
    }
    return true;
}

static inline bool vbitclri_h(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] = VJ->UH[i] & (~(1ull << a->imm));
    }
    return true;
}

static inline bool vbitclri_w(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] = VJ->UW[i] & (~(1ull << a->imm));
    }
    return true;
}

static inline bool vbitclri_d(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] = VJ->UD[i] & (~(1ull << a->imm));
    }
    return true;
}

TRANS_VECTOR_PAIR(vbitclri_b)
TRANS_VECTOR_PAIR(vbitclri_h)
TRANS_VECTOR_PAIR(vbitclri_w)
TRANS_VECTOR_PAIR(vbitclri_d)

static inline bool vbitset_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] =
            VJ->UB[i] | ((1ull << (VK->UB[i] & 0x7)));
    }
    return true;
}

static inline bool vbitset_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] =
            VJ->UH[i] | ((1ull << (VK->UH[i] & 0xf)));
    }
    return true;
}

static inline bool vbitset_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] =
            VJ->UW[i] | ((1ull << (VK->UW[i] & 0x1f)));
    }
    return true;
}

static inline bool vbitset_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] =
            VJ->UD[i] | ((1ull << (VK->UD[i] & 0x3f)));
    }
    return true;
}

TRANS_VECTOR_PAIR(vbitset_b)
TRANS_VECTOR_PAIR(vbitset_h)
TRANS_VECTOR_PAIR(vbitset_w)
TRANS_VECTOR_PAIR(vbitset_d)

static inline bool vbitseti_b(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] = VJ->UB[i] | ((1ull << a->imm));
    }
    return true;
}

static inline bool vbitseti_h(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] = VJ->UH[i] | ((1ull << a->imm));
    }
    return true;
}

static inline bool vbitseti_w(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] = VJ->UW[i] | ((1ull << a->imm));
    }
    return true;
}

static inline bool vbitseti_d(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] = VJ->UD[i] | ((1ull << a->imm));
    }
    return true;
}

TRANS_VECTOR_PAIR(vbitseti_b)
TRANS_VECTOR_PAIR(vbitseti_h)
TRANS_VECTOR_PAIR(vbitseti_w)
TRANS_VECTOR_PAIR(vbitseti_d)

static inline bool vbitrev_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] =
            VJ->UB[i] ^ ((1ull << (VK->UB[i] & 0x7)));
    }
    return true;
}

static inline bool vbitrev_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] =
            VJ->UH[i] ^ ((1ull << (VK->UH[i] & 0xf)));
    }
    return true;
}

static inline bool vbitrev_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] =
            VJ->UW[i] ^ ((1ull << (VK->UW[i] & 0x1f)));
    }
    return true;
}

static inline bool vbitrev_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] =
            VJ->UD[i] ^ ((1ull << (VK->UD[i] & 0x3f)));
    }
    return true;
}

TRANS_VECTOR_PAIR(vbitrev_b)
TRANS_VECTOR_PAIR(vbitrev_h)
TRANS_VECTOR_PAIR(vbitrev_w)
TRANS_VECTOR_PAIR(vbitrev_d)

static inline bool vbitrevi_b(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] = VJ->UB[i] ^ (1 << a->imm);
    }
    return true;
}

static inline bool vbitrevi_h(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] = VJ->UH[i] ^ (1 << a->imm);
    }
    return true;
}

static inline bool vbitrevi_w(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] = VJ->UW[i] ^ (1 << a->imm);
    }
    return true;
}

static inline bool vbitrevi_d(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] = VJ->UD[i] ^ (1ull << a->imm);
    }
    return true;
}

TRANS_VECTOR_PAIR(vbitrevi_b)
TRANS_VECTOR_PAIR(vbitrevi_h)
TRANS_VECTOR_PAIR(vbitrevi_w)
TRANS_VECTOR_PAIR(vbitrevi_d)

VECTOR_HELPER_PAIR(vfrstp_b, vfrstp_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vfrstp_h, vfrstp_h, VD, VJ, VK)

VECTOR_HELPER_PAIR(vfrstpi_b, vfrstpi_b, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vfrstpi_h, vfrstpi_h, VD, VJ, a->imm)

VECTOR_HELPER_PAIR(vfadd_s, vfadd_s, VD, VJ, VK, env)
VECTOR_HELPER_PAIR(vfadd_d, vfadd_d, VD, VJ, VK, env)

VECTOR_HELPER_PAIR(vfsub_s, vfsub_s, VD, VJ, VK, env)
VECTOR_HELPER_PAIR(vfsub_d, vfsub_d, VD, VJ, VK, env)

VECTOR_HELPER_PAIR(vfmul_s, vfmul_s, VD, VJ, VK, env)
VECTOR_HELPER_PAIR(vfmul_d, vfmul_d, VD, VJ, VK, env)

VECTOR_HELPER_PAIR(vfdiv_s, vfdiv_s, VD, VJ, VK, env)
VECTOR_HELPER_PAIR(vfdiv_d, vfdiv_d, VD, VJ, VK, env)

VECTOR_HELPER_PAIR(vfmadd_s, vfmadd_s, VD, VJ, VK, VA, env)
VECTOR_HELPER_PAIR(vfmadd_d, vfmadd_d, VD, VJ, VK, VA, env)

VECTOR_HELPER_PAIR(vfmsub_s, vfmsub_s, VD, VJ, VK, VA, env)
VECTOR_HELPER_PAIR(vfmsub_d, vfmsub_d, VD, VJ, VK, VA, env)

VECTOR_HELPER_PAIR(vfnmadd_s, vfnmadd_s, VD, VJ, VK, VA, env)
VECTOR_HELPER_PAIR(vfnmadd_d, vfnmadd_d, VD, VJ, VK, VA, env)

VECTOR_HELPER_PAIR(vfnmsub_s, vfnmsub_s, VD, VJ, VK, VA, env)
VECTOR_HELPER_PAIR(vfnmsub_d, vfnmsub_d, VD, VJ, VK, VA, env)

VECTOR_HELPER_PAIR(vfmax_s, vfmax_s, VD, VJ, VK, env)
VECTOR_HELPER_PAIR(vfmax_d, vfmax_d, VD, VJ, VK, env)

VECTOR_HELPER_PAIR(vfmin_s, vfmin_s, VD, VJ, VK, env)
VECTOR_HELPER_PAIR(vfmin_d, vfmin_d, VD, VJ, VK, env)

VECTOR_HELPER_PAIR(vfmaxa_s, vfmaxa_s, VD, VJ, VK, env)
VECTOR_HELPER_PAIR(vfmaxa_d, vfmaxa_d, VD, VJ, VK, env)

VECTOR_HELPER_PAIR(vfmina_s, vfmina_s, VD, VJ, VK, env)
VECTOR_HELPER_PAIR(vfmina_d, vfmina_d, VD, VJ, VK, env)

VECTOR_HELPER_PAIR(vflogb_s, vflogb_s, VD, VJ, env)
VECTOR_HELPER_PAIR(vflogb_d, vflogb_d, VD, VJ, env)

VECTOR_HELPER_PAIR(vfclass_s, vfclass_s, VD, VJ, env)
VECTOR_HELPER_PAIR(vfclass_d, vfclass_d, VD, VJ, env)

VECTOR_HELPER_PAIR(vfsqrt_s, vfsqrt_s, VD, VJ, env)
VECTOR_HELPER_PAIR(vfsqrt_d, vfsqrt_d, VD, VJ, env)

VECTOR_HELPER_PAIR(vfrecip_s, vfrecip_s, VD, VJ, env)
VECTOR_HELPER_PAIR(vfrecip_d, vfrecip_d, VD, VJ, env)

VECTOR_HELPER_PAIR(vfrsqrt_s, vfrsqrt_s, VD, VJ, env)
VECTOR_HELPER_PAIR(vfrsqrt_d, vfrsqrt_d, VD, VJ, env)

VECTOR_HELPER_PAIR(vfcvtl_s_h, vfcvtl_s_h, VD, VJ, env)

VECTOR_HELPER_PAIR(vfcvth_s_h, vfcvth_s_h, VD, VJ, env)

VECTOR_HELPER_PAIR(vfcvtl_d_s, vfcvtl_d_s, VD, VJ, env)

VECTOR_HELPER_PAIR(vfcvth_d_s, vfcvth_d_s, VD, VJ, env)

VECTOR_HELPER_PAIR(vfcvt_h_s, vfcvt_h_s, VD, VJ, VK, env)
VECTOR_HELPER_PAIR(vfcvt_s_d, vfcvt_s_d, VD, VJ, VK, env)

VECTOR_HELPER_PAIR(vfrint_s, vfrint_s, VD, VJ, env)
VECTOR_HELPER_PAIR(vfrint_d, vfrint_d, VD, VJ, env)

VECTOR_HELPER_PAIR(vfrintrm_s, vfrintrm_s, VD, VJ, env)
VECTOR_HELPER_PAIR(vfrintrm_d, vfrintrm_d, VD, VJ, env)

VECTOR_HELPER_PAIR(vfrintrp_s, vfrintrp_s, VD, VJ, env)
VECTOR_HELPER_PAIR(vfrintrp_d, vfrintrp_d, VD, VJ, env)

VECTOR_HELPER_PAIR(vfrintrz_s, vfrintrz_s, VD, VJ, env)
VECTOR_HELPER_PAIR(vfrintrz_d, vfrintrz_d, VD, VJ, env)

VECTOR_HELPER_PAIR(vfrintrne_s, vfrintrne_s, VD, VJ, env)
VECTOR_HELPER_PAIR(vfrintrne_d, vfrintrne_d, VD, VJ, env)

VECTOR_HELPER_PAIR(vftint_w_s, vftint_w_s, VD, VJ, env)
VECTOR_HELPER_PAIR(vftint_l_d, vftint_l_d, VD, VJ, env)

VECTOR_HELPER_PAIR(vftintrm_w_s, vftintrm_w_s, VD, VJ, env)
VECTOR_HELPER_PAIR(vftintrm_l_d, vftintrm_l_d, VD, VJ, env)

VECTOR_HELPER_PAIR(vftintrp_w_s, vftintrp_w_s, VD, VJ, env)
VECTOR_HELPER_PAIR(vftintrp_l_d, vftintrp_l_d, VD, VJ, env)

VECTOR_HELPER_PAIR(vftintrz_w_s, vftintrz_w_s, VD, VJ, env)
VECTOR_HELPER_PAIR(vftintrz_l_d, vftintrz_l_d, VD, VJ, env)

VECTOR_HELPER_PAIR(vftintrne_w_s, vftintrne_w_s, VD, VJ, env)
VECTOR_HELPER_PAIR(vftintrne_l_d, vftintrne_l_d, VD, VJ, env)

VECTOR_HELPER_PAIR(vftint_wu_s, vftint_wu_s, VD, VJ, env)
VECTOR_HELPER_PAIR(vftint_lu_d, vftint_lu_d, VD, VJ, env)

VECTOR_HELPER_PAIR(vftintrz_wu_s, vftintrz_wu_s, VD, VJ, env)
VECTOR_HELPER_PAIR(vftintrz_lu_d, vftintrz_lu_d, VD, VJ, env)

VECTOR_HELPER_PAIR(vftint_w_d, vftint_w_d, VD, VJ, VK, env)

VECTOR_HELPER_PAIR(vftintrm_w_d, vftintrm_w_d, VD, VJ, VK, env)

VECTOR_HELPER_PAIR(vftintrp_w_d, vftintrp_w_d, VD, VJ, VK, env)

VECTOR_HELPER_PAIR(vftintrz_w_d, vftintrz_w_d, VD, VJ, VK, env)

VECTOR_HELPER_PAIR(vftintrne_w_d, vftintrne_w_d, VD, VJ, VK, env)

VECTOR_HELPER_PAIR(vftintl_l_s, vftintl_l_s, VD, VJ, env)

VECTOR_HELPER_PAIR(vftinth_l_s, vftinth_l_s, VD, VJ, env)

VECTOR_HELPER_PAIR(vftintrml_l_s, vftintrml_l_s, VD, VJ, env)

VECTOR_HELPER_PAIR(vftintrmh_l_s, vftintrmh_l_s, VD, VJ, env)

VECTOR_HELPER_PAIR(vftintrpl_l_s, vftintrpl_l_s, VD, VJ, env)

VECTOR_HELPER_PAIR(vftintrph_l_s, vftintrph_l_s, VD, VJ, env)

VECTOR_HELPER_PAIR(vftintrzl_l_s, vftintrzl_l_s, VD, VJ, env)

VECTOR_HELPER_PAIR(vftintrzh_l_s, vftintrzh_l_s, VD, VJ, env)

VECTOR_HELPER_PAIR(vftintrnel_l_s, vftintrnel_l_s, VD, VJ, env)

VECTOR_HELPER_PAIR(vftintrneh_l_s, vftintrneh_l_s, VD, VJ, env)

VECTOR_HELPER_PAIR(vffint_s_w, vffint_s_w, VD, VJ, env)
VECTOR_HELPER_PAIR(vffint_s_wu, vffint_s_wu, VD, VJ, env)
VECTOR_HELPER_PAIR(vffint_d_l, vffint_d_l, VD, VJ, env)
VECTOR_HELPER_PAIR(vffint_d_lu, vffint_d_lu, VD, VJ, env)

VECTOR_HELPER_PAIR(vffintl_d_w, vffintl_d_w, VD, VJ, env)

VECTOR_HELPER_PAIR(vffinth_d_w, vffinth_d_w, VD, VJ, env)

VECTOR_HELPER_PAIR(vffint_s_l, vffint_s_l, VD, VJ, VK, env)

static inline bool vseq_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->B[i] =
            VJ->B[i] == VK->B[i] ? -1 : 0;
    }
    return true;
}

static inline bool vseq_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->H[i] =
            VJ->H[i] == VK->H[i] ? -1 : 0;
    }
    return true;
}

static inline bool vseq_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->W[i] =
            VJ->W[i] == VK->W[i] ? -1 : 0;
    }
    return true;
}

static inline bool vseq_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->D[i] =
            VJ->D[i] == VK->D[i] ? -1 : 0;
    }
    return true;
}

TRANS_VECTOR_PAIR(vseq_b)
TRANS_VECTOR_PAIR(vseq_h)
TRANS_VECTOR_PAIR(vseq_w)
TRANS_VECTOR_PAIR(vseq_d)

static inline bool vseqi_b(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = VJ->B[i] == a->imm ? -1 : 0;
    }
    return true;
}

static inline bool vseqi_h(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] = VJ->H[i] == a->imm ? -1 : 0;
    }
    return true;
}

static inline bool vseqi_w(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] = VJ->W[i] == a->imm ? -1 : 0;
    }
    return true;
}

static inline bool vseqi_d(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = VJ->D[i] == a->imm ? -1 : 0;
    }
    return true;
}

TRANS_VECTOR_PAIR(vseqi_b)
TRANS_VECTOR_PAIR(vseqi_h)
TRANS_VECTOR_PAIR(vseqi_w)
TRANS_VECTOR_PAIR(vseqi_d)

static inline bool vsle_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->B[i] =
            VJ->B[i] <= VK->B[i] ? -1 : 0;
    }
    return true;
}

static inline bool vsle_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->H[i] =
            VJ->H[i] <= VK->H[i] ? -1 : 0;
    }
    return true;
}

static inline bool vsle_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->W[i] =
            VJ->W[i] <= VK->W[i] ? -1 : 0;
    }
    return true;
}

static inline bool vsle_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->D[i] =
            VJ->D[i] <= VK->D[i] ? -1 : 0;
    }
    return true;
}

TRANS_VECTOR_PAIR(vsle_b)
TRANS_VECTOR_PAIR(vsle_h)
TRANS_VECTOR_PAIR(vsle_w)
TRANS_VECTOR_PAIR(vsle_d)

static inline bool vslei_b(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = VJ->B[i] <= a->imm ? -1 : 0;
    }
    return true;
}

static inline bool vslei_h(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] = VJ->H[i] <= a->imm ? -1 : 0;
    }
    return true;
}

static inline bool vslei_w(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] = VJ->W[i] <= a->imm ? -1 : 0;
    }
    return true;
}

static inline bool vslei_d(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = VJ->D[i] <= a->imm ? -1 : 0;
    }
    return true;
}

TRANS_VECTOR_PAIR(vslei_b)
TRANS_VECTOR_PAIR(vslei_h)
TRANS_VECTOR_PAIR(vslei_w)
TRANS_VECTOR_PAIR(vslei_d)

static inline bool vsle_bu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] =
            VJ->UB[i] <= VK->UB[i] ? -1 : 0;
    }
    return true;
}

static inline bool vsle_hu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] =
            VJ->UH[i] <= VK->UH[i] ? -1 : 0;
    }
    return true;
}

static inline bool vsle_wu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] =
            VJ->UW[i] <= VK->UW[i] ? -1 : 0;
    }
    return true;
}

static inline bool vsle_du(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] =
            VJ->UD[i] <= VK->UD[i] ? -1 : 0;
    }
    return true;
}

TRANS_VECTOR_PAIR(vsle_bu)
TRANS_VECTOR_PAIR(vsle_hu)
TRANS_VECTOR_PAIR(vsle_wu)
TRANS_VECTOR_PAIR(vsle_du)

static inline bool vslei_bu(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] = VJ->UB[i] <= (uint64_t)a->imm ? -1 : 0;
    }
    return true;
}

static inline bool vslei_hu(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] = VJ->UH[i] <= (uint64_t)a->imm ? -1 : 0;
    }
    return true;
}

static inline bool vslei_wu(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] = VJ->UW[i] <= (uint64_t)a->imm ? -1 : 0;
    }
    return true;
}

static inline bool vslei_du(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] = VJ->UD[i] <= (uint64_t)a->imm ? -1 : 0;
    }
    return true;
}

TRANS_VECTOR_PAIR(vslei_bu)
TRANS_VECTOR_PAIR(vslei_hu)
TRANS_VECTOR_PAIR(vslei_wu)
TRANS_VECTOR_PAIR(vslei_du)

static inline bool vslt_b(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->B[i] =
            VJ->B[i] < VK->B[i] ? -1 : 0;
    }
    return true;
}

static inline bool vslt_h(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->H[i] =
            VJ->H[i] < VK->H[i] ? -1 : 0;
    }
    return true;
}

static inline bool vslt_w(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->W[i] =
            VJ->W[i] < VK->W[i] ? -1 : 0;
    }
    return true;
}

static inline bool vslt_d(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->D[i] =
            VJ->D[i] < VK->D[i] ? -1 : 0;
    }
    return true;
}

TRANS_VECTOR_PAIR(vslt_b)
TRANS_VECTOR_PAIR(vslt_h)
TRANS_VECTOR_PAIR(vslt_w)
TRANS_VECTOR_PAIR(vslt_d)

static inline bool vslti_b(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = VJ->B[i] < a->imm ? -1 : 0;
    }
    return true;
}

static inline bool vslti_h(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] = VJ->H[i] < a->imm ? -1 : 0;
    }
    return true;
}

static inline bool vslti_w(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] = VJ->W[i] < a->imm ? -1 : 0;
    }
    return true;
}

static inline bool vslti_d(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = VJ->D[i] < a->imm ? -1 : 0;
    }
    return true;
}

TRANS_VECTOR_PAIR(vslti_b)
TRANS_VECTOR_PAIR(vslti_h)
TRANS_VECTOR_PAIR(vslti_w)
TRANS_VECTOR_PAIR(vslti_d)

static inline bool vslt_bu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] =
            VJ->UB[i] < VK->UB[i] ? -1 : 0;
    }
    return true;
}

static inline bool vslt_hu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] =
            VJ->UH[i] < VK->UH[i] ? -1 : 0;
    }
    return true;
}

static inline bool vslt_wu(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] =
            VJ->UW[i] < VK->UW[i] ? -1 : 0;
    }
    return true;
}

static inline bool vslt_du(CPULoongArchState* env, arg_vvv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] =
            VJ->UD[i] < VK->UD[i] ? -1 : 0;
    }
    return true;
}

TRANS_VECTOR_PAIR(vslt_bu)
TRANS_VECTOR_PAIR(vslt_hu)
TRANS_VECTOR_PAIR(vslt_wu)
TRANS_VECTOR_PAIR(vslt_du)

static inline bool vslti_bu(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UB[i] = VJ->UB[i] < (uint64_t)a->imm ? -1 : 0;
    }
    return true;
}

static inline bool vslti_hu(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UH[i] = VJ->UH[i] < (uint64_t)a->imm ? -1 : 0;
    }
    return true;
}

static inline bool vslti_wu(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UW[i] = VJ->UW[i] < (uint64_t)a->imm ? -1 : 0;
    }
    return true;
}

static inline bool vslti_du(CPULoongArchState* env, arg_vv_i* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        VD->UD[i] = VJ->UD[i] < (uint64_t)a->imm ? -1 : 0;
    }
    return true;
}

TRANS_VECTOR_PAIR(vslti_bu)
TRANS_VECTOR_PAIR(vslti_hu)
TRANS_VECTOR_PAIR(vslti_wu)
TRANS_VECTOR_PAIR(vslti_du)

bool trans_vfcmp_cond_s(CPULoongArchState* env, arg_vfcmp_cond_s* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    uint32_t flags = loongarch_fcmp_flags(a->fcond >> 1);
    (a->fcond & 1) ? helper_vfcmp_s_s(env, 16, a->vd, a->vj, a->vk, flags)
                   : helper_vfcmp_c_s(env, 16, a->vd, a->vj, a->vk, flags);
    return true;
}

bool trans_vfcmp_cond_d(CPULoongArchState* env, arg_vfcmp_cond_d* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    uint32_t flags = loongarch_fcmp_flags(a->fcond >> 1);
    (a->fcond & 1) ? helper_vfcmp_s_d(env, 16, a->vd, a->vj, a->vk, flags)
                   : helper_vfcmp_c_d(env, 16, a->vd, a->vj, a->vk, flags);
    return true;
}

bool trans_vbitsel_v(CPULoongArchState* env, arg_vbitsel_v* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    for (size_t i = 0; i < 2; i++) {
        VD->D[i] = ((~VA->D[i]) & VJ->D[i]) | (VA->D[i] & VK->D[i]);
    }
    return true;
}

bool trans_vbitseli_b(CPULoongArchState* env, arg_vbitseli_b* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    for (size_t i = 0; i < 16; i++) {
        VD->B[i] = ((~VD->B[i]) & VJ->B[i]) | (VD->B[i] & a->imm);
    }
    return true;
}

bool trans_vseteqz_v(CPULoongArchState* env, arg_vseteqz_v* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    uint32_t ele_cnt = 16 / 8;
    bool r = 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        r &= (VJ->D[i] == 0);
    }
    set_fcc(env, a->cd, r);
    return true;
}

bool trans_vsetnez_v(CPULoongArchState* env, arg_vsetnez_v* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    uint32_t ele_cnt = 16 / 8;
    bool r = 0;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        r |= (VJ->D[i] != 0);
    }
    set_fcc(env, a->cd, r);
    return true;
}

static inline bool vsetanyeqz_b(CPULoongArchState* env, arg_cv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    bool r = 0;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        r |= (VJ->B[i] == 0);
    }
    set_fcc(env, a->cd, r);
    return true;
}

static inline bool vsetanyeqz_h(CPULoongArchState* env, arg_cv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    bool r = 0;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        r |= (VJ->H[i] == 0);
    }
    set_fcc(env, a->cd, r);
    return true;
}

static inline bool vsetanyeqz_w(CPULoongArchState* env, arg_cv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    bool r = 0;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        r |= (VJ->W[i] == 0);
    }
    set_fcc(env, a->cd, r);
    return true;
}

static inline bool vsetanyeqz_d(CPULoongArchState* env, arg_cv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    bool r = 0;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        r |= (VJ->D[i] == 0);
    }
    set_fcc(env, a->cd, r);
    return true;
}

TRANS_VECTOR_PAIR(vsetanyeqz_b)
TRANS_VECTOR_PAIR(vsetanyeqz_h)
TRANS_VECTOR_PAIR(vsetanyeqz_w)
TRANS_VECTOR_PAIR(vsetanyeqz_d)

static inline bool vsetallnez_b(CPULoongArchState* env, arg_cv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    bool r = 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        r &= (VJ->B[i] != 0);
    }
    set_fcc(env, a->cd, r);
    return true;
}

static inline bool vsetallnez_h(CPULoongArchState* env, arg_cv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    bool r = 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        r &= (VJ->H[i] != 0);
    }
    set_fcc(env, a->cd, r);
    return true;
}

static inline bool vsetallnez_w(CPULoongArchState* env, arg_cv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    bool r = 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        r &= (VJ->W[i] != 0);
    }
    set_fcc(env, a->cd, r);
    return true;
}

static inline bool vsetallnez_d(CPULoongArchState* env, arg_cv* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    bool r = 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        r &= (VJ->D[i] != 0);
    }
    set_fcc(env, a->cd, r);
    return true;
}

TRANS_VECTOR_PAIR(vsetallnez_b)
TRANS_VECTOR_PAIR(vsetallnez_h)
TRANS_VECTOR_PAIR(vsetallnez_w)
TRANS_VECTOR_PAIR(vsetallnez_d)

bool trans_vinsgr2vr_b(CPULoongArchState* env, arg_vinsgr2vr_b* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    VD->UB[a->imm] = RJ;
    return true;
}

bool trans_vinsgr2vr_h(CPULoongArchState* env, arg_vinsgr2vr_h* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    VD->UH[a->imm] = RJ;
    return true;
}

bool trans_vinsgr2vr_w(CPULoongArchState* env, arg_vinsgr2vr_w* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    VD->UW[a->imm] = RJ;
    return true;
}

bool trans_vinsgr2vr_d(CPULoongArchState* env, arg_vinsgr2vr_d* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    VD->UD[a->imm] = RJ;
    return true;
}

bool trans_vpickve2gr_b(CPULoongArchState* env, arg_vpickve2gr_b* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    WRITE_RD((int64_t)VJ->B[a->imm]);
    return true;
}

bool trans_vpickve2gr_h(CPULoongArchState* env, arg_vpickve2gr_h* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    WRITE_RD((int64_t)VJ->H[a->imm]);
    return true;
}

bool trans_vpickve2gr_w(CPULoongArchState* env, arg_vpickve2gr_w* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    WRITE_RD((int64_t)VJ->W[a->imm]);
    return true;
}

bool trans_vpickve2gr_d(CPULoongArchState* env, arg_vpickve2gr_d* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    WRITE_RD((int64_t)VJ->D[a->imm]);
    return true;
}

bool trans_vpickve2gr_bu(CPULoongArchState* env, arg_vpickve2gr_bu* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    WRITE_RD((uint64_t)VJ->UB[a->imm]);
    return true;
}

bool trans_vpickve2gr_hu(CPULoongArchState* env, arg_vpickve2gr_hu* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    WRITE_RD((uint64_t)VJ->UH[a->imm]);
    return true;
}

bool trans_vpickve2gr_wu(CPULoongArchState* env, arg_vpickve2gr_wu* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    WRITE_RD((uint64_t)VJ->UW[a->imm]);
    return true;
}

bool trans_vpickve2gr_du(CPULoongArchState* env, arg_vpickve2gr_du* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    WRITE_RD((uint64_t)VJ->UD[a->imm]);
    return true;
}

bool trans_xvinsgr2vr_w(CPULoongArchState* env, arg_vinsgr2vr_w* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    VD->UW[a->imm] = RJ;
    return true;
}

bool trans_xvinsgr2vr_d(CPULoongArchState* env, arg_vinsgr2vr_d* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    VD->UD[a->imm] = RJ;
    return true;
}

bool trans_xvpickve2gr_w(CPULoongArchState* env, arg_vpickve2gr_w* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    WRITE_RD((int64_t)VJ->W[a->imm]);
    return true;
}

bool trans_xvpickve2gr_d(CPULoongArchState* env, arg_vpickve2gr_d* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    WRITE_RD((int64_t)VJ->D[a->imm]);
    return true;
}

bool trans_xvpickve2gr_wu(CPULoongArchState* env, arg_vpickve2gr_wu* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    WRITE_RD((uint64_t)VJ->UW[a->imm]);
    return true;
}

bool trans_xvpickve2gr_du(CPULoongArchState* env, arg_vpickve2gr_du* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    WRITE_RD((uint64_t)VJ->UD[a->imm]);
    return true;
}

static bool vreplgr2vr_b(CPULoongArchState* env, arg_vr* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 1;
    for (int i = 0; i < ele_cnt; i++) {
        VD->UB[i] = RJ;
    }
    return true;
}

static bool vreplgr2vr_h(CPULoongArchState* env, arg_vr* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 2;
    for (int i = 0; i < ele_cnt; i++) {
        VD->UH[i] = RJ;
    }
    return true;
}

static bool vreplgr2vr_w(CPULoongArchState* env, arg_vr* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 4;
    for (int i = 0; i < ele_cnt; i++) {
        VD->UW[i] = RJ;
    }
    return true;
}

static bool vreplgr2vr_d(CPULoongArchState* env, arg_vr* restrict a, uint32_t vlen) {
    uint32_t ele_cnt = vlen / 8;
    for (int i = 0; i < ele_cnt; i++) {
        VD->UD[i] = RJ;
    }
    return true;
}

TRANS_VECTOR_PAIR(vreplgr2vr_b)
TRANS_VECTOR_PAIR(vreplgr2vr_h)
TRANS_VECTOR_PAIR(vreplgr2vr_w)
TRANS_VECTOR_PAIR(vreplgr2vr_d)

bool trans_vreplve_b(CPULoongArchState* env, arg_vreplve_b* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    int32_t ele_cnt = 16 / 1;
    for (int i = 0; i < ele_cnt; i++) {
        VD->B[i] = VJ->B[RK & (ele_cnt - 1)];
    }
    return true;
}

bool trans_vreplve_h(CPULoongArchState* env, arg_vreplve_h* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    int32_t ele_cnt = 16 / 2;
    for (int i = 0; i < ele_cnt; i++) {
        VD->H[i] = VJ->H[RK & (ele_cnt - 1)];
    }
    return true;
}

bool trans_vreplve_w(CPULoongArchState* env, arg_vreplve_w* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    int32_t ele_cnt = 16 / 4;
    for (int i = 0; i < ele_cnt; i++) {
        VD->W[i] = VJ->W[RK & (ele_cnt - 1)];
    }
    return true;
}

bool trans_vreplve_d(CPULoongArchState* env, arg_vreplve_d* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    int32_t ele_cnt = 16 / 8;
    for (int i = 0; i < ele_cnt; i++) {
        VD->D[i] = VJ->D[RK & (ele_cnt - 1)];
    }
    return true;
}

bool trans_vreplvei_b(CPULoongArchState* env, arg_vreplvei_b* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    uint32_t ele_cnt = 16 / 1;
    for (int i = 0; i < ele_cnt; i++) {
        VD->B[i] = VJ->B[a->imm];
    }
    return true;
}

bool trans_vreplvei_h(CPULoongArchState* env, arg_vreplvei_h* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    uint32_t ele_cnt = 16 / 2;
    for (int i = 0; i < ele_cnt; i++) {
        VD->H[i] = VJ->H[a->imm];
    }
    return true;
}

bool trans_vreplvei_w(CPULoongArchState* env, arg_vreplvei_w* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    uint32_t ele_cnt = 16 / 4;
    for (int i = 0; i < ele_cnt; i++) {
        VD->W[i] = VJ->W[a->imm];
    }
    return true;
}

bool trans_vreplvei_d(CPULoongArchState* env, arg_vreplvei_d* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    uint32_t ele_cnt = 16 / 8;
    for (int i = 0; i < ele_cnt; i++) {
        VD->D[i] = VJ->D[a->imm];
    }
    return true;
}

bool trans_vbsll_v(CPULoongArchState* env, arg_vbsll_v* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    int imm = a->imm & 0xf;
    for (int i = 0; i < (16 - imm); i++) {
        VD->B[15 - i] = VJ->B[15 - (i + imm)];
    }
    for (int i = 0; i < imm; i++) {
        VD->B[i] = 0;
    }
    return true;
}

bool trans_vbsrl_v(CPULoongArchState* env, arg_vbsrl_v* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    int imm = a->imm & 0xf;
    for (int i = 0; i < (16 - imm); i++) {
        VD->B[i] = VJ->B[i + imm];
    }
    for (int i = (16 - imm); i < 16; i++) {
        VD->B[i] = 0;
    }
    return true;
}

VECTOR_HELPER_PAIR(vpackev_b, vpackev_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vpackev_h, vpackev_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vpackev_w, vpackev_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vpackev_d, vpackev_d, VD, VJ, VK)
VECTOR_HELPER_PAIR(vpackod_b, vpackod_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vpackod_h, vpackod_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vpackod_w, vpackod_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vpackod_d, vpackod_d, VD, VJ, VK)
VECTOR_HELPER(vpickev_b, 16, vpickev_b, VD, VJ, VK)
VECTOR_HELPER(vpickev_h, 16, vpickev_h, VD, VJ, VK)
VECTOR_HELPER(vpickev_w, 16, vpickev_w, VD, VJ, VK)
VECTOR_HELPER(vpickev_d, 16, vpickev_d, VD, VJ, VK)
VECTOR_HELPER(vpickod_b, 16, vpickod_b, VD, VJ, VK)
VECTOR_HELPER(vpickod_h, 16, vpickod_h, VD, VJ, VK)
VECTOR_HELPER(vpickod_w, 16, vpickod_w, VD, VJ, VK)
VECTOR_HELPER(vpickod_d, 16, vpickod_d, VD, VJ, VK)

bool trans_xvpickev_b(CPULoongArchState* env, arg_vpickev_b* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int oprsz = 32;
    uint32_t desc = simd_desc(oprsz, oprsz, 0);
    helper_vpickev_b(VD, VJ, VK, desc);
    return true;
}

bool trans_xvpickev_h(CPULoongArchState* env, arg_vpickev_h* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int oprsz = 32;
    uint32_t desc = simd_desc(oprsz, oprsz, 0);
    helper_vpickev_h(VD, VJ, VK, desc);
    return true;
}

bool trans_xvpickev_w(CPULoongArchState* env, arg_vpickev_w* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int oprsz = 32;
    uint32_t desc = simd_desc(oprsz, oprsz, 0);
    helper_vpickev_w(VD, VJ, VK, desc);
    return true;
}

bool trans_xvpickev_d(CPULoongArchState* env, arg_vpickev_d* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int oprsz = 32;
    uint32_t desc = simd_desc(oprsz, oprsz, 0);
    helper_vpickev_d(VD, VJ, VK, desc);
    return true;
}

bool trans_xvpickod_b(CPULoongArchState* env, arg_vpickod_b* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int oprsz = 32;
    uint32_t desc = simd_desc(oprsz, oprsz, 0);
    helper_vpickod_b(VD, VJ, VK, desc);
    return true;
}

bool trans_xvpickod_h(CPULoongArchState* env, arg_vpickod_h* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int oprsz = 32;
    uint32_t desc = simd_desc(oprsz, oprsz, 0);
    helper_vpickod_h(VD, VJ, VK, desc);
    return true;
}

bool trans_xvpickod_w(CPULoongArchState* env, arg_vpickod_w* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int oprsz = 32;
    uint32_t desc = simd_desc(oprsz, oprsz, 0);
    helper_vpickod_w(VD, VJ, VK, desc);
    return true;
}

bool trans_xvpickod_d(CPULoongArchState* env, arg_vpickod_d* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int oprsz = 32;
    uint32_t desc = simd_desc(oprsz, oprsz, 0);
    helper_vpickod_d(VD, VJ, VK, desc);
    return true;
}

VECTOR_HELPER_PAIR(vilvl_b, vilvl_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vilvl_h, vilvl_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vilvl_w, vilvl_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vilvl_d, vilvl_d, VD, VJ, VK)
VECTOR_HELPER_PAIR(vilvh_b, vilvh_b, VD, VJ, VK)
VECTOR_HELPER_PAIR(vilvh_h, vilvh_h, VD, VJ, VK)
VECTOR_HELPER_PAIR(vilvh_w, vilvh_w, VD, VJ, VK)
VECTOR_HELPER_PAIR(vilvh_d, vilvh_d, VD, VJ, VK)

bool trans_vshuf_b(CPULoongArchState* env, arg_vshuf_b* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    int oprsz = 16;
    uint32_t desc = simd_desc(oprsz, oprsz, 0);
    helper_vshuf_b(VD, VJ, VK, VA, desc);
    return true;
}

bool trans_vshuf_h(CPULoongArchState* env, arg_vshuf_h* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    const uint32_t ele_cnt = 16 / 2;
    int16_t vv[ele_cnt * 2];
    for (size_t i = 0; i < ele_cnt; i++) {
        vv[i] = VK->H[i];
        vv[ele_cnt + i] = VJ->H[i];
    }
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->H[i] = vv[VD->H[i] & (ele_cnt * 2 - 1)];
    }
    return true;
}

bool trans_vshuf_w(CPULoongArchState* env, arg_vshuf_w* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    const uint32_t ele_cnt = 16 / 4;
    int32_t vv[ele_cnt * 2];
    for (size_t i = 0; i < ele_cnt; i++) {
        vv[i] = VK->W[i];
        vv[ele_cnt + i] = VJ->W[i];
    }
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->W[i] = vv[VD->W[i] & (ele_cnt * 2 - 1)];
    }
    return true;
}

bool trans_vshuf_d(CPULoongArchState* env, arg_vshuf_d* restrict a) {
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    const uint32_t ele_cnt = 16 / 8;
    int64_t vv[ele_cnt * 2];
    for (size_t i = 0; i < ele_cnt; i++) {
        vv[i] = VK->D[i];
        vv[ele_cnt + i] = VJ->D[i];
    }
    for (size_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = vv[VD->D[i] & (ele_cnt * 2 - 1)];
    }
    return true;
}

VECTOR_HELPER_PAIR(vshuf4i_b, vshuf4i_b, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vshuf4i_h, vshuf4i_h, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vshuf4i_w, vshuf4i_w, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vshuf4i_d, vshuf4i_d, VD, VJ, a->imm)

VECTOR_HELPER_PAIR(vpermi_w, vpermi_w, VD, VJ, a->imm)

VECTOR_HELPER_PAIR(vextrins_d, vextrins_d, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vextrins_w, vextrins_w, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vextrins_h, vextrins_h, VD, VJ, a->imm)
VECTOR_HELPER_PAIR(vextrins_b, vextrins_b, VD, VJ, a->imm)

VECTOR_HELPER(vext2xv_d_b, 32, vext2xv_d_b, VD, VJ)
VECTOR_HELPER(vext2xv_d_h, 32, vext2xv_d_h, VD, VJ)
VECTOR_HELPER(vext2xv_du_bu, 32, vext2xv_du_bu, VD, VJ)
VECTOR_HELPER(vext2xv_du_hu, 32, vext2xv_du_hu, VD, VJ)
VECTOR_HELPER(vext2xv_du_wu, 32, vext2xv_du_wu, VD, VJ)
VECTOR_HELPER(vext2xv_d_w, 32, vext2xv_d_w, VD, VJ)
VECTOR_HELPER(vext2xv_h_b, 32, vext2xv_h_b, VD, VJ)
VECTOR_HELPER(vext2xv_hu_bu, 32, vext2xv_hu_bu, VD, VJ)
VECTOR_HELPER(vext2xv_w_b, 32, vext2xv_w_b, VD, VJ)
VECTOR_HELPER(vext2xv_w_h, 32, vext2xv_w_h, VD, VJ)
VECTOR_HELPER(vext2xv_wu_bu, 32, vext2xv_wu_bu, VD, VJ)
VECTOR_HELPER(vext2xv_wu_hu, 32, vext2xv_wu_hu, VD, VJ)

bool trans_xvadd_q(CPULoongArchState* env, arg_xvadd_q* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    VD->Q[0] = VJ->Q[0] + VK->Q[0];
    VD->Q[1] = VJ->Q[1] + VK->Q[1];
    return true;
}

bool trans_xvbitseli_b(CPULoongArchState* env, arg_xvbitseli_b* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    for (size_t i = 0; i < 32; i++) {
        VD->B[i] = ((~VD->B[i]) & VJ->B[i]) | (VD->B[i] & a->imm);
    }
    return true;
}

bool trans_xvbitsel_v(CPULoongArchState* env, arg_xvbitsel_v* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    for (size_t i = 0; i < 4; i++) {
        VD->D[i] = ((~VA->D[i]) & VJ->D[i]) | (VA->D[i] & VK->D[i]);
    }
    return true;
}

bool trans_xvbsll_v(CPULoongArchState* env, arg_xvbsll_v* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int vlen = 16;
    int imm = a->imm & (vlen - 1);
    for (int i = 0; i < (vlen - imm); i++) {
        VD->B[vlen - 1 - i] = VJ->B[vlen - 1 - (i + imm)];
        VD->B[vlen + vlen - 1 - i] =
            VJ->B[vlen + vlen - 1 - (i + imm)];
    }
    for (int i = 0; i < imm; i++) {
        VD->B[i] = 0;
        VD->B[i + vlen] = 0;
    }
    return true;
}

bool trans_xvbsrl_v(CPULoongArchState* env, arg_xvbsrl_v* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int vlen = 16;
    int imm = a->imm & (vlen - 1);
    for (int i = 0; i < (vlen - imm); i++) {
        VD->B[i] = VJ->B[i + imm];
        VD->B[i + vlen] = VJ->B[i + imm + vlen];
    }
    for (int i = (vlen - imm); i < vlen; i++) {
        VD->B[i] = 0;
        VD->B[i + vlen] = 0;
    }
    return true;
}

bool trans_xvfcmp_cond_d(CPULoongArchState* env, arg_xvfcmp_cond_d* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    uint32_t flags = loongarch_fcmp_flags(a->fcond >> 1);
    (a->fcond & 1) ? helper_vfcmp_s_d(env, 32, a->vd, a->vj, a->vk, flags)
                   : helper_vfcmp_c_d(env, 32, a->vd, a->vj, a->vk, flags);
    return true;
}

bool trans_xvfcmp_cond_s(CPULoongArchState* env, arg_xvfcmp_cond_s* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    uint32_t flags = loongarch_fcmp_flags(a->fcond >> 1);
    (a->fcond & 1) ? helper_vfcmp_s_s(env, 32, a->vd, a->vj, a->vk, flags)
                   : helper_vfcmp_c_s(env, 32, a->vd, a->vj, a->vk, flags);
    return true;
}

bool trans_xvinsve0_d(CPULoongArchState* env, arg_xvinsve0_d* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    VD->D[a->imm] = VJ->D[0];
    return true;
}

bool trans_xvinsve0_w(CPULoongArchState* env, arg_xvinsve0_w* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    VD->W[a->imm] = VJ->W[0];
    return true;
}

bool trans_xvmskgez_b(CPULoongArchState* env, arg_xvmskgez_b* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int oprsz = 32;
    uint32_t desc = simd_desc(oprsz, oprsz, 0);
    helper_vmskgez_b(VD, VJ, desc);
    return true;
}

bool trans_xvmsknz_b(CPULoongArchState* env, arg_xvmsknz_b* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int oprsz = 32;
    uint32_t desc = simd_desc(oprsz, oprsz, 0);
    helper_vmsknz_b(VD, VJ, desc);
    return true;
}

VECTOR_HELPER(xvpermi_d, 32, vpermi_d, VD, VJ, a->imm)
VECTOR_HELPER(xvpermi_q, 32, vpermi_q, VD, VJ, a->imm)

VECTOR_HELPER(xvperm_w, 32, vperm_w, VD, VJ, VK)

VECTOR_HELPER(xvpickve_d, 32, xvpickve_d, VD, VJ, a->imm)
VECTOR_HELPER(xvpickve_w, 32, xvpickve_w, VD, VJ, a->imm)

bool trans_xvrepl128vei_b(CPULoongArchState* env, arg_xvrepl128vei_b* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    uint32_t ele_cnt = 16 / 1;
    for (int i = 0; i < ele_cnt; i++) {
        VD->B[i] = VJ->B[a->imm];
        VD->B[i + ele_cnt] = VJ->B[a->imm + ele_cnt];
    }
    return true;
}

bool trans_xvrepl128vei_h(CPULoongArchState* env, arg_xvrepl128vei_h* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    uint32_t ele_cnt = 16 / 2;
    for (int i = 0; i < ele_cnt; i++) {
        VD->H[i] = VJ->H[a->imm];
        VD->H[i + ele_cnt] = VJ->H[a->imm + ele_cnt];
    }
    return true;
}

bool trans_xvrepl128vei_w(CPULoongArchState* env, arg_xvrepl128vei_w* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    uint32_t ele_cnt = 16 / 4;
    for (int i = 0; i < ele_cnt; i++) {
        VD->W[i] = VJ->W[a->imm];
        VD->W[i + ele_cnt] = VJ->W[a->imm + ele_cnt];
    }
    return true;
}

bool trans_xvrepl128vei_d(CPULoongArchState* env, arg_xvrepl128vei_d* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    uint32_t ele_cnt = 16 / 8;
    for (int i = 0; i < ele_cnt; i++) {
        VD->D[i] = VJ->D[a->imm];
        VD->D[i + ele_cnt] = VJ->D[a->imm + ele_cnt];
    }
    return true;
}

bool trans_xvreplve0_b(CPULoongArchState* env, arg_xvreplve0_b* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int32_t ele_cnt = 32 / 1;
    for (int32_t i = 0; i < ele_cnt; i++) {
        VD->B[i] = VJ->B[0];
    }
    return true;
}

bool trans_xvreplve0_h(CPULoongArchState* env, arg_xvreplve0_h* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int32_t ele_cnt = 32 / 2;
    for (int32_t i = 0; i < ele_cnt; i++) {
        VD->H[i] = VJ->H[0];
    }
    return true;
}

bool trans_xvreplve0_w(CPULoongArchState* env, arg_xvreplve0_w* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int32_t ele_cnt = 32 / 4;
    for (int32_t i = 0; i < ele_cnt; i++) {
        VD->W[i] = VJ->W[0];
    }
    return true;
}

bool trans_xvreplve0_d(CPULoongArchState* env, arg_xvreplve0_d* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int32_t ele_cnt = 32 / 8;
    for (int32_t i = 0; i < ele_cnt; i++) {
        VD->D[i] = VJ->D[0];
    }
    return true;
}

bool trans_xvreplve0_q(CPULoongArchState* env, arg_xvreplve0_q* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    VD->D[0] = VJ->D[0];
    VD->D[1] = VJ->D[1];
    VD->D[2] = VJ->D[0];
    VD->D[3] = VJ->D[1];
    return true;
}

bool trans_xvreplve_b(CPULoongArchState* env, arg_xvreplve_b* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int32_t ele_cnt = 16 / 1;
    for (int i = 0; i < ele_cnt; i++) {
        VD->B[i] = VJ->B[RK & (ele_cnt - 1)];
        VD->B[i + ele_cnt] =
            VJ->B[(RK & (ele_cnt - 1)) + ele_cnt];
    }
    return true;
}

bool trans_xvreplve_h(CPULoongArchState* env, arg_xvreplve_h* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int32_t ele_cnt = 16 / 2;
    for (int i = 0; i < ele_cnt; i++) {
        VD->H[i] = VJ->H[RK & (ele_cnt - 1)];
        VD->H[i + ele_cnt] =
            VJ->H[(RK & (ele_cnt - 1)) + ele_cnt];
    }
    return true;
}

bool trans_xvreplve_w(CPULoongArchState* env, arg_xvreplve_w* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int32_t ele_cnt = 16 / 4;
    for (int i = 0; i < ele_cnt; i++) {
        VD->W[i] = VJ->W[RK & (ele_cnt - 1)];
        VD->W[i + ele_cnt] =
            VJ->W[(RK & (ele_cnt - 1)) + ele_cnt];
    }
    return true;
}

bool trans_xvreplve_d(CPULoongArchState* env, arg_xvreplve_d* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    int32_t ele_cnt = 16 / 8;
    for (int i = 0; i < ele_cnt; i++) {
        VD->D[i] = VJ->D[RK & (ele_cnt - 1)];
        VD->D[i + ele_cnt] =
            VJ->D[(RK & (ele_cnt - 1)) + ele_cnt];
    }
    return true;
}

bool trans_xvseteqz_v(CPULoongArchState* env, arg_xvseteqz_v* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    uint32_t ele_cnt = 32 / 8;
    bool r = 1;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        r &= (VJ->D[i] == 0);
    }
    set_fcc(env, a->cd, r);
    return true;
}

bool trans_xvsetnez_v(CPULoongArchState* env, arg_xvsetnez_v* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    uint32_t ele_cnt = 32 / 8;
    bool r = 0;
    for (uint32_t i = 0; i < ele_cnt; i++) {
        r |= (VJ->D[i] != 0);
    }
    set_fcc(env, a->cd, r);
    return true;
}

VECTOR_HELPER(xvshuf_b, 32, vshuf_b, VD, VJ, VK, VA)
VECTOR_HELPER(xvshuf_h, 32, vshuf_h, VD, VJ, VK)
VECTOR_HELPER(xvshuf_w, 32, vshuf_w, VD, VJ, VK)
VECTOR_HELPER(xvshuf_d, 32, vshuf_d, VD, VJ, VK)

bool trans_xvsub_q(CPULoongArchState* env, arg_xvsub_q* restrict a) {
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    VD->Q[0] = VJ->Q[0] - VK->Q[0];
    VD->Q[1] = VJ->Q[1] - VK->Q[1];
    return true;
}

#undef VECTOR_HELPER_PAIR
#undef VECTOR_HELPER
#undef TRANS_VECTOR_PAIR
#undef TRANS_VECTOR
