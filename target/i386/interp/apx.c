/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "insns.h"
#include "qemu/crc32.h"

typedef struct APXInsn {
    unsigned opcode, prefix, dest, size;
    unsigned evex3, evex4;
    bool nd, nf;
} APXInsn;

static uint64_t apx_immediate(DisasContext* ctx, unsigned size) {
    size = MIN(size, 4);
    return sext(x86_fetch(ctx, size), size);
}

static void apx_write_reg(CPUArchState* a, unsigned reg, unsigned n, uint64_t value) {
    x86_set_gpr(a, reg, value & mask(n));
}

static void apx_write_result(DisasContext* ctx, const APXInsn* insn, Operand dst,
                             unsigned n, uint64_t value, uint64_t old_flags) {
    CPUArchState* a = cpu_env(ctx->cpu);

    if (insn->nf) {
        x86_set_flags(a, old_flags);
    }
    if (insn->nd) {
        apx_write_reg(a, insn->dest, n, value);
    } else {
        x86_write_operand_with_flags(ctx, dst, n, value, old_flags);
    }
}

static void apx_condition_flags(CPUArchState* a, const APXInsn* insn, unsigned n,
                                uint64_t x, uint64_t y, bool test) {
    unsigned cond = insn->evex4 & 15;
    /* The parity condition codes encode unconditional true and false. */
    if (cond == 10 || (cond != 11 && x86_condition(a, cond))) {
        x86_alu(a, test ? AND : CMP, n, x, y);
    } else {
        uint64_t flags = (insn->evex3 & 8 ? CF | PF : 0) |
                         (insn->evex3 & 16 ? ZF : 0) |
                         (insn->evex3 & 32 ? SF : 0) |
                         (insn->evex3 & 64 ? OF : 0);
        x86_set_cc(a, flags);
    }
}

static void apx_conditional_move(DisasContext* ctx, const APXInsn* insn, Operand rm) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned reg = reg_field(ctx, rm), n = insn->size;
    bool selected = x86_condition(a, insn->opcode);

    if (insn->prefix == X86_PREFIX_F2) {
        if (insn->nf || insn->dest) {
            x86_undefined_instruction(ctx->cpu);
        }
        if (insn->nd && !rm.mem) {
            apx_write_reg(a, rm.reg, 1, selected);
        } else {
            x86_write_operand(ctx, rm, 1, selected);
        }
    } else if (insn->nd) {
        uint64_t other = (selected || !insn->nf) ? x86_read_operand(ctx, rm, n) : 0;
        apx_write_reg(a, insn->dest, n, selected ? other : reg_read(ctx, reg, n));
    } else if (insn->nf) {
        if (rm.mem) {
            if (selected) {
                x86_write_operand(ctx, rm, n, reg_read(ctx, reg, n));
            }
        } else {
            apx_write_reg(a, rm.reg, n, selected ? reg_read(ctx, reg, n) : 0);
        }
    } else {
        apx_write_reg(a, reg, n, selected ? x86_read_operand(ctx, rm, n) : 0);
    }
}

static void apx_stack_pair(DisasContext* ctx, const APXInsn* insn, Operand rm, bool pop) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    unsigned first = insn->dest, second = rm.reg;
    uint64_t sp = x86_gpr(a, R_SP);

    if (!insn->nd || insn->nf || insn->prefix || rm.mem ||
        first == R_SP || second == R_SP || (pop && first == second)) {
        x86_undefined_instruction(cpu);
    }
    if (sp & 15) {
        x86_fault(cpu, 13, 0);
    }
    uint64_t address = pop ? sp : sp - 16;
    if (x86_canonicalize(a, address) != address) {
        x86_fault(cpu, 12, 0);
    }
    if (pop) {
        uint64_t values[2];
        interp_load_words(cpu, address, values, sizeof(values));
        x86_set_gpr(a, first, values[0]);
        x86_set_gpr(a, second, values[1]);
        x86_set_gpr(a, R_SP, sp + 16);
    } else {
        uint64_t values[] = {x86_gpr(a, second), x86_gpr(a, first)};
        interp_store_words(cpu, address, values, sizeof(values));
        x86_set_gpr(a, R_SP, address);
    }
}

static void apx_map4(DisasContext* ctx, const APXInsn* insn) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    unsigned op = insn->opcode, n = insn->size, pp = insn->prefix;
    uint64_t old_flags = x86_flags(a), x, y, result;
    Operand rm = x86_decode_modrm(ctx);
    unsigned reg = reg_field(ctx, rm);
    bool group1 = op == 0x80 || op == 0x81 || op == 0x83;
    bool group3 = op == 0xf6 || op == 0xf7;
    bool compare = (op >= 0x38 && op <= 0x3b) || op == 0x84 || op == 0x85 ||
                   (group1 && rm.group == CMP) || (group3 && rm.group < 2);
    bool byte = !(op & 1) && ((op < 0x40 && (op & 7) < 4) || op == 0x80 ||
                              op == 0x84 || op == 0xc0 || op == 0xd0 || op == 0xd2 ||
                              op == 0xf0 || op == 0xf6 || op == 0xfe);

    if ((rm.encoding >= 0xc0 && (ctx->rex & X86_REX_X4)) ||
        (byte && pp && op != 0x84) ||
        (pp > X86_PREFIX_66 && op != 0x66 && !(op >= 0x40 && op <= 0x4f && pp == X86_PREFIX_F2))) {
        x86_undefined_instruction(cpu);
    }
    if (byte) {
        n = 1;
    }
    if (compare) {
        if (insn->evex4 & 0xf0) {
            x86_undefined_instruction(cpu);
        }
        if (group1 || group3) {
            y = apx_immediate(ctx, op == 0x83 ? 1 : n);
            x = x86_read_operand(ctx, rm, n);
        } else {
            x = x86_read_operand(ctx, rm, n);
            y = reg_read(ctx, reg, n);
            if (op == 0x3a || op == 0x3b) {
                uint64_t tmp = x;
                x = y;
                y = tmp;
            }
        }
        apx_condition_flags(a, insn, n, x, y, group3 || op == 0x84 || op == 0x85);
        return;
    }
    if ((insn->evex4 & ~0x1c) || (!insn->nd && insn->dest)) {
        x86_undefined_instruction(cpu);
    }
    if (group1 || (op < 0x38 && (op & 7) < 4)) {
        unsigned aluop = group1 ? rm.group : op >> 3;
        bool reg_first = !group1 && (op & 2);
        if (insn->nf && (aluop == ADC || aluop == SBB)) {
            x86_undefined_instruction(cpu);
        }
        y = group1 ? apx_immediate(ctx, op == 0x83 ? 1 : n) : reg_read(ctx, reg, n);
        x = x86_read_operand(ctx, rm, n);
        result = x86_alu(a, aluop, n, reg_first ? y : x, reg_first ? x : y);
        Operand dst = reg_first ? (Operand){.reg = reg} : rm;
        apx_write_result(ctx, insn, dst, n, result, old_flags);
        return;
    }
    switch (op) {
    case 0x40 ... 0x4f:
        apx_conditional_move(ctx, insn, rm);
        return;
    case 0x60:
    case 0x61: /* MOVBE, including register operands. */
        if (insn->nd || insn->nf) {
            x86_undefined_instruction(cpu);
        }
        x = op == 0x60 ? x86_read_operand(ctx, rm, n) : reg_read(ctx, reg, n);
        result = n == 8 ? bswap64(x) : n == 4 ? bswap32(x)
                                              : bswap16(x);
        x86_write_operand(ctx, op == 0x60 ? (Operand){.reg = reg} : rm, n, result);
        return;
    case 0x66: { /* ADCX and ADOX with an optional new destination. */
        uint64_t carry = pp == X86_PREFIX_66 ? CF : OF;
        if (!x86_has(a, X86_FEAT_ADX) || insn->nf ||
            (pp != X86_PREFIX_66 && pp != X86_PREFIX_F3)) {
            x86_undefined_instruction(cpu);
        }
        n = ctx->rex & 8 ? 8 : 4;
        __uint128_t sum = (__uint128_t)reg_read(ctx, reg, n) +
                          x86_read_operand(ctx, rm, n) + !!(old_flags & carry);
        x86_set_flags(a, (old_flags & ~carry) | (sum >> (n * 8) ? carry : 0));
        apx_write_result(ctx, insn, (Operand){.reg = reg}, n, sum, old_flags);
        return;
    }
    case 0x69:
    case 0x6b: /* Immediate IMUL uses ND as zero-upper. */
        if (insn->dest) {
            x86_undefined_instruction(cpu);
        }
        y = apx_immediate(ctx, op == 0x6b ? 1 : n);
        result = x86_imul(a, x86_read_operand(ctx, rm, n), y, n);
        if (insn->nd) {
            apx_write_reg(a, reg, n, result);
        } else {
            reg_write(ctx, reg, n, result);
        }
        if (insn->nf) {
            x86_set_flags(a, old_flags);
        }
        return;
    case 0x88:
    case 0xf4:
    case 0xf5: /* POPCNT, TZCNT, LZCNT. */
        if (insn->nd) {
            x86_undefined_instruction(cpu);
        }
        x = x86_read_operand(ctx, rm, n);
        if (op == 0x88) {
            result = __builtin_popcountll(x);
            x86_set_flags(a, (old_flags & ~CC_MASK) | (x ? 0 : ZF));
        } else {
            result = !x ? n * 8 : op == 0xf4 ? __builtin_ctzll(x)
                                             : __builtin_clzll(x) - (64 - n * 8);
            x86_set_flags(a, (old_flags & ~CC_MASK) | (!x ? CF : 0) | (result ? 0 : ZF));
        }
        apx_write_result(ctx, insn, (Operand){.reg = reg}, n, result, old_flags);
        return;
    case 0x8f:
        if (rm.group) {
            x86_undefined_instruction(cpu);
        }
        apx_stack_pair(ctx, insn, rm, true);
        return;
    case 0x24:
    case 0x2c:
    case 0xa4:
    case 0xa5:
    case 0xac:
    case 0xad: {
        unsigned count = op & 1 ? x86_gpr(a, R_CX) : x86_fetch(ctx, 1);
        x = x86_read_operand(ctx, rm, n);
        y = reg_read(ctx, reg, n);
        result = x86_double_shift(a, n, x, y, count, op & 8);
        apx_write_result(ctx, insn, rm, n, result, old_flags);
        return;
    }
    case 0xaf:
        result = x86_imul(a, reg_read(ctx, reg, n), x86_read_operand(ctx, rm, n), n);
        apx_write_result(ctx, insn, (Operand){.reg = reg}, n, result, old_flags);
        return;
    case 0xc0:
    case 0xc1:
    case 0xd0 ... 0xd3:
        if (insn->nf && (rm.group == 2 || rm.group == 3)) {
            x86_undefined_instruction(cpu);
        }
        y = op < 0xd0 ? x86_fetch(ctx, 1) : (op & 2) ? x86_gpr(a, R_CX)
                                                     : 1;
        result = x86_shift(a, rm.group, n, x86_read_operand(ctx, rm, n), y);
        apx_write_result(ctx, insn, rm, n, result, old_flags);
        return;
    case 0xf0:
    case 0xf1: /* CRC32 */
        if (insn->nd || insn->nf) {
            x86_undefined_instruction(cpu);
        }
        x = x86_read_operand(ctx, rm, n);
        reg_write(ctx, reg, 4, crc32_update_le(x86_gpr(a, reg), x, n, crc32_castagnoli));
        return;
    case 0xf6:
    case 0xf7:
        if ((rm.group == 2 && insn->nf) || (rm.group >= 4 && insn->nd)) {
            x86_undefined_instruction(cpu);
        }
        x = x86_read_operand(ctx, rm, n);
        if (rm.group >= 4) {
            x86_muldiv(ctx, rm.group, x, n);
            if (insn->nf) {
                x86_set_flags(a, old_flags);
            }
        } else {
            result = rm.group == 2 ? ~x : x86_alu(a, SUB, n, 0, x);
            apx_write_result(ctx, insn, rm, n, result, old_flags);
        }
        return;
    case 0xfe:
    case 0xff:
        if (op == 0xff && rm.group == 6) {
            apx_stack_pair(ctx, insn, rm, false);
        } else if (rm.group <= 1) {
            result = x86_incdec(a, n, x86_read_operand(ctx, rm, n), rm.group == 1);
            apx_write_result(ctx, insn, rm, n, result, old_flags);
        } else {
            x86_undefined_instruction(cpu);
        }
        return;
    default:
        x86_undefined_instruction(cpu);
    }
}

bool x86_execute_apx(DisasContext* ctx, const X86Evex* evex) {
    unsigned p0 = evex->p0, p1 = evex->p1, p2 = evex->p2;
    unsigned map = p0 & 7, pp = p1 & 3, op = evex->opcode;
    bool wide = p1 & 0x80, nd = p2 & 0x10, nf = p2 & 4;
    unsigned dest = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);

    ctx->rex = 0x40 | (wide ? 8 : 0) | ((~p0 >> 5) & 7) |
               ((p0 & 8) ? X86_REX_B4 : 0) |
               ((p1 & 4) ? 0 : X86_REX_X4) |
               ((p0 & 16) ? 0 : X86_REX_R4);
    if ((map == 4 || map == 7) && op == 0xf8 && pp >= X86_PREFIX_F3) {
        if (p2 != 8 || dest || wide) {
            x86_undefined_instruction(ctx->cpu);
        }
        x86_execute_user_msr(ctx, pp, map == 7);
        return true;
    }
    if (map == 2 && op >= 0x49 && op <= 0x4b && p2 == 8) {
        X86Vex vex = {.map = map, .opcode = op, .prefix = pp, .vvvv = dest, .wide = wide};
        return x86_execute_amx(ctx, &vex, true);
    }
    if (map == 1 && op >= 0x90 && op <= 0x93 && p2 == 8 && !dest) {
        X86Vex vex = {.map = map, .opcode = op, .prefix = pp, .wide = wide};
        return x86_execute_opmask(ctx, &vex);
    }
    if (map == 4) {
        if (op == 0xfc) {
            if (p2 != 8 || dest) {
                x86_undefined_instruction(ctx->cpu);
            }
            x86_execute_rao_int(ctx, pp, wide ? 8 : 4);
            return true;
        }
        APXInsn insn = {.opcode = op, .prefix = pp, .dest = dest, .nd = nd, .nf = nf, .evex3 = p1, .evex4 = p2, .size = wide ? 8 : pp == X86_PREFIX_66 ? 2
                                                                                                                                                       : 4};
        apx_map4(ctx, &insn);
        return true;
    }
    if ((map == 2 || map == 3) && !(p2 & ~0x0c)) {
        bool can_nf = map == 2 && (op == 0xf2 || op == 0xf3 ||
                                   ((op == 0xf5 || op == 0xf7) && !pp));
        X86Vex vex = {.map = map, .opcode = op, .prefix = pp, .vvvv = dest, .wide = wide};
        uint64_t old_flags = x86_flags(cpu_env(ctx->cpu));
        if ((!nf && x86_execute_cmpccxadd(ctx, &vex)) ||
            ((!nf || can_nf) && x86_execute_bmi(ctx, &vex))) {
            if (nf) {
                x86_set_flags(cpu_env(ctx->cpu), old_flags);
            }
            return true;
        }
    }
    return false;
}
