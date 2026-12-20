/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef AEMU_RISCV_VECTOR_DISPATCH_H
#define AEMU_RISCV_VECTOR_DISPATCH_H

#include "exec/memop.h"
#include "vector_helper.h"
#include "operands.h"

typedef struct {
    int sew, lmul;
    bool vill, altfmt, vstart_eq_zero, mstatus_fs, mstatus_vs;
    const RISCVCPUConfig* cfg_ptr;
} RVVConfig;

typedef struct {
    unsigned rd, rs1, rs2, vm, nf;
} RVVOperands;

bool rvv_check(RVVOpcode op, const RVVConfig* s, const RVVOperands* a);
unsigned rvv_vlmax(const RISCVCPUConfig* cfg, uint64_t type);
void rvv_set_vl(CPURISCVState* env, RVVOpcode op, uint32_t insn, const RVVOperands* a);
void rvv_move_element(CPURISCVState* env, RVVOpcode op, const RVVConfig* s,
                      const RVVOperands* a);
void rvv_memory(CPURISCVState* env, uint32_t insn, const RVVConfig* s,
                const RVVOperands* a);
void rvv_ghash(CPURISCVState* env, RVVOpcode op, void* vd,
               const void* vs1, const void* vs2);
void rvv_aes(CPURISCVState* env, RVVOpcode op, void* vd,
             const void* vs2, unsigned imm, bool broadcast);
void rvv_sm4(CPURISCVState* env, RVVOpcode op, void* vd,
             const void* vs2, unsigned imm);
void rvv_sha2(CPURISCVState* env, RVVOpcode op, void* vd,
              const void* vs1, const void* vs2, bool wide);
void rvv_sm3(CPURISCVState* env, RVVOpcode op, void* vd,
             const void* vs1, const void* vs2, unsigned imm);

static inline uint64_t rvv_fp_scalar(CPURISCVState* env, unsigned reg, unsigned sew) {
    uint64_t value = get_fpr(env, reg);
    if (sew == MO_16) {
        return FIELD_EX64(env->vtype, VTYPE, ALTFMT) ? check_nanbox_bf16(env, value) : check_nanbox_h(env, value);
    }
    if (sew == MO_32) {
        return check_nanbox_s(env, value);
    }
    return value;
}

#endif
