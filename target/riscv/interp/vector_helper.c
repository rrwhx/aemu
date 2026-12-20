/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Vector configuration, scalar transfers and memory accesses. */
#include "qemu/osdep.h"
#include "data-access.h"
#include "vector-dispatch.h"
#include "vector_internals.h"

unsigned rvv_vlmax(const RISCVCPUConfig* cfg, uint64_t type) {
    int sew = extract64(type, 3, 3), lmul = sextract64(type, 0, 3);
    bool altfmt = FIELD_EX64(type, VTYPE, ALTFMT);
    /* ELEN=64. Fractional groups must support the selected SEW at that LMUL. */
    if ((type >> 9) || lmul == -4 || sew > 3 + MIN(lmul, 0) ||
        (altfmt && (!cfg->ext_zvfbfa || sew > MO_16))) {
        return 0;
    }
    return (cfg->vlenb * 8) >> (sew + 3 - lmul);
}

void rvv_set_vl(CPURISCVState* env, RVVOpcode op, uint32_t insn, const RVVOperands* a) {
    uint64_t type, avl;
    if (op == RVV_OP_vsetivli) {
        type = extract32(insn, 20, 10);
        avl = a->rs1;
    } else {
        type = op == RVV_OP_vsetvl ? get_gpr(env, a->rs2) : extract32(insn, 20, 11);
        avl = a->rs1 ? get_gpr(env, a->rs1) : a->rd ? UINT64_MAX
                                                    : env->vl;
    }
    const RISCVCPUConfig* cfg = riscv_cpu_cfg(env);
    unsigned vlmax = rvv_vlmax(cfg, type);
    unsigned vl = MIN(avl, vlmax);
    if (cfg->rvv_vl_half_avl && avl > vlmax && avl < 2 * vlmax) {
        vl = (avl + 1) / 2;
    }
    bool reused_vl = op != RVV_OP_vsetivli && !a->rd && !a->rs1;
    env->vill = !vlmax || (cfg->rvv_vsetvl_x0_vill && reused_vl && env->vl != vl);
    env->vtype = env->vill ? 0 : type;
    env->vl = env->vill ? 0 : vl;
    env->vstart = 0;
    set_gpr(env, a->rd, env->vl);
}

static uint64_t read_element(const uint8_t* reg, unsigned index, unsigned width) {
    switch (width) {
    case 1:
        return reg[H1(index)];
    case 2:
        return ((const uint16_t*)reg)[H2(index)];
    case 4:
        return ((const uint32_t*)reg)[H4(index)];
    case 8:
        return ((const uint64_t*)reg)[H8(index)];
    default:
        g_assert_not_reached();
    }
}

static void write_element(uint8_t* reg, unsigned index, unsigned width,
                          uint64_t value) {
    switch (width) {
    case 1:
        reg[H1(index)] = value;
        break;
    case 2:
        ((uint16_t*)reg)[H2(index)] = value;
        break;
    case 4:
        ((uint32_t*)reg)[H4(index)] = value;
        break;
    case 8:
        ((uint64_t*)reg)[H8(index)] = value;
        break;
    default:
        g_assert_not_reached();
    }
}

void rvv_move_element(CPURISCVState* env, RVVOpcode op, const RVVConfig* s,
                      const RVVOperands* a) {
    unsigned width = 1U << s->sew;
    unsigned vlenb = s->cfg_ptr->vlenb;
    uint64_t value;

    switch (op) {
    case RVV_OP_vmv_x_s:
        value = read_element(rvv_reg(env, a->rs2), 0, width);
        WRITE_RD(sextract64(value, 0, width * 8));
        break;
    case RVV_OP_vfmv_f_s:
        value = read_element(rvv_reg(env, a->rs2), 0, width);
        if (s->sew == MO_16) {
            value = nanbox_h(env, value);
        } else if (s->sew == MO_32) {
            value = nanbox_s(env, value);
        }
        set_fpr(env, a->rd, value);
        break;
    case RVV_OP_vmv_s_x:
    case RVV_OP_vfmv_s_f:
        if (env->vstart < env->vl) {
            value = op == RVV_OP_vmv_s_x ? get_gpr(env, a->rs1) : rvv_fp_scalar(env, a->rs1, s->sew);
            uint8_t* vd = rvv_reg(env, a->rd);
            write_element(vd, 0, width, value);
            bool vta = s->cfg_ptr->rvv_ta_all_1s && FIELD_EX64(env->vtype, VTYPE, VTA);
            vext_set_elems_1s(vd, vta, width, vlenb);
        }
        break;
    default: { /* vmv<n>r.v */
        unsigned bytes = (a->rs1 + 1) * vlenb;
        if (env->vstart < bytes / width) {
            size_t start = env->vstart * width;
            memmove(rvv_reg(env, a->rd) + start, rvv_reg(env, a->rs2) + start, bytes - start);
        }
        break;
    }
    }
    env->vstart = 0;
}

void rvv_memory(CPURISCVState* env, uint32_t insn, const RVVConfig* s,
                const RVVOperands* a) {
    CPUState* cpu = env_cpu(env);
    unsigned vlenb = s->cfg_ptr->vlenb;
    unsigned mode = extract32(insn, 26, 2), fmt = extract32(insn, 12, 3);
    unsigned eew = fmt ? fmt - 4 : 0, width = 1U << eew;
    uint64_t base = get_gpr(env, a->rs1);
    uint64_t stride = mode == 2 ? get_gpr(env, a->rs2) : 0;
    bool store = (insn & 0x7f) == 0x27;
    bool mask = !mode && a->rs2 == 11, whole = !mode && a->rs2 == 8;
    bool fof = !store && !mode && a->rs2 == 16;
    unsigned vl = mask ? (env->vl + 7) / 8 : env->vl;
    unsigned nf = a->nf;
    int emul = s->lmul + (int)eew - s->sew;

    if (whole) {
        vl = nf * vlenb / width;
        nf = 1;
    } else if (mask) {
        emul = 0;
    } else if (mode & 1) {
        width = 1U << s->sew;
        emul = s->lmul;
    }
    if (env->vstart >= vl) {
        env->vstart = 0;
        return;
    }
    uint8_t* vd = rvv_reg(env, a->rd); /* Store data or load destination. */
    const uint8_t* indices = mode & 1 ? rvv_reg(env, a->rs2) : NULL;
    uint8_t* v0 = !whole && !mask && !a->vm ? rvv_reg(env, 0) : NULL;
    unsigned group_bytes = vlenb << MAX(emul, 0);
    bool vma = !store && s->cfg_ptr->rvv_ma_all_1s && FIELD_EX64(env->vtype, VTYPE, VMA);
    for (; env->vstart < vl; env->vstart++) {
        unsigned i = env->vstart;
        uint64_t addr;
        if (v0 && !vext_elem_mask(v0, i)) {
            if (vma) {
                for (unsigned field = 0; field < nf; field++) {
                    write_element(vd + field * group_bytes, i, width, UINT64_MAX);
                }
            }
            continue;
        }
        if (indices) {
            addr = base + read_element(indices, i, 1U << eew);
        } else if (mode == 2) {
            addr = base + i * stride;
        } else {
            addr = base + (uint64_t)i * nf * width;
        }
        if (fof) {
            if (i && !interp_probe_ram_read(cpu, riscv_data_address(env, addr), nf * width)) {
                env->vl = vl = i;
                break;
            }
            if (i == 0 && nf > 1) {
                /* A fault in segment zero must leave VL unchanged. Match
                 * QEMU's preflight by committing only a complete segment. */
                uint64_t fields[8];
                for (unsigned field = 0; field < nf; field++) {
                    fields[field] = riscv_ld(env, addr + field * width, width);
                }
                for (unsigned field = 0; field < nf; field++) {
                    write_element(vd + field * group_bytes, i, width, fields[field]);
                }
                continue;
            }
        }
        for (unsigned field = 0; field < nf; field++, addr += width) {
            uint8_t* reg = vd + field * group_bytes;
            if (store) {
                riscv_st(env, addr, width, read_element(reg, i, width));
            } else {
                write_element(reg, i, width, riscv_ld(env, addr, width));
            }
        }
    }
    env->vstart = 0;
    if (!store && !whole && s->cfg_ptr->rvv_ta_all_1s &&
        (mask || FIELD_EX64(env->vtype, VTYPE, VTA))) {
        for (unsigned field = 0; field < nf; field++) {
            vext_set_elems_1s(vd + field * group_bytes, true, vl * width, group_bytes);
        }
    }
}
