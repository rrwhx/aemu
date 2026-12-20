/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Zcmp and Zcmt extensions, based on QEMU's RISC-V translation routines.
 * Copyright (c) 2021-2022 PLCT Lab
 */

#include "qemu/osdep.h"
#include "data-access.h"
#include "insns.h"

enum {
    RA = 1,
    SP = 2,
    A0 = 10,
    A1 = 11,
};

/* The list starts with ra, s0 and s1, followed by s2 through s11. */
static const uint8_t stack_regs[] = { RA, 8, 9, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27 };

static bool cm_stack(DisasContext *env, arg_cmpp *a, bool pop)
{
    if (!riscv_cpu_cfg(env)->ext_zcmp || a->urlist < 4) {
        return false;
    }

    unsigned count = a->urlist == 15 ? ARRAY_SIZE(stack_regs) : a->urlist - 3;
    uint64_t adjust = ROUND_UP(count * sizeof(uint64_t), 16) + a->spimm;
    uint64_t sp = get_gpr(env, SP);
    uint64_t top = pop ? sp + adjust : sp;
    uint64_t addr = top - sizeof(uint64_t);

    for (unsigned i = count; i > 0; i--, addr -= sizeof(uint64_t)) {
        unsigned reg = stack_regs[i - 1];
        if (pop) {
            set_gpr(env, reg, riscv_ld(env, addr, sizeof(uint64_t)));
        } else {
            riscv_st(env, addr, sizeof(uint64_t), get_gpr(env, reg));
        }
    }
    set_gpr(env, SP, pop ? top : top - adjust);
    return true;
}

bool trans_cm_push(DisasContext *env, arg_cm_push *a)
{
    return cm_stack(env, a, false);
}

bool trans_cm_pop(DisasContext *env, arg_cm_pop *a)
{
    return cm_stack(env, a, true);
}

static bool cm_popret(InterpInsnContext *ctx, arg_cmpp *a, bool zero)
{
    DisasContext *env = ctx->env;
    if (!cm_stack(env, a, true)) {
        return false;
    }
    if (zero) {
        set_gpr(env, A0, 0);
    }
    return interp_branch(ctx, true, riscv_pc_address(env, get_gpr(env, RA)));
}

bool trans_cm_popret(InterpInsnContext *ctx, arg_cm_popret *a)
{
    return cm_popret(ctx, a, false);
}

bool trans_cm_popretz(InterpInsnContext *ctx, arg_cm_popretz *a)
{
    return cm_popret(ctx, a, true);
}

bool trans_cm_mva01s(DisasContext *env, arg_cm_mva01s *a)
{
    if (!riscv_cpu_cfg(env)->ext_zcmp) {
        return false;
    }
    set_gpr(env, A0, RS1);
    set_gpr(env, A1, RS2);
    return true;
}

bool trans_cm_mvsa01(DisasContext *env, arg_cm_mvsa01 *a)
{
    if (!riscv_cpu_cfg(env)->ext_zcmp || a->rs1 == a->rs2) {
        return false;
    }
    set_gpr(env, a->rs1, get_gpr(env, A0));
    set_gpr(env, a->rs2, get_gpr(env, A1));
    return true;
}

bool trans_cm_jalt(InterpInsnContext *ctx, arg_cm_jalt *a)
{
    DisasContext *env = ctx->env;
    if (!riscv_cpu_cfg(env)->ext_zcmt) {
        return false;
    }
    uint64_t jvt = helper_csrr(env, CSR_JVT);
    if (jvt & JVT_MODE) {
        return false;
    }
    uint64_t target;
    interp_load_bytes(env_cpu(env), (jvt & JVT_BASE) + a->index * sizeof(uint64_t),
                      &target, sizeof(target), MMU_INST_FETCH);
    if (a->index >= 32) {
        set_gpr(env, RA, ctx->next_pc);
    }
    return interp_branch(ctx, true, riscv_pc_address(env, le64_to_cpu(target) & ~UINT64_C(1)));
}
