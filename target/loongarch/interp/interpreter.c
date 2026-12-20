#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/crc32.h"
#include "hw/core/interp-machine.h"
#include "exec/memory-access.h"
#include "insns.h"
#include "internals.h"
#include "fpu/softfloat.h"
#ifdef CONFIG_USER_ONLY
#include "qemu/atomic.h"
#endif

static _Noreturn void misaligned_fetch(CPUState* cpu, uint64_t pc) {
    interp_check_fetch_alignment(cpu, pc);
    cpu_env(cpu)->CSR_BADV = pc;
    do_raise_exception(cpu_env(cpu), EXCCODE_ADEF, 0);
}

static inline int plus_1(DisasContext* env, int x) {
    return x + 1;
}

static inline int shl_1(DisasContext* env, int x) {
    return x * 2;
}

static inline int shl_2(DisasContext* env, int x) {
    return x * 4;
}

static inline int shl_3(DisasContext* env, int x) {
    return x * 8;
}
#include "trans_la.c.inc"

GPR_INSN(add_w, sext32(RJ + RK))
GPR_INSN(add_d, RJ + RK)
GPR_INSN(sub_w, sext32(RJ - RK))
GPR_INSN(sub_d, RJ - RK)
GPR_INSN(slt, (int64_t)RJ < (int64_t)RK)
GPR_INSN(sltu, RJ < RK)
GPR_INSN(slti, (int64_t)RJ < a->imm)
GPR_INSN(sltui, RJ < (uint64_t)a->imm)
GPR_INSN(nor, ~(RJ | RK))
GPR_INSN(and, RJ& RK)
GPR_INSN(or, RJ | RK)
GPR_INSN(xor, RJ ^ RK)
GPR_INSN(orn, RJ | ~RK)
GPR_INSN(andn, RJ & ~RK)

GPR_INSN(mul_w, sext32(RJ* RK))
GPR_INSN(mul_d, RJ* RK)
GPR_INSN(mulh_w, ((int64_t)(int32_t)RJ * (int32_t)RK) >> 32)
GPR_INSN(mulh_wu, sext32(((uint64_t)(uint32_t)RJ * (uint32_t)RK) >> 32))
GPR_INSN(mulh_d, insn_mulh(RJ, RK))
GPR_INSN(mulh_du, insn_mulhu(RJ, RK))
GPR_INSN(mulw_d_w, (int64_t)(int32_t)RJ*(int32_t)RK)
GPR_INSN(mulw_d_wu, (uint64_t)(uint32_t)RJ*(uint32_t)RK)

/* Match QEMU for zero divisors. Widen signed dividends for MIN / -1. */
static inline uint64_t divisor(uint64_t value) {
    return value ? value : 1;
}

GPR_INSN(div_w, sext32((int64_t)(int32_t)RJ / (int64_t)divisor((int32_t)RK)))
GPR_INSN(mod_w, sext32((int64_t)(int32_t)RJ % (int64_t)divisor((int32_t)RK)))
GPR_INSN(div_wu, sext32((uint32_t)RJ / divisor((uint32_t)RK)))
GPR_INSN(mod_wu, sext32((uint32_t)RJ % divisor((uint32_t)RK)))
GPR_INSN(div_d, (__int128)(int64_t)RJ / (int64_t)divisor(RK))
GPR_INSN(mod_d, (__int128)(int64_t)RJ % (int64_t)divisor(RK))
GPR_INSN(div_du, RJ / divisor(RK))
GPR_INSN(mod_du, RJ % divisor(RK))

GPR_INSN(alsl_w, sext32((RJ << a->sa) + RK))
GPR_INSN(alsl_wu, (uint32_t)((RJ << a->sa) + RK))
GPR_INSN(alsl_d, (RJ << a->sa) + RK)
GPR_INSN(lu12i_w, (uint64_t)a->imm << 12)
GPR_INSN(lu32i_d, (uint32_t)RD | ((uint64_t)a->imm << 32))
GPR_INSN(lu52i_d, deposit64(RJ, 52, 12, a->imm))
GPR_INSN(pcaddi, env->pc + ((uint64_t)a->imm << 2))
GPR_INSN(pcalau12i, (env->pc + ((uint64_t)a->imm << 12)) & ~UINT64_C(0xfff))
GPR_INSN(pcaddu12i, env->pc + ((uint64_t)a->imm << 12))
GPR_INSN(pcaddu18i, env->pc + ((uint64_t)a->imm << 18))
GPR_INSN(addi_w, sext32(RJ + a->imm))
GPR_INSN(addi_d, RJ + a->imm)
GPR_INSN(addu16i_d, RJ + ((uint64_t)a->imm << 16))
GPR_INSN(andi, RJ & a->imm)
GPR_INSN(ori, RJ | a->imm)
GPR_INSN(xori, RJ ^ a->imm)

GPR_INSN(sll_w, insn_sllw(RJ, RK))
GPR_INSN(srl_w, insn_srlw(RJ, RK))
GPR_INSN(sra_w, insn_sraw(RJ, RK))
GPR_INSN(sll_d, RJ << (RK & 63))
GPR_INSN(srl_d, RJ >> (RK & 63))
GPR_INSN(sra_d, (int64_t)RJ >> (RK & 63))
GPR_INSN(rotr_w, sext32(ror32(RJ, RK & 31)))
GPR_INSN(rotr_d, ror64(RJ, RK & 63))
GPR_INSN(slli_w, insn_sllw(RJ, a->imm))
GPR_INSN(srli_w, insn_srlw(RJ, a->imm))
GPR_INSN(srai_w, insn_sraw(RJ, a->imm))
GPR_INSN(slli_d, RJ << a->imm)
GPR_INSN(srli_d, RJ >> a->imm)
GPR_INSN(srai_d, (int64_t)RJ >> a->imm)
GPR_INSN(rotri_w, sext32(ror32(RJ, a->imm)))
GPR_INSN(rotri_d, ror64(RJ, a->imm))

GPR_INSN(ext_w_h, (int16_t)RJ)
GPR_INSN(ext_w_b, (int8_t)RJ)
GPR_INSN(clo_w, clo32(RJ))
GPR_INSN(clz_w, clz32(RJ))
GPR_INSN(cto_w, cto32(RJ))
GPR_INSN(ctz_w, ctz32(RJ))
GPR_INSN(clo_d, clo64(RJ))
GPR_INSN(clz_d, clz64(RJ))
GPR_INSN(cto_d, cto64(RJ))
GPR_INSN(ctz_d, ctz64(RJ))

static uint64_t swap_adjacent(uint64_t value, uint64_t mask, unsigned shift) {
    return ((value >> shift) & mask) | ((value & mask) << shift);
}

GPR_INSN(revb_2h, sext32(swap_adjacent(RJ, 0x00ff00ff, 8)))
GPR_INSN(revb_4h, swap_adjacent(RJ, UINT64_C(0x00ff00ff00ff00ff), 8))
GPR_INSN(revb_2w, ror64(bswap64(RJ), 32))
GPR_INSN(revb_d, bswap64(RJ))
GPR_INSN(revh_2w, swap_adjacent(RJ, UINT64_C(0x0000ffff0000ffff), 16))
GPR_INSN(revh_d, ror64(swap_adjacent(RJ, UINT64_C(0x0000ffff0000ffff), 16), 32))

GPR_INSN(bitrev_4b, sext32(insn_brev8(RJ)))
GPR_INSN(bitrev_8b, insn_brev8(RJ))
GPR_INSN(bitrev_w, sext32(revbit32(RJ)))
GPR_INSN(bitrev_d, revbit64(RJ))

bool trans_bytepick_w(CPULoongArchState* env, arg_bytepick_w* restrict a) {
    uint64_t t = (RK << 32) | (uint32_t)RJ;
    WRITE_RD(sext32(t >> (32 - a->sa * 8)));
    return true;
}
bool trans_bytepick_d(CPULoongArchState* env, arg_bytepick_d* restrict a) {
    uint64_t high = RK << (a->sa * 8);
    uint64_t low = a->sa ? RJ >> (64 - a->sa * 8) : 0;
    WRITE_RD(high | low);
    return true;
}

GPR_INSN(maskeqz, RK == 0 ? 0 : RJ)
GPR_INSN(masknez, RK != 0 ? 0 : RJ)

GPR_INSN_IF(bstrins_w, a->ls <= a->ms, sext32(deposit32(RD, a->ls, a->ms - a->ls + 1, RJ)))
GPR_INSN_IF(bstrins_d, a->ls <= a->ms, deposit64(RD, a->ls, a->ms - a->ls + 1, RJ))
GPR_INSN_IF(bstrpick_w, a->ls <= a->ms, sext32(extract32(RJ, a->ls, a->ms - a->ls + 1)))
GPR_INSN_IF(bstrpick_d, a->ls <= a->ms, extract64(RJ, a->ls, a->ms - a->ls + 1))

GPR_INSN(crc_w_b_w, sext32(crc32_update_le(RK, RJ, 1, crc32_ieee)))
GPR_INSN(crc_w_h_w, sext32(crc32_update_le(RK, RJ, 2, crc32_ieee)))
GPR_INSN(crc_w_w_w, sext32(crc32_update_le(RK, RJ, 4, crc32_ieee)))
GPR_INSN(crc_w_d_w, sext32(crc32_update_le(RK, RJ, 8, crc32_ieee)))
GPR_INSN(crcc_w_b_w, sext32(crc32_update_le(RK, RJ, 1, crc32_castagnoli)))
GPR_INSN(crcc_w_h_w, sext32(crc32_update_le(RK, RJ, 2, crc32_castagnoli)))
GPR_INSN(crcc_w_w_w, sext32(crc32_update_le(RK, RJ, 4, crc32_castagnoli)))
GPR_INSN(crcc_w_d_w, sext32(crc32_update_le(RK, RJ, 8, crc32_castagnoli)))

bool trans_asrtle_d(CPULoongArchState* env, arg_asrtle_d* restrict a) {
    if ((int64_t)RJ > (int64_t)RK) {
        env->CSR_BADV = RJ;
        do_raise_exception(env, EXCCODE_BCE, 0);
    }
    return true;
}
bool trans_asrtgt_d(CPULoongArchState* env, arg_asrtgt_d* restrict a) {
    if ((int64_t)RJ <= (int64_t)RK) {
        env->CSR_BADV = RJ;
        do_raise_exception(env, EXCCODE_BCE, 0);
    }
    return true;
}

BRANCH_INSN(b, true, env->pc + a->offs)
BRANCH_INSN(beqz, RJ == 0, env->pc + a->offs)
BRANCH_INSN(bnez, RJ != 0, env->pc + a->offs)
BRANCH_INSN(beq, RJ == RD, env->pc + a->offs)
BRANCH_INSN(bne, RJ != RD, env->pc + a->offs)
BRANCH_INSN(blt, (int64_t)RJ < (int64_t)RD, env->pc + a->offs)
BRANCH_INSN(bge, (int64_t)RJ >= (int64_t)RD, env->pc + a->offs)
BRANCH_INSN(bltu, RJ < RD, env->pc + a->offs)
BRANCH_INSN(bgeu, RJ >= RD, env->pc + a->offs)

bool trans_bceqz(InterpInsnContext* ctx, arg_bceqz* restrict a) {
    DisasContext* env = ctx->env;
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    bool taken = get_fcc(env, a->cj) == 0;
    return interp_branch(ctx, taken, env->pc + a->offs);
}
bool trans_bcnez(InterpInsnContext* ctx, arg_bcnez* restrict a) {
    DisasContext* env = ctx->env;
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    bool taken = get_fcc(env, a->cj) != 0;
    return interp_branch(ctx, taken, env->pc + a->offs);
}
bool trans_jirl(InterpInsnContext* ctx, arg_jirl* restrict a) {
    DisasContext* env = ctx->env;
    uint64_t target = RJ + a->imm;
    WRITE_RD(ctx->next_pc);
    return interp_branch(ctx, true, target);
}

bool trans_bl(InterpInsnContext* ctx, arg_bl* restrict a) {
    DisasContext* env = ctx->env;
    set_gpr(env, 1, ctx->next_pc);
    uint64_t target = env->pc + a->offs;
    return interp_branch(ctx, true, target);
}

bool trans_frecipe_d(DisasContext* env, arg_frecipe_d* a) {
    if (!FIELD_EX32(env->cpucfg[2], CPUCFG2, FRECIPE)) {
        return false;
    }
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return trans_frecip_d(env, a);
}
bool trans_frecipe_s(DisasContext* env, arg_frecipe_s* a) {
    if (!FIELD_EX32(env->cpucfg[2], CPUCFG2, FRECIPE)) {
        return false;
    }
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return trans_frecip_s(env, a);
}
bool trans_vfrecipe_d(DisasContext* env, arg_vfrecipe_d* a) {
    if (!FIELD_EX32(env->cpucfg[2], CPUCFG2, FRECIPE)) {
        return false;
    }
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    return trans_vfrecip_d(env, a);
}
bool trans_vfrecipe_s(DisasContext* env, arg_vfrecipe_s* a) {
    if (!FIELD_EX32(env->cpucfg[2], CPUCFG2, FRECIPE)) {
        return false;
    }
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    return trans_vfrecip_s(env, a);
}
bool trans_xvfrecipe_d(DisasContext* env, arg_xvfrecipe_d* a) {
    if (!FIELD_EX32(env->cpucfg[2], CPUCFG2, FRECIPE)) {
        return false;
    }
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    return trans_xvfrecip_d(env, a);
}
bool trans_xvfrecipe_s(DisasContext* env, arg_xvfrecipe_s* a) {
    if (!FIELD_EX32(env->cpucfg[2], CPUCFG2, FRECIPE)) {
        return false;
    }
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    return trans_xvfrecip_s(env, a);
}
bool trans_frsqrte_d(DisasContext* env, arg_frsqrte_d* a) {
    if (!FIELD_EX32(env->cpucfg[2], CPUCFG2, FRECIPE)) {
        return false;
    }
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return trans_frsqrt_d(env, a);
}
bool trans_frsqrte_s(DisasContext* env, arg_frsqrte_s* a) {
    if (!FIELD_EX32(env->cpucfg[2], CPUCFG2, FRECIPE)) {
        return false;
    }
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    return trans_frsqrt_s(env, a);
}
bool trans_vfrsqrte_d(DisasContext* env, arg_vfrsqrte_d* a) {
    if (!FIELD_EX32(env->cpucfg[2], CPUCFG2, FRECIPE)) {
        return false;
    }
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    return trans_vfrsqrt_d(env, a);
}
bool trans_vfrsqrte_s(DisasContext* env, arg_vfrsqrte_s* a) {
    if (!FIELD_EX32(env->cpucfg[2], CPUCFG2, FRECIPE)) {
        return false;
    }
    if (!loongarch_begin_fpu(env, 16)) {
        return false;
    }
    return trans_vfrsqrt_s(env, a);
}
bool trans_xvfrsqrte_d(DisasContext* env, arg_xvfrsqrte_d* a) {
    if (!FIELD_EX32(env->cpucfg[2], CPUCFG2, FRECIPE)) {
        return false;
    }
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    return trans_xvfrsqrt_d(env, a);
}
bool trans_xvfrsqrte_s(DisasContext* env, arg_xvfrsqrte_s* a) {
    if (!FIELD_EX32(env->cpucfg[2], CPUCFG2, FRECIPE)) {
        return false;
    }
    if (!loongarch_begin_fpu(env, 32)) {
        return false;
    }
    return trans_xvfrsqrt_s(env, a);
}

bool trans_llacq_w(DisasContext* env, arg_llacq_w* a) {
    if (!FIELD_EX32(env->cpucfg[2], CPUCFG2, LLACQ_SCREL)) {
        return false;
    }
    bool handled = trans_ll_w(env, a);
#ifdef CONFIG_USER_ONLY
    smp_mb_acquire();
#endif
    return handled;
}
bool trans_llacq_d(DisasContext* env, arg_llacq_d* a) {
    if (!FIELD_EX32(env->cpucfg[2], CPUCFG2, LLACQ_SCREL)) {
        return false;
    }
    bool handled = trans_ll_d(env, a);
#ifdef CONFIG_USER_ONLY
    smp_mb_acquire();
#endif
    return handled;
}
bool trans_screl_w(DisasContext* env, arg_screl_w* a) {
    if (!FIELD_EX32(env->cpucfg[2], CPUCFG2, LLACQ_SCREL)) {
        return false;
    }
#ifdef CONFIG_USER_ONLY
    smp_mb_release();
#endif
    return trans_sc_w(env, a);
}
bool trans_screl_d(DisasContext* env, arg_screl_d* a) {
    if (!FIELD_EX32(env->cpucfg[2], CPUCFG2, LLACQ_SCREL)) {
        return false;
    }
#ifdef CONFIG_USER_ONLY
    smp_mb_release();
#endif
    return trans_sc_d(env, a);
}

// lbt
#define TRANS_X86(name)                                         \
    bool trans_x86##name(DisasContext* env, arg_x86##name* a) { \
        loongarch_begin_lbt(env);                               \
        helper_lbt_x86##name(env, RJ, RK);                      \
        return true;                                            \
    }
#define TRANS_X86I(name, field)                                 \
    bool trans_x86##name(DisasContext* env, arg_x86##name* a) { \
        loongarch_begin_lbt(env);                               \
        helper_lbt_x86##name(env, RJ, a->imm);                  \
        return true;                                            \
    }
#define TRANS_X86MJ(name)                                       \
    bool trans_x86##name(DisasContext* env, arg_x86##name* a) { \
        loongarch_begin_lbt(env);                               \
        helper_lbt_x86##name(env, RJ);                          \
        return true;                                            \
    }
#define TRANS_X86E(name)                                        \
    bool trans_x86##name(DisasContext* env, arg_x86##name* a) { \
        loongarch_begin_lbt(env);                               \
        helper_lbt_x86##name(env);                              \
        return true;                                            \
    }

TRANS_X86(add_wu)
TRANS_X86(add_du)
TRANS_X86(sub_wu)
TRANS_X86(sub_du)
TRANS_X86(add_b)
TRANS_X86(add_h)
TRANS_X86(add_w)
TRANS_X86(add_d)
TRANS_X86(sub_b)
TRANS_X86(sub_h)
TRANS_X86(sub_w)
TRANS_X86(sub_d)
TRANS_X86(adc_b)
TRANS_X86(adc_h)
TRANS_X86(adc_w)
TRANS_X86(adc_d)
TRANS_X86(sbc_b)
TRANS_X86(sbc_h)
TRANS_X86(sbc_w)
TRANS_X86(sbc_d)
TRANS_X86(sll_b)
TRANS_X86(sll_h)
TRANS_X86(sll_w)
TRANS_X86(sll_d)
TRANS_X86(srl_b)
TRANS_X86(srl_h)
TRANS_X86(srl_w)
TRANS_X86(srl_d)
TRANS_X86(sra_b)
TRANS_X86(sra_h)
TRANS_X86(sra_w)
TRANS_X86(sra_d)
TRANS_X86(rotr_b)
TRANS_X86(rotr_h)
TRANS_X86(rotr_w)
TRANS_X86(rotr_d)
TRANS_X86(rotl_b)
TRANS_X86(rotl_h)
TRANS_X86(rotl_w)
TRANS_X86(rotl_d)
TRANS_X86(rcr_b)
TRANS_X86(rcr_h)
TRANS_X86(rcr_w)
TRANS_X86(rcr_d)
TRANS_X86(rcl_b)
TRANS_X86(rcl_h)
TRANS_X86(rcl_w)
TRANS_X86(rcl_d)
TRANS_X86(and_b)
TRANS_X86(and_h)
TRANS_X86(and_w)
TRANS_X86(and_d)
TRANS_X86(or_b)
TRANS_X86(or_h)
TRANS_X86(or_w)
TRANS_X86(or_d)
TRANS_X86(xor_b)
TRANS_X86(xor_h)
TRANS_X86(xor_w)
TRANS_X86(xor_d)
TRANS_X86(mul_w)
TRANS_X86(mul_wu)
TRANS_X86(mul_d)
TRANS_X86(mul_du)
TRANS_X86(mul_b)
TRANS_X86(mul_bu)
TRANS_X86(mul_h)
TRANS_X86(mul_hu)

TRANS_X86MJ(inc_b)
TRANS_X86MJ(inc_h)
TRANS_X86MJ(inc_w)
TRANS_X86MJ(inc_d)
TRANS_X86MJ(dec_b)
TRANS_X86MJ(dec_h)
TRANS_X86MJ(dec_w)
TRANS_X86MJ(dec_d)
TRANS_X86I(slli_b, a->imm)
TRANS_X86I(slli_h, a->imm)
TRANS_X86I(slli_w, a->imm)
TRANS_X86I(slli_d, a->imm)
TRANS_X86I(srli_b, a->imm)
TRANS_X86I(srli_h, a->imm)
TRANS_X86I(srli_w, a->imm)
TRANS_X86I(srli_d, a->imm)
TRANS_X86I(srai_b, a->imm)
TRANS_X86I(srai_h, a->imm)
TRANS_X86I(srai_w, a->imm)
TRANS_X86I(srai_d, a->imm)
TRANS_X86I(rotri_b, a->imm)
TRANS_X86I(rotri_h, a->imm)
TRANS_X86I(rotri_w, a->imm)
TRANS_X86I(rotri_d, a->imm)
TRANS_X86I(rcri_b, a->imm)
TRANS_X86I(rcri_h, a->imm)
TRANS_X86I(rcri_w, a->imm)
TRANS_X86I(rcri_d, a->imm)
TRANS_X86I(rotli_b, a->imm)
TRANS_X86I(rotli_h, a->imm)
TRANS_X86I(rotli_w, a->imm)
TRANS_X86I(rotli_d, a->imm)
TRANS_X86I(rcli_b, a->imm)
TRANS_X86I(rcli_h, a->imm)
TRANS_X86I(rcli_w, a->imm)
TRANS_X86I(rcli_d, a->imm)
#undef TRANS_X86MJ
#undef TRANS_X86I
#undef TRANS_X86

#define TRANS_ADC(name)                                   \
    bool trans_##name(DisasContext* env, arg_##name* a) { \
        loongarch_begin_lbt(env);                         \
        WRITE_RD(helper_lbt_##name(env, RJ, RK));         \
        return true;                                      \
    }
TRANS_ADC(adc_b) // trans_adc_b
TRANS_ADC(adc_h) // trans_adc_h
TRANS_ADC(adc_w) // trans_adc_w
TRANS_ADC(adc_d) // trans_adc_d
TRANS_ADC(sbc_b) // trans_sbc_b
TRANS_ADC(sbc_h) // trans_sbc_h
TRANS_ADC(sbc_w) // trans_sbc_w
TRANS_ADC(sbc_d) // trans_sbc_d
TRANS_ADC(rcr_b) // trans_rcr_b
TRANS_ADC(rcr_h) // trans_rcr_h
TRANS_ADC(rcr_w) // trans_rcr_w
TRANS_ADC(rcr_d) // trans_rcr_d
#undef TRANS_ADC

#define TRANS_ADCI(name)                                  \
    bool trans_##name(DisasContext* env, arg_##name* a) { \
        loongarch_begin_lbt(env);                         \
        WRITE_RD(helper_lbt_##name(env, RJ, a->imm));     \
        return true;                                      \
    }
TRANS_ADCI(rcri_b) // trans_rcri_b
TRANS_ADCI(rcri_h) // trans_rcri_h
TRANS_ADCI(rcri_w) // trans_rcri_w
TRANS_ADCI(rcri_d) // trans_rcri_d
#undef TRANS_ADCI

bool trans_setx86j(DisasContext* env, arg_setx86j* a) {
    loongarch_begin_lbt(env);
    WRITE_RD(helper_lbt_setx86j(env, a->imm));
    return true;
}

bool trans_x86mfflag(DisasContext* env, arg_x86mfflag* a) {
    loongarch_begin_lbt(env);
    WRITE_RD(helper_lbt_x86mfflag(env, a->imm));
    return true;
}

bool trans_x86mtflag(DisasContext* env, arg_x86mtflag* a) {
    loongarch_begin_lbt(env);
    helper_lbt_x86mtflag(env, RD, a->imm);
    return true;
}

bool trans_x86loope(DisasContext* env, arg_x86loope* a) {
    loongarch_begin_lbt(env);
    WRITE_RD(helper_lbt_x86loop(env, RJ, 0));
    set_gpr(env, a->rj, RJ - 1);
    return true;
}

bool trans_x86loopne(DisasContext* env, arg_x86loopne* a) {
    loongarch_begin_lbt(env);
    WRITE_RD(helper_lbt_x86loop(env, RJ, 1));
    set_gpr(env, a->rj, RJ - 1);
    return true;
}

bool trans_gr2scr(DisasContext* env, arg_gr2scr* a) {
    loongarch_begin_lbt(env);
    helper_lbt_gr2scr(env, a->sd, a->rj);
    return true;
}

bool trans_scr2gr(DisasContext* env, arg_scr2gr* a) {
    loongarch_begin_lbt(env);
    helper_lbt_scr2gr(env, a->rd, a->sj);
    return true;
}

bool trans_jiscr0(InterpInsnContext* ctx, arg_jiscr0* a) {
    DisasContext* env = ctx->env;
    loongarch_begin_lbt(env);
    uint64_t target = env->scr[0] + a->offs;
    return interp_branch(ctx, true, target);
}

bool trans_jiscr1(InterpInsnContext* ctx, arg_jiscr1* a) {
    DisasContext* env = ctx->env;
    loongarch_begin_lbt(env);
    env->scr[0] = env->pc;
    uint64_t target = env->scr[1] + a->offs;
    return interp_branch(ctx, true, target);
}

// lbt x86 x87 fp
bool trans_x86clrtm(DisasContext* env, arg_x86clrtm* a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    loongarch_begin_lbt(env);
    env->fcsr0 &= ~(1 << 6);
    return true;
}
bool trans_x86settm(DisasContext* env, arg_x86settm* a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    loongarch_begin_lbt(env);
    env->fcsr0 |= 1 << 6;
    return true;
}
bool trans_x86dectop(DisasContext* env, arg_x86dectop* a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    loongarch_begin_lbt(env);
    env->x86_top = (env->x86_top + 8 - 1) % 8;
    return true;
}
bool trans_x86inctop(DisasContext* env, arg_x86inctop* a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    loongarch_begin_lbt(env);
    env->x86_top = (env->x86_top + 1) % 8;
    return true;
}
bool trans_x86mftop(DisasContext* env, arg_x86mftop* a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    loongarch_begin_lbt(env);
    WRITE_RD(env->x86_top);
    return true;
}
bool trans_x86mttop(DisasContext* env, arg_x86mttop* a) {
    if (!loongarch_begin_fpu(env, 8)) {
        return false;
    }
    loongarch_begin_lbt(env);
    env->x86_top = a->ptr;
    return true;
}

bool trans_addu12i_d(DisasContext* env, arg_addu12i_d* a) {
    return false;
}
bool trans_addu12i_w(DisasContext* env, arg_addu12i_w* a) {
    return false;
}
bool trans_fcvt_d_ld(DisasContext* env, arg_fcvt_d_ld* a) {
    return false;
}
bool trans_fcvt_ld_d(DisasContext* env, arg_fcvt_ld_d* a) {
    return false;
}
bool trans_fcvt_ud_d(DisasContext* env, arg_fcvt_ud_d* a) {
    return false;
}
bool trans_rotr_b(DisasContext* env, arg_rotr_b* a) {
    return false;
}
bool trans_rotr_h(DisasContext* env, arg_rotr_h* a) {
    return false;
}
bool trans_rotri_b(DisasContext* env, arg_rotri_b* a) {
    return false;
}
bool trans_rotri_h(DisasContext* env, arg_rotri_h* a) {
    return false;
}
bool trans_x86settag(DisasContext* env, arg_x86settag* a) {
    return false;
}

static bool decode_word(void* opaque, uint32_t word, DecodedInsn* slot) {
    return decode(opaque, word, slot);
}

static _Noreturn void illegal_word(CPUState* cpu, uint32_t insn) {
    qemu_log_mask(LOG_UNIMP | LOG_GUEST_ERROR,
                  "undefined pc=0x%" PRIx64 " insn=0x%08x\n", cpu_env(cpu)->pc, insn);
    do_raise_exception(cpu_env(cpu), EXCCODE_INE, 0);
}

static inline InterpInsnContext prepare_word(CPUState* cpu, uint32_t bits, uint64_t next_pc) {
    return (InterpInsnContext){.env = cpu_env(cpu), .next_pc = next_pc};
}

#include "accel/interp/word-step.c.inc"
