/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "sse2.h"

typedef enum ThreeDNowOp {
    INVALID,
    PI2FW,
    PI2FD,
    PF2IW,
    PF2ID,
    PFNACC,
    PFPNACC,
    PFCMPGE,
    PFMIN,
    PFRCP,
    PFRSQRT,
    PFSUB,
    PFADD,
    PFCMPGT,
    PFMAX,
    REFINE,
    PFSUBR,
    PFACC,
    PFCMPEQ,
    PFMUL,
    PMULHRW,
    PSWAPD,
    PAVGUSB,
} ThreeDNowOp;

/* The selector follows ModR/M, SIB, and the displacement. */
static const uint8_t now_opcode[256] = {
    [0x0c] = PI2FW,
    [0x0d] = PI2FD,
    [0x1c] = PF2IW,
    [0x1d] = PF2ID,
    [0x8a] = PFNACC,
    [0x8e] = PFPNACC,
    [0x90] = PFCMPGE,
    [0x94] = PFMIN,
    [0x96] = PFRCP,
    [0x97] = PFRSQRT,
    [0x9a] = PFSUB,
    [0x9e] = PFADD,
    [0xa0] = PFCMPGT,
    [0xa4] = PFMAX,
    [0xa6] = REFINE,
    [0xa7] = REFINE,
    [0xaa] = PFSUBR,
    [0xae] = PFACC,
    [0xb0] = PFCMPEQ,
    [0xb4] = PFMUL,
    [0xb6] = REFINE,
    [0xb7] = PMULHRW,
    [0xbb] = PSWAPD,
    [0xbf] = PAVGUSB,
};

static uint32_t now_fp_lane(ThreeDNowOp op, uint32_t left, uint32_t right,
                            float_status* status) {
    switch (op) {
    case PI2FW:
        return int32_to_float32((int16_t)right, status);
    case PI2FD:
        return int32_to_float32((int32_t)right, status);
    case PF2IW: {
        int32_t value = float32_to_int32_round_to_zero(right, status);
        return MIN(MAX(value, INT16_MIN), INT16_MAX);
    }
    case PF2ID:
        return float32_to_int32_round_to_zero(right, status);
    case PFADD:
        return float32_add(left, right, status);
    case PFSUB:
        return float32_sub(left, right, status);
    case PFSUBR:
        return float32_sub(right, left, status);
    case PFMUL:
        return float32_mul(left, right, status);
    case PFCMPGE:
        return float32_le(right, left, status) ? UINT32_MAX : 0;
    case PFCMPGT:
        return float32_lt(right, left, status) ? UINT32_MAX : 0;
    case PFCMPEQ:
        return float32_eq_quiet(left, right, status) ? UINT32_MAX : 0;
    case PFMAX:
        return float32_lt(left, right, status) ? right : left;
    case PFMIN:
        return float32_lt(right, left, status) ? right : left;
    default:
        g_assert_not_reached();
    }
}

static void now_result(ThreeDNowOp op, X86Vector* result,
                       const X86Vector* left, const X86Vector* right) {
    /* 3DNow! uses its own nearest-even arithmetic and does not update MXCSR. */
    float_status status = {0};
    set_float_2nan_prop_rule(float_2nan_prop_x87, &status);
    set_float_default_nan_pattern(0xc0, &status);

    switch (op) {
    case REFINE:
        /* The reciprocal estimates already use full binary32 precision. */
        result->q[0] = right->q[0];
        break;
    case PSWAPD:
        result->l[0] = right->l[1];
        result->l[1] = right->l[0];
        break;
    case PAVGUSB:
        x86_sse_packed_int(0xe0, 8, result, left, right);
        break;
    case PMULHRW:
        for (unsigned i = 0; i < 4; i++) {
            int32_t product = (int16_t)left->w[i] * (int16_t)right->w[i];
            result->w[i] = (product + 0x8000) >> 16;
        }
        break;
    case PFACC:
    case PFNACC:
    case PFPNACC:
        result->l[0] = now_fp_lane(op == PFACC ? PFADD : PFSUB, left->l[0], left->l[1], &status);
        result->l[1] = now_fp_lane(op == PFNACC ? PFSUB : PFADD, right->l[0], right->l[1], &status);
        break;
    case PFRCP:
    case PFRSQRT: {
        float32 x = right->l[0];
        uint32_t reciprocal = op == PFRCP ? float32_div(float32_one, x, &status) : float32_div(float32_one, float32_sqrt(float32_abs(x), &status), &status);
        if (op == PFRSQRT) {
            reciprocal |= x & UINT32_C(0x80000000);
        }
        result->l[0] = result->l[1] = reciprocal;
        break;
    }
    default:
        for (unsigned i = 0; i < 2; i++) {
            result->l[i] = now_fp_lane(op, left->l[i], right->l[i], &status);
        }
        break;
    }
}

void x86_execute_3dnow(DisasContext* ctx) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (!x86_has(a, X86_FEAT_3DNOW) || ctx->lock) {
        x86_undefined_instruction(cpu);
    }
    Operand rm = x86_decode_modrm(ctx);
    ThreeDNowOp op = now_opcode[x86_fetch(ctx, 1)];
    if (!op || (a->cr[0] & 4)) {
        x86_undefined_instruction(cpu);
    }
    if (a->cr[0] & 8) {
        x86_fault(cpu, 7, 0);
    }
    X86Vector left = x86_simd_reg(a, rm.group, true);
    X86Vector right = x86_simd_load(ctx, rm, 8, true, 0);
    X86Vector result = {0};
    now_result(op, &result, &left, &right);
    x86_simd_write(a, rm.group, true, &result, 0);
    x86_mmx_enter(a);
}
