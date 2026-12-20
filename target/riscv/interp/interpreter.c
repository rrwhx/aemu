#include "qemu/osdep.h"
#include "exec/interp-control.h"
#include "hw/core/interp-machine.h"
#include "exec/memory-access.h"
#include "data-access.h"
#include "insns.h"
#include "vector_helper.h"
#include "tcg/tcg-gvec-desc.h"
#include "fpu/softfloat.h"

#ifdef CONFIG_USER_ONLY
#include "linux-user/interp.h"
#endif

#include "qemu/emu-utils.h"

#include <stdalign.h>

static int ex_plus_1(DisasContext* env, int nf) {
    return nf + 1;
}

#define EX_SH(amount)                                                                  \
    __attribute__((unused)) static int ex_shift_##amount(DisasContext* env, int imm) { \
        return (int32_t)((uint32_t)imm << amount);                                     \
    }
EX_SH(1)
EX_SH(2)
EX_SH(3)
EX_SH(4)
EX_SH(12)

static int ex_rvc_register(DisasContext* env, int reg) {
    return 8 + reg;
}

static int ex_sreg_register(DisasContext* env, int reg) {
    return reg < 2 ? reg + 8 : reg + 16;
}

/* For RV64 the compressed shift count is already the encoded immediate. */
static int ex_rvc_shiftli(DisasContext* env, int imm) {
    return imm;
}

static int ex_rvc_shiftri(DisasContext* env, int imm) {
    return imm;
}

#include "trans_rv32.c.inc"
#include "trans_rv16.c.inc"

static inline unsigned riscv_insn_length(uint32_t insn) {
    return (insn & 3) == 3 ? 4 : 2;
}

static inline uint16_t fetch_parcel(const uint8_t* host) {
    return le16_to_cpu(__atomic_load_n((const uint16_t*)host, __ATOMIC_RELAXED));
}

static inline uint32_t fetch_aligned_word(const uint8_t* host) {
    /* Ziccif guarantees an atomic fetch for an aligned 32-bit word. */
    return le32_to_cpu(__atomic_load_n((const uint32_t*)host, __ATOMIC_RELAXED));
}

static _Noreturn void misaligned_fetch(CPUState* cpu, uint64_t pc) {
    interp_check_fetch_alignment(cpu, pc);
    cpu_env(cpu)->badaddr = pc;
    riscv_raise_exception(cpu_env(cpu), RISCV_EXCP_INST_ADDR_MIS, 0);
}

InterpWord interp_fetch_word(CPUState* cpu, uint64_t pc) {
    CodeMapping mapping = interp_fetch_mapping(cpu, pc, 2);
    bool aligned = !(pc & 2);
    if (mapping.whole_page && aligned) {
        uint32_t word = fetch_aligned_word(mapping.host);
        unsigned length = riscv_insn_length(word);
        return (InterpWord){length == 2 ? (uint16_t)word : word, length};
    }

    /* The first parcel alone can be executable. Only require the second
     * for a 32-bit instruction, even within a single PMP-protected page. */
    uint16_t low = fetch_parcel(mapping.host);
    if (riscv_insn_length(low) == 2) {
        return (InterpWord){low, 2};
    }
    if (aligned) {
        return (InterpWord){fetch_aligned_word(interp_fetch_mapping(cpu, pc, 4).host), 4};
    }

    const uint8_t* next;
    if (mapping.whole_page && exec_page_remaining(pc) >= 4) {
        next = mapping.host + 2;
    } else {
        if (exec_page_remaining(pc) == 2) {
            INTERP_COUNT(cpu, split_fetches);
        }
        /* Report the first parcel even if the next translation faults. */
        interp_plugin_fetch(0, low, 2);
        next = interp_fetch_mapping(cpu, pc + 2, 2).host;
    }
    return (InterpWord){low | (uint32_t)fetch_parcel(next) << 16, 4};
}

/*
 * A declined pattern lets decodetree try another member of its overlap group.
 * A recognized illegal instruction takes the trap immediately.
 */
#define UNSUPPORTED(name)                                 \
    bool trans_##name(DisasContext* env, arg_##name* a) { \
        return false;                                     \
    }

#define ILLEGAL_INSN(name)                                      \
    bool trans_##name(DisasContext* env, arg_##name* a) {       \
        riscv_raise_exception(env, RISCV_EXCP_ILLEGAL_INST, 0); \
    }

ILLEGAL_INSN(addd)
ILLEGAL_INSN(addid)
ILLEGAL_INSN(subd)
ILLEGAL_INSN(slld)
ILLEGAL_INSN(sllid)
ILLEGAL_INSN(srad)
ILLEGAL_INSN(sraid)
ILLEGAL_INSN(srld)
ILLEGAL_INSN(muld)
ILLEGAL_INSN(srlid)
ILLEGAL_INSN(divd)
ILLEGAL_INSN(divud)
ILLEGAL_INSN(remud)
ILLEGAL_INSN(remd)
ILLEGAL_INSN(ldu)

UNSUPPORTED(lq)
UNSUPPORTED(sq)

GPR_INSN(add, RS1 + RS2)
GPR_INSN(sub, RS1 - RS2)
GPR_INSN(addi, RS1 + a->imm)
GPR_INSN(addw, sext32(RS1 + RS2))
GPR_INSN(subw, sext32(RS1 - RS2))
GPR_INSN(addiw, sext32(RS1 + a->imm))
GPR_INSN(sllw, insn_sllw(RS1, RS2))
GPR_INSN(srlw, insn_srlw(RS1, RS2))
GPR_INSN(sraw, insn_sraw(RS1, RS2))
GPR_INSN(slliw, insn_sllw(RS1, a->shamt))
GPR_INSN(srliw, insn_srlw(RS1, a->shamt))
GPR_INSN(sraiw, insn_sraw(RS1, a->shamt))

ILLEGAL_INSN(rev8_32)

ILLEGAL_INSN(aes32dsi)
ILLEGAL_INSN(aes32dsmi)
ILLEGAL_INSN(aes32esi)
ILLEGAL_INSN(aes32esmi)

GPR_INSN(and, RS1& RS2)
GPR_INSN(andi, RS1 & a->imm)
GPR_INSN(or, RS1 | RS2)
GPR_INSN(ori, RS1 | a->imm)
GPR_INSN(xor, RS1 ^ RS2)
GPR_INSN(xori, RS1 ^ a->imm)
GPR_INSN(auipc, riscv_pc_address(env, env->pc + a->imm))

#define BRANCH_TARGET riscv_pc_address(env, env->pc + a->imm)
BRANCH_INSN(beq, RS1 == RS2, BRANCH_TARGET)
BRANCH_INSN(bne, RS1 != RS2, BRANCH_TARGET)
BRANCH_INSN(blt, (int64_t)RS1 < (int64_t)RS2, BRANCH_TARGET)
BRANCH_INSN(bltu, RS1 < RS2, BRANCH_TARGET)
BRANCH_INSN(bge, (int64_t)RS1 >= (int64_t)RS2, BRANCH_TARGET)
BRANCH_INSN(bgeu, RS1 >= RS2, BRANCH_TARGET)
#undef BRANCH_TARGET

static bool cache_block(CPURISCVState* env, int rs1, uint64_t enable) {
    const RISCVCPUConfig* cfg = riscv_cpu_cfg(env);
    if (!(enable == MENVCFG_CBZE ? cfg->ext_zicboz : cfg->ext_zicbom)) {
        return false;
    }
    uint64_t va = riscv_data_address(env, get_gpr(env, rs1)) & ~UINT64_C(63);
#ifndef CONFIG_USER_ONLY
    if ((env->priv < PRV_M && !(env->menvcfg & enable)) ||
        (env->priv < PRV_S && !(env->senvcfg & enable))) {
        riscv_raise_exception(env, RISCV_EXCP_ILLEGAL_INST, 0);
    }
#endif
    if (enable == MENVCFG_CBZE) {
        uint64_t zero[64 / sizeof(uint64_t)] = {0};
        interp_store_words(env_cpu(env), va, zero, sizeof(zero));
        return true;
    }
    /* Coherent RAM needs no writeback. A CMO must nevertheless fault when
     * neither a load nor a store is permitted on the cache block. */
#ifdef CONFIG_USER_ONLY
    if (!riscv_linux_cbo_access(env, va)) {
        env->badaddr = riscv_user_address(env, va);
        riscv_raise_exception(env, RISCV_EXCP_STORE_AMO_ACCESS_FAULT, 0);
    }
#else
    hwaddr pa;
    if (!riscv_probe_read_pa(env_cpu(env), va, 64, &pa, true)) {
        interp_memory_page(env_cpu(env), va, 64, MMU_DATA_STORE);
    }
#endif
    return true;
}

bool trans_cbo_clean(DisasContext* env, arg_cbo_clean* a) {
    return cache_block(env, a->rs1, MENVCFG_CBCFE);
}
bool trans_cbo_flush(DisasContext* env, arg_cbo_flush* a) {
    return cache_block(env, a->rs1, MENVCFG_CBCFE);
}
bool trans_cbo_inval(DisasContext* env, arg_cbo_inval* a) {
    return cache_block(env, a->rs1, MENVCFG_CBIE);
}
bool trans_cbo_zero(DisasContext* env, arg_cbo_zero* a) {
    return cache_block(env, a->rs1, MENVCFG_CBZE);
}

/* CSRRW with rd=x0 suppresses the CSR read. CSRRS/CSRRC suppress
 * writes only for a zero source encoding, even if another GPR holds zero. */
static bool csr_write(DisasContext* env, arg_csrrw* a, uint64_t value) {
    if (!a->rd) {
        helper_csrw(env, a->csr, value);
    } else {
        uint64_t mask = get_xl(env) == MXL_RV32 ? UINT32_MAX : UINT64_MAX;
        WRITE_RD(helper_csrrw(env, a->csr, value, mask));
    }
    return true;
}

static bool csr_modify(DisasContext* env, arg_csrrw* a, bool immediate, bool set) {
    if (!a->rs1) {
        WRITE_RD(helper_csrr(env, a->csr));
    } else {
        uint64_t mask = immediate ? a->rs1 : RS1;
        WRITE_RD(helper_csrrw(env, a->csr, set ? UINT64_MAX : 0, mask));
    }
    return true;
}

bool trans_csrrw(DisasContext* env, arg_csrrw* a) {
    return csr_write(env, a, RS1);
}

bool trans_csrrwi(DisasContext* env, arg_csrrwi* a) {
    return csr_write(env, a, a->rs1);
}

bool trans_csrrs(DisasContext* env, arg_csrrs* a) {
    return csr_modify(env, a, false, true);
}

bool trans_csrrsi(DisasContext* env, arg_csrrsi* a) {
    return csr_modify(env, a, true, true);
}

bool trans_csrrc(DisasContext* env, arg_csrrc* a) {
    return csr_modify(env, a, false, false);
}

bool trans_csrrci(DisasContext* env, arg_csrrci* a) {
    return csr_modify(env, a, true, false);
}

/* Vector Floating-Point Classify Instruction */
target_ulong fclass_h(uint64_t frs1) {
    float16 f = frs1;
    bool sign = float16_is_neg(f);

    if (float16_is_infinity(f)) {
        return sign ? 1 << 0 : 1 << 7;
    } else if (float16_is_zero(f)) {
        return sign ? 1 << 3 : 1 << 4;
    } else if (float16_is_zero_or_denormal(f)) {
        return sign ? 1 << 2 : 1 << 5;
    } else if (float16_is_any_nan(f)) {
        float_status s = {}; /* for snan_bit_is_one */
        return float16_is_quiet_nan(f, &s) ? 1 << 9 : 1 << 8;
    } else {
        return sign ? 1 << 1 : 1 << 6;
    }
}

target_ulong fclass_s(uint64_t frs1) {
    float32 f = frs1;
    bool sign = float32_is_neg(f);

    if (float32_is_infinity(f)) {
        return sign ? 1 << 0 : 1 << 7;
    } else if (float32_is_zero(f)) {
        return sign ? 1 << 3 : 1 << 4;
    } else if (float32_is_zero_or_denormal(f)) {
        return sign ? 1 << 2 : 1 << 5;
    } else if (float32_is_any_nan(f)) {
        float_status s = {}; /* for snan_bit_is_one */
        return float32_is_quiet_nan(f, &s) ? 1 << 9 : 1 << 8;
    } else {
        return sign ? 1 << 1 : 1 << 6;
    }
}

target_ulong fclass_d(uint64_t frs1) {
    float64 f = frs1;
    bool sign = float64_is_neg(f);

    if (float64_is_infinity(f)) {
        return sign ? 1 << 0 : 1 << 7;
    } else if (float64_is_zero(f)) {
        return sign ? 1 << 3 : 1 << 4;
    } else if (float64_is_zero_or_denormal(f)) {
        return sign ? 1 << 2 : 1 << 5;
    } else if (float64_is_any_nan(f)) {
        float_status s = {}; /* for snan_bit_is_one */
        return float64_is_quiet_nan(f, &s) ? 1 << 9 : 1 << 8;
    } else {
        return sign ? 1 << 1 : 1 << 6;
    }
}

bool trans_fcvt_d_l(DisasContext* env, arg_fcvt_d_l* a) {
    REQUIRE_FP(env, riscv_has_fp_d(env));
    target_long src = RS1;
    gen_set_rm(env, a->rm);
    uint64_t dest = helper_fcvt_d_l(env, src);
    set_fpr(env, a->rd, dest);
    return true;
}
bool trans_fcvt_d_lu(DisasContext* env, arg_fcvt_d_lu* a) {
    REQUIRE_FP(env, riscv_has_fp_d(env));
    target_long src = RS1;
    gen_set_rm(env, a->rm);
    int64_t dest = helper_fcvt_d_lu(env, src);
    set_fpr(env, a->rd, dest);
    return true;
}
bool trans_fcvt_d_s(DisasContext* env, arg_fcvt_d_s* a) {
    REQUIRE_FP(env, riscv_has_fp_d(env));
    target_long src = get_fpr(env, a->rs1);
    gen_set_rm(env, a->rm);
    int64_t dest = helper_fcvt_d_s(env, src);
    set_fpr(env, a->rd, dest);
    return true;
}
bool trans_fcvt_d_w(DisasContext* env, arg_fcvt_d_w* a) {
    REQUIRE_FP(env, riscv_has_fp_d(env));
    target_long src = RS1;
    gen_set_rm(env, a->rm);
    int64_t dest = helper_fcvt_d_w(env, (int32_t)src);
    set_fpr(env, a->rd, dest);
    return true;
}
bool trans_fcvt_d_wu(DisasContext* env, arg_fcvt_d_wu* a) {
    REQUIRE_FP(env, riscv_has_fp_d(env));
    target_long src = RS1;
    gen_set_rm(env, a->rm);
    int64_t dest = helper_fcvt_d_wu(env, (uint32_t)src);
    set_fpr(env, a->rd, dest);
    return true;
}
bool trans_fcvt_l_d(DisasContext* env, arg_fcvt_l_d* a) {
    REQUIRE_FP(env, riscv_has_fp_d(env));
    int64_t src = get_fpr(env, a->rs1);
    gen_set_rm(env, a->rm);
    int64_t dest = helper_fcvt_l_d(env, src);
    WRITE_RD(dest);
    return true;
}
bool trans_fcvt_l_s(DisasContext* env, arg_fcvt_l_s* a) {
    REQUIRE_FP(env, riscv_has_fp_s(env));
    int64_t src = get_fpr(env, a->rs1);
    gen_set_rm(env, a->rm);
    int64_t dest = helper_fcvt_l_s(env, src);
    WRITE_RD(dest);
    return true;
}
bool trans_fcvt_lu_d(DisasContext* env, arg_fcvt_lu_d* a) {
    REQUIRE_FP(env, riscv_has_fp_d(env));
    int64_t src = get_fpr(env, a->rs1);
    gen_set_rm(env, a->rm);
    int64_t dest = helper_fcvt_lu_d(env, src);
    WRITE_RD(dest);
    return true;
}
bool trans_fcvt_lu_s(DisasContext* env, arg_fcvt_lu_s* a) {
    REQUIRE_FP(env, riscv_has_fp_s(env));
    int64_t src = get_fpr(env, a->rs1);
    gen_set_rm(env, a->rm);
    int64_t dest = helper_fcvt_lu_s(env, src);
    WRITE_RD(dest);
    return true;
}
bool trans_fcvt_s_d(DisasContext* env, arg_fcvt_s_d* a) {
    REQUIRE_FP(env, riscv_has_fp_d(env));
    int64_t dest;
    uint64_t src = get_fpr(env, a->rs1);
    gen_set_rm(env, a->rm);
    dest = helper_fcvt_s_d(env, src);
    set_fpr(env, a->rd, dest);
    return true;
}
bool trans_fcvt_s_l(DisasContext* env, arg_fcvt_s_l* a) {
    REQUIRE_FP(env, riscv_has_fp_s(env));
    int64_t dest;
    target_long src = RS1;
    gen_set_rm(env, a->rm);
    dest = helper_fcvt_s_l(env, src);
    set_fpr(env, a->rd, dest);
    return true;
}
bool trans_fcvt_s_lu(DisasContext* env, arg_fcvt_s_lu* a) {
    REQUIRE_FP(env, riscv_has_fp_s(env));
    int64_t dest;
    target_long src = RS1;
    gen_set_rm(env, a->rm);
    dest = helper_fcvt_s_lu(env, src);
    set_fpr(env, a->rd, dest);
    return true;
}
bool trans_fcvt_s_w(DisasContext* env, arg_fcvt_s_w* a) {
    REQUIRE_FP(env, riscv_has_fp_s(env));
    int64_t dest;
    target_long src = RS1;
    gen_set_rm(env, a->rm);
    dest = helper_fcvt_s_w(env, src);
    set_fpr(env, a->rd, dest);
    return true;
}
bool trans_fcvt_s_wu(DisasContext* env, arg_fcvt_s_wu* a) {
    REQUIRE_FP(env, riscv_has_fp_s(env));
    int64_t dest;
    target_long src = RS1;
    gen_set_rm(env, a->rm);
    dest = helper_fcvt_s_wu(env, src);
    set_fpr(env, a->rd, dest);
    return true;
}
bool trans_fcvt_w_d(DisasContext* env, arg_fcvt_w_d* a) {
    REQUIRE_FP(env, riscv_has_fp_d(env));
    int64_t src = get_fpr(env, a->rs1);
    gen_set_rm(env, a->rm);
    int64_t dest = helper_fcvt_w_d(env, src);
    WRITE_RD(dest);
    return true;
}
bool trans_fcvt_wu_d(DisasContext* env, arg_fcvt_wu_d* a) {
    REQUIRE_FP(env, riscv_has_fp_d(env));
    int64_t src = get_fpr(env, a->rs1);
    gen_set_rm(env, a->rm);
    int64_t dest = helper_fcvt_wu_d(env, src);
    WRITE_RD(dest);
    return true;
}
bool trans_fcvt_w_s(DisasContext* env, arg_fcvt_w_s* a) {
    REQUIRE_FP(env, riscv_has_fp_s(env));
    int64_t src = get_fpr(env, a->rs1);
    gen_set_rm(env, a->rm);
    int64_t dest = helper_fcvt_w_s(env, src);
    WRITE_RD(dest);
    return true;
}
bool trans_fadd_d(DisasContext* env, arg_fadd_d* a) {
    REQUIRE_FP(env, riscv_has_fp_d(env));
    int64_t src1 = get_fpr(env, a->rs1);
    int64_t src2 = get_fpr(env, a->rs2);
    gen_set_rm(env, a->rm);
    int64_t dest = helper_fadd_d(env, src1, src2);
    set_fpr(env, a->rd, dest);
    return true;
}
bool trans_fadd_s(DisasContext* env, arg_fadd_s* a) {
    REQUIRE_FP(env, riscv_has_fp_s(env));
    int64_t src1 = get_fpr(env, a->rs1);
    int64_t src2 = get_fpr(env, a->rs2);
    gen_set_rm(env, a->rm);
    int64_t dest = helper_fadd_s(env, src1, src2);
    set_fpr(env, a->rd, dest);
    return true;
}
bool trans_fsub_d(DisasContext* env, arg_fsub_d* a) {
    REQUIRE_FP(env, riscv_has_fp_d(env));
    int64_t src1 = get_fpr(env, a->rs1);
    int64_t src2 = get_fpr(env, a->rs2);
    gen_set_rm(env, a->rm);
    int64_t dest = helper_fsub_d(env, src1, src2);
    set_fpr(env, a->rd, dest);
    return true;
}
bool trans_fsub_s(DisasContext* env, arg_fsub_s* a) {
    REQUIRE_FP(env, riscv_has_fp_s(env));
    int64_t src1 = get_fpr(env, a->rs1);
    int64_t src2 = get_fpr(env, a->rs2);
    gen_set_rm(env, a->rm);
    int64_t dest = helper_fsub_s(env, src1, src2);
    set_fpr(env, a->rd, dest);
    return true;
}
bool trans_fmul_d(DisasContext* env, arg_fmul_d* a) {
    REQUIRE_FP(env, riscv_has_fp_d(env));
    int64_t src1 = get_fpr(env, a->rs1);
    int64_t src2 = get_fpr(env, a->rs2);
    gen_set_rm(env, a->rm);
    int64_t dest = helper_fmul_d(env, src1, src2);
    set_fpr(env, a->rd, dest);
    return true;
}
bool trans_fmul_s(DisasContext* env, arg_fmul_s* a) {
    REQUIRE_FP(env, riscv_has_fp_s(env));
    int64_t src1 = get_fpr(env, a->rs1);
    int64_t src2 = get_fpr(env, a->rs2);
    gen_set_rm(env, a->rm);
    int64_t dest = helper_fmul_s(env, src1, src2);
    set_fpr(env, a->rd, dest);
    return true;
}
bool trans_fdiv_d(DisasContext* env, arg_fdiv_d* a) {
    REQUIRE_FP(env, riscv_has_fp_d(env));
    int64_t src1 = get_fpr(env, a->rs1);
    int64_t src2 = get_fpr(env, a->rs2);
    gen_set_rm(env, a->rm);
    int64_t dest = helper_fdiv_d(env, src1, src2);
    set_fpr(env, a->rd, dest);
    return true;
}
bool trans_fdiv_s(DisasContext* env, arg_fdiv_s* a) {
    REQUIRE_FP(env, riscv_has_fp_s(env));
    int64_t src1 = get_fpr(env, a->rs1);
    int64_t src2 = get_fpr(env, a->rs2);
    gen_set_rm(env, a->rm);
    int64_t dest = helper_fdiv_s(env, src1, src2);
    set_fpr(env, a->rd, dest);
    return true;
}
bool trans_fence(DisasContext* env, arg_fence* a) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return true;
}
bool trans_fence_i(DisasContext* env, arg_fence_i* a) {
    return true;
}
bool trans_fmv_d_x(DisasContext* env, arg_fmv_d_x* a) {
    REQUIRE_FP(env, riscv_has_ext(env, RVD));
    set_fpr(env, a->rd, RS1);
    return true;
}
ILLEGAL_INSN(fmvh_x_d)
ILLEGAL_INSN(fmvp_d_x)
bool trans_fmv_w_x(DisasContext* env, arg_fmv_w_x* a) {
    REQUIRE_FP(env, riscv_has_ext(env, RVF));
    int64_t dest;
    target_long src = RS1;
    dest = src;

    dest = nanbox_s(env, dest);
    set_fpr(env, a->rd, dest);
    // mark_fs_dirty(env);
    return true;
}
bool trans_fmv_x_d(DisasContext* env, arg_fmv_x_d* a) {
    REQUIRE_FP(env, riscv_has_ext(env, RVD));
    WRITE_RD(get_fpr(env, a->rs1));
    return true;
}
bool trans_flw(DisasContext* env, arg_flw* a) {
    REQUIRE_FP(env, riscv_has_ext(env, RVF));
    target_ulong addr = get_address(env, a->rs1, a->imm);
    target_ulong dest = riscv_ld(env, addr, 4);
    dest = nanbox_s(env, dest);
    set_fpr(env, a->rd, dest);
    return true;
}
bool trans_fld(DisasContext* env, arg_fld* a) {
    REQUIRE_FP(env, riscv_has_ext(env, RVD));
    target_ulong addr = get_address(env, a->rs1, a->imm);
    target_ulong dest = riscv_ld(env, addr, 8);
    set_fpr(env, a->rd, dest);
    return true;
}

bool trans_fsw(DisasContext* env, arg_fsw* a) {
    REQUIRE_FP(env, riscv_has_ext(env, RVF));
    target_ulong addr = get_address(env, a->rs1, a->imm);
    target_ulong data = get_fpr(env, a->rs2);
    riscv_st(env, addr, 4, data);
    return true;
}
bool trans_fsd(DisasContext* env, arg_fsd* a) {
    REQUIRE_FP(env, riscv_has_ext(env, RVD));
    target_ulong addr = get_address(env, a->rs1, a->imm);
    target_ulong data = get_fpr(env, a->rs2);
    riscv_st(env, addr, 8, data);
    return true;
}
#ifdef CONFIG_USER_ONLY
ILLEGAL_INSN(hfence_gvma)
ILLEGAL_INSN(hfence_vvma)
ILLEGAL_INSN(hinval_gvma)
ILLEGAL_INSN(hinval_vvma)
ILLEGAL_INSN(hlv_b)
ILLEGAL_INSN(hlv_bu)
ILLEGAL_INSN(hlv_d)
ILLEGAL_INSN(hlv_h)
ILLEGAL_INSN(hlv_hu)
ILLEGAL_INSN(hlv_w)
ILLEGAL_INSN(hlv_wu)
ILLEGAL_INSN(hlvx_hu)
ILLEGAL_INSN(hlvx_wu)
ILLEGAL_INSN(hsv_b)
ILLEGAL_INSN(hsv_d)
ILLEGAL_INSN(hsv_h)
ILLEGAL_INSN(hsv_w)
#else
#define HYP_LOAD(name, size, sign, exec)                               \
    bool trans_##name(DisasContext* env, arg_##name* a) {              \
        if (!riscv_has_ext(env, RVH)) {                                \
            return false;                                              \
        }                                                              \
        uint64_t v = riscv_hyp_access(env, RS1, size, false, exec, 0); \
        WRITE_RD(sign ? sextract64(v, 0, 8 * size) : v);               \
        return true;                                                   \
    }
#define HYP_STORE(name, size)                               \
    bool trans_##name(DisasContext* env, arg_##name* a) {   \
        if (!riscv_has_ext(env, RVH)) {                     \
            return false;                                   \
        }                                                   \
        riscv_hyp_access(env, RS1, size, true, false, RS2); \
        return true;                                        \
    }
HYP_LOAD(hlv_b, 1, true, false)
HYP_LOAD(hlv_bu, 1, false, false)
HYP_LOAD(hlv_h, 2, true, false)
HYP_LOAD(hlv_hu, 2, false, false)
HYP_LOAD(hlv_w, 4, true, false)
HYP_LOAD(hlv_wu, 4, false, false)
HYP_LOAD(hlv_d, 8, false, false)
HYP_LOAD(hlvx_hu, 2, false, true)
HYP_LOAD(hlvx_wu, 4, false, true)
HYP_STORE(hsv_b, 1)
HYP_STORE(hsv_h, 2)
HYP_STORE(hsv_w, 4)
HYP_STORE(hsv_d, 8)
#undef HYP_LOAD
#undef HYP_STORE

bool trans_hfence_gvma(DisasContext* env, arg_hfence_gvma* a) {
    if (!riscv_has_ext(env, RVH)) {
        return false;
    }
    helper_hyp_gvma_tlb_flush(env);
    return true;
}

bool trans_hfence_vvma(DisasContext* env, arg_hfence_vvma* a) {
    if (!riscv_has_ext(env, RVH)) {
        return false;
    }
    helper_hyp_tlb_flush(env);
    return true;
}
bool trans_hinval_gvma(DisasContext* env, arg_hinval_gvma* a) {
    return riscv_cpu_cfg(env)->ext_svinval && trans_hfence_gvma(env, a);
}

bool trans_hinval_vvma(DisasContext* env, arg_hinval_vvma* a) {
    return riscv_cpu_cfg(env)->ext_svinval && trans_hfence_vvma(env, a);
}
#endif
bool trans_jal(InterpInsnContext* ctx, arg_jal* a) {
    DisasContext* env = ctx->env;
    target_ulong target_pc = env->pc + a->imm;
    WRITE_RD(ctx->next_pc);
    return interp_branch(ctx, true, riscv_pc_address(env, target_pc));
}
bool trans_jalr(InterpInsnContext* ctx, arg_jalr* a) {
    DisasContext* env = ctx->env;
    target_ulong target_pc = get_address(env, a->rs1, a->imm) & ~UINT64_C(1);
    if (a->rs1 != 1 && a->rs1 != 5 && a->rs1 != 7 && cpu_get_fcfien(env)) {
        env->elp = true;
    }
    WRITE_RD(ctx->next_pc);
    return interp_branch(ctx, true, riscv_pc_address(env, target_pc));
}

#define LOAD(size) riscv_ld(env, get_address(env, a->rs1, a->imm), size)
GPR_INSN(lb, (int8_t)LOAD(1))
GPR_INSN(lh, (int16_t)LOAD(2))
GPR_INSN(lw, sext32(LOAD(4)))
GPR_INSN(ld, LOAD(8))
GPR_INSN(lbu, LOAD(1))
GPR_INSN(lhu, LOAD(2))
GPR_INSN(lwu, LOAD(4))
#undef LOAD

/* Without Zicfilp this encoding retains its AUIPC semantics. */
static void landing_pad_fault(CPURISCVState* env) {
    env->sw_check_code = RISCV_EXCP_SW_CHECK_FCFI_TVAL;
    riscv_raise_exception(env, RISCV_EXCP_SW_CHECK, 0);
}

bool trans_lpad(DisasContext* env, arg_lpad* a) {
    if (env->elp) {
        if ((env->pc & 3) || (a->label && a->label != ((get_gpr(env, 7) >> 12) & 0xfffff))) {
            landing_pad_fault(env);
        }
        env->elp = false;
    }
    return true; /* AUIPC x0,imm is a hint when no landing pad is expected. */
}

GPR_INSN(lui, a->imm)
GPR_INSN(mul, RS1* RS2)
GPR_INSN(mulw, sext32(RS1* RS2))

bool trans_div(DisasContext* env, arg_div* a) {
    target_long src1 = RS1;
    target_long src2 = RS2;
    target_long dest;
    if (src2 == 0) {
        dest = -1;
    } else if (get_xl(env) == MXL_RV32 && src1 == INT32_MIN && (int32_t)src2 == -1) {
        dest = src1;
    } else if (get_xl(env) == MXL_RV64 && src1 == INT64_MIN && (int64_t)src2 == -1) {
        dest = src1;
    } else {
        dest = (target_long)src1 / (target_long)src2;
    }
    WRITE_RD(dest);
    return true;
}
bool trans_rem(DisasContext* env, arg_rem* a) {
    target_long src1 = RS1;
    target_long src2 = RS2;
    target_long dest = src2 == 0 ? src1 : src2 == -1 ? 0
                                                     : src1 % src2;
    WRITE_RD(dest);
    return true;
}
bool trans_divu(DisasContext* env, arg_divu* a) {
    target_long src1 = RS1;
    target_long src2 = RS2;
    target_ulong dest = src2 ? (target_ulong)src1 / (target_ulong)src2 : UINT64_MAX;
    WRITE_RD(dest);
    return true;
}
bool trans_remu(DisasContext* env, arg_remu* a) {
    target_long src1 = RS1;
    target_long src2 = RS2;
    target_ulong dest = src2 ? (target_ulong)src1 % (target_ulong)src2 : (target_ulong)src1;
    WRITE_RD(dest);
    return true;
}
GPR_INSN(mulh, get_xl(env) == MXL_RV32 ? ((int64_t)(int32_t)RS1 * (int32_t)RS2) >> 32 : insn_mulh(RS1, RS2))
GPR_INSN(mulhu, get_xl(env) == MXL_RV32 ? ((uint64_t)(uint32_t)RS1 * (uint32_t)RS2) >> 32 : insn_mulhu(RS1, RS2))

bool trans_divw(DisasContext* env, arg_divw* a) {
    target_long src1 = RS1;
    target_long src2 = RS2;
    /* Widen before division so INT32_MIN / -1 is representable. */
    target_long dest = (int32_t)src2 ? (int64_t)(int32_t)src1 / (int32_t)src2 : -1;
    WRITE_RD(sext32(dest));
    return true;
}
bool trans_divuw(DisasContext* env, arg_divuw* a) {
    target_long src1 = RS1;
    target_long src2 = RS2;
    target_ulong dest = (uint32_t)src2 ? (uint32_t)src1 / (uint32_t)src2 : UINT32_MAX;
    WRITE_RD(sext32(dest));
    return true;
}
bool trans_remw(DisasContext* env, arg_remw* a) {
    target_long src1 = RS1;
    target_long src2 = RS2;
    target_long dest = (int32_t)src2 ? (int64_t)(int32_t)src1 % (int32_t)src2 : (int32_t)src1;
    WRITE_RD(sext32(dest));
    return true;
}
bool trans_remuw(DisasContext* env, arg_remuw* a) {
    target_long src1 = RS1;
    target_long src2 = RS2;
    target_ulong dest = (uint32_t)src2 ? (uint32_t)src1 % (uint32_t)src2 : (uint32_t)src1;
    WRITE_RD(sext32(dest));
    return true;
}

#define STORE(name, size)                                 \
    bool trans_##name(DisasContext* env, arg_##name* a) { \
        uint64_t addr = get_address(env, a->rs1, a->imm); \
        riscv_st(env, addr, size, RS2);                   \
        return true;                                      \
    }

STORE(sb, 1)
STORE(sh, 2)
STORE(sw, 4)
STORE(sd, 8)
#undef STORE

ILLEGAL_INSN(sha512sig0h)
ILLEGAL_INSN(sha512sig0l)
ILLEGAL_INSN(sha512sig1h)
ILLEGAL_INSN(sha512sig1l)
ILLEGAL_INSN(sha512sum0r)
ILLEGAL_INSN(sha512sum1r)
bool trans_sll(DisasContext* env, arg_sll* a) {
    target_ulong src1 = RS1;
    target_ulong src2 = RS2;
    if (get_xl(env) == MXL_RV32) {
        src1 = (uint32_t)src1;
        src2 &= 0x1f;
    } else {
        src2 &= 0x3f;
    }
    WRITE_RD(src1 << src2);
    return true;
}
bool trans_slli(DisasContext* env, arg_slli* a) {
    target_ulong src1 = RS1;
    WRITE_RD(src1 << a->shamt);
    return true;
}
bool trans_sra(DisasContext* env, arg_sra* a) {
    target_long src1 = RS1;
    target_ulong src2 = RS2;
    if (get_xl(env) == MXL_RV32) {
        src1 = (int32_t)src1;
        src2 &= 0x1f;
    } else {
        src2 &= 0x3f;
    }
    target_long dest = (target_long)src1 >> src2;
    WRITE_RD(dest);
    return true;
}
bool trans_srai(DisasContext* env, arg_srai* a) {
    target_long src1 = RS1;
    if (get_xl(env) == MXL_RV32) {
        src1 = (int32_t)src1;
    }
    target_long dest = src1 >> a->shamt;
    WRITE_RD(dest);
    return true;
}
bool trans_srl(DisasContext* env, arg_srl* a) {
    target_ulong src1 = RS1;
    target_ulong src2 = RS2;
    if (get_xl(env) == MXL_RV32) {
        src1 = (uint32_t)src1;
        src2 &= 0x1f;
    } else {
        src2 &= 0x3f;
    }
    target_long dest = src1 >> src2;
    WRITE_RD(dest);
    return true;
}
bool trans_srli(DisasContext* env, arg_srli* a) {
    target_ulong src1 = RS1;
    if (get_xl(env) == MXL_RV32) {
        src1 = (uint32_t)src1;
    }
    target_long dest = src1 >> a->shamt;
    WRITE_RD(dest);
    return true;
}

GPR_INSN(slt, (int64_t)RS1 < (int64_t)RS2)
GPR_INSN(slti, (int64_t)RS1 < a->imm)
GPR_INSN(sltu, RS1 < RS2)
GPR_INSN(sltiu, RS1 < (uint64_t)(int64_t)a->imm)

/* In the base profile these encodings execute as Zimop/Zcmop. */
ILLEGAL_INSN(unzip)
ILLEGAL_INSN(uret)
bool trans_pause(DisasContext* env, arg_pause* a) {
    return true;
}
bool trans_sret(InterpInsnContext* ctx, arg_sret* a) {
#ifndef CONFIG_USER_ONLY
    ctx->next_pc = helper_sret(ctx->env);
    return true;
#else
    return false;
#endif
}
bool trans_mret(InterpInsnContext* ctx, arg_mret* a) {
#ifndef CONFIG_USER_ONLY
    ctx->next_pc = helper_mret(ctx->env);
    return true;
#else
    return false;
#endif
}
bool trans_wfi(DisasContext* env, arg_wfi* a) {
#ifndef CONFIG_USER_ONLY
    helper_wfi(env);
    return true;
#else
    return false;
#endif
}
bool trans_ebreak(DisasContext* env, arg_ebreak* a) {
    env->badaddr = env->pc;
    helper_raise_exception(env, RISCV_EXCP_BREAKPOINT);
    return true;
}
bool trans_ecall(InterpInsnContext* ctx, arg_ecall* a) {
    DisasContext* env = ctx->env;
#if defined(CONFIG_USER_ONLY)
    env->load_res = UINT64_MAX;
    ctx->next_pc = linux_user_syscall(env_cpu(env), LINUX_SYSCALL_NATIVE, ctx->next_pc);
#else
    INTERP_COUNT(env_cpu(env), syscalls);
    riscv_raise_exception(env, RISCV_EXCP_U_ECALL, 0);
#endif
    return true;
}

bool trans_sfence_vma(DisasContext* env, arg_sfence_vma* a) {
#ifdef CONFIG_USER_ONLY
    return false;
#else
    helper_tlb_flush(env);
    return true;
#endif
}
bool trans_sinval_vma(DisasContext* env, arg_sinval_vma* a) {
    return riscv_cpu_cfg(env)->ext_svinval && trans_sfence_vma(env, a);
}

bool trans_sfence_w_inval(DisasContext* env, arg_sfence_w_inval* a) {
#ifdef CONFIG_USER_ONLY
    return false;
#else
    if (!riscv_cpu_cfg(env)->ext_svinval || !riscv_has_ext(env, RVS)) {
        return false;
    }
    if (env->priv == PRV_U && env->virt_enabled) {
        riscv_raise_exception(env, RISCV_EXCP_VIRT_INSTRUCTION_FAULT, 0);
    }
    /* Invalidations complete synchronously in the interpreter. */
    return env->priv != PRV_U;
#endif
}

bool trans_sfence_inval_ir(DisasContext* env, arg_sfence_inval_ir* a) {
    return trans_sfence_w_inval(env, a);
}

#define VECTOR(name, ...)                                 \
    bool trans_##name(DisasContext* env, arg_##name* a) { \
        rvv_execute(env, RVV_OP_##name, env->insn);       \
        INSN_COUNT(env, COUNTER_INST_VEC);                \
        return true;                                      \
    }
#include "vector-table.c.inc"
#undef VECTOR

ILLEGAL_INSN(zext_h_32)
ILLEGAL_INSN(zip)

ILLEGAL_INSN(c64_illegal)
bool trans_c_fld(DisasContext* env, arg_c_fld* a) {
    return riscv_cpu_cfg(env)->ext_zcd && trans_fld(env, a);
}
ILLEGAL_INSN(c_flw)
bool trans_c_fsd(DisasContext* env, arg_c_fsd* a) {
    return riscv_cpu_cfg(env)->ext_zcd && trans_fsd(env, a);
}
ILLEGAL_INSN(c_fsw)
ILLEGAL_INSN(illegal)

UNSUPPORTED(zclsd_ld)
UNSUPPORTED(zclsd_sd)
UNSUPPORTED(zclsd_ldsp)
UNSUPPORTED(zilsd_ld)
UNSUPPORTED(zilsd_sd)
UNSUPPORTED(sctrclr)
UNSUPPORTED(dret)
UNSUPPORTED(mnret)
#undef UNSUPPORTED
#undef ILLEGAL_INSN

static bool decode_word(void* opaque, uint32_t word, DecodedInsn* slot) {
    return riscv_insn_length(word) == 2 ? decode_insn16(opaque, word, slot) : decode_insn32(opaque, word, slot);
}

static _Noreturn void illegal_word(CPUState* cpu, uint32_t insn) {
    riscv_raise_exception(cpu_env(cpu), RISCV_EXCP_ILLEGAL_INST, 0);
}

static inline InterpInsnContext prepare_word(CPUState* cpu, uint32_t bits, uint64_t next_pc) {
    CPURISCVState* env = cpu_env(cpu);
    if (env->elp && (bits & 0xfff) != 0x017) {
        landing_pad_fault(env);
    }
    return (InterpInsnContext){.env = env, .next_pc = riscv_pc_address(env, next_pc)};
}

#include "accel/interp/word-step.c.inc"
