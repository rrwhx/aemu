#include "qemu/osdep.h"
#include "insns.h"
#include "fpu/softfloat-macros.h"
#include "x87.h"
#include "xstate.h"

void x86_x87_configure(CPUArchState* a) {
    static const FloatRoundMode modes[] = {float_round_nearest_even, float_round_down,
                                           float_round_up, float_round_to_zero};
    static const FloatX80RoundPrec prec[] = {floatx80_precision_s, floatx80_precision_x,
                                             floatx80_precision_d, floatx80_precision_x};
    set_float_2nan_prop_rule(float_2nan_prop_x87, &a->fp_status);
    set_float_default_nan_pattern(0xc0, &a->fp_status);
    set_float_rounding_mode(modes[a->fcw >> 10 & 3], &a->fp_status);
    set_floatx80_rounding_precision(prec[a->fcw >> 8 & 3], &a->fp_status);
    set_float_exception_flags(0, &a->fp_status);
}

static void x87_compare(CPUArchState* a, floatx80 x, floatx80 y, bool quiet, bool flags) {
    FloatRelation rel = quiet ? floatx80_compare_quiet(x, y, &a->fp_status)
                              : floatx80_compare(x, y, &a->fp_status);
    unsigned cc = rel == float_relation_less        ? CF
                  : rel == float_relation_equal     ? ZF
                  : rel == float_relation_unordered ? CF | PF | ZF
                                                    : 0;
    if (flags) {
        x86_set_cc(a, cc);
    } else {
        a->fsw = (a->fsw & ~0x4700) | (cc << 8);
    }
}

static floatx80 x87_binary(unsigned group, floatx80 lhs, floatx80 rhs, float_status* s) {
    switch (group) {
    case 0:
        return floatx80_add(lhs, rhs, s);
    case 1:
        return floatx80_mul(lhs, rhs, s);
    case 4:
        return floatx80_sub(lhs, rhs, s);
    case 5:
        return floatx80_sub(rhs, lhs, s);
    case 6:
        return floatx80_div(lhs, rhs, s);
    default:
        return floatx80_div(rhs, lhs, s);
    }
}

static void x87_arith(CPUArchState* a, unsigned group, floatx80* dst, floatx80 rhs) {
    floatx80 lhs = *dst;
    if (group == 2 || group == 3) {
        x87_compare(a, lhs, rhs, false, false);
        return;
    }
    *dst = x87_binary(group, lhs, rhs, &a->fp_status);
    if (get_float_exception_flags(&a->fp_status) & float_flag_inexact) {
        float_status trunc = a->fp_status;
        set_float_rounding_mode(float_round_to_zero, &trunc);
        floatx80 down = x87_binary(group, lhs, rhs, &trunc);
        if (down.low != dst->low || down.high != dst->high) {
            a->fsw |= 0x200;
        }
    }
}

static floatx80 fp_load80(CPUState* cpu, uint64_t ea) {
    uint64_t words[2];
    interp_load_words(cpu, ea, words, 10);
    return make_floatx80(words[1], words[0]);
}
static void fp_store80(CPUState* cpu, uint64_t ea, floatx80 v) {
    const uint64_t words[] = {v.low, v.high};
    interp_store_words(cpu, ea, words, 10);
}

static unsigned fp_tag(CPUArchState* a, unsigned i) {
    floatx80 v = x86_fp(a, i);
    if (!(a->fp_valid & (1U << i))) {
        return 3;
    }
    if (!(v.high & 0x7fff) && !v.low) {
        return 1;
    }
    if (!(v.low >> 63) || !(v.high & 0x7fff) || (v.high & 0x7fff) == 0x7fff) {
        return 2;
    }
    return 0;
}

static void fp_init(CPUArchState* a) {
    a->fcw = 0x37f;
    a->fsw = a->fp_valid = a->fop = 0;
    a->fip = a->fdp = 0;
}

static void fp_control_word(CPUArchState* a, uint16_t cw) {
    a->fcw = cw;
    a->fsw &= ~(FPUS_SE | FPUS_B);
    if (a->fsw & ~cw & FPUC_EM) {
        a->fsw |= FPUS_SE | FPUS_B;
    }
}

static void x87_transfer_env(CPUState* cpu, uint64_t ea, unsigned n, bool restore, bool regs) {
    CPUArchState* a = cpu_env(cpu);
    x86_probe(cpu, ea, 7 * n + (regs ? 80 : 0), !restore);
    if (restore) {
        a->fcw = cpu_ld(cpu, ea, 2);
        a->fsw = cpu_ld(cpu, ea + n, 2);
        unsigned tag = cpu_ld(cpu, ea + n * 2, 2);
        a->fp_valid = 0;
        for (unsigned i = 0; i < 8; i++) {
            if (((tag >> (2 * i)) & 3) != 3) {
                a->fp_valid |= 1U << i;
            }
        }
        a->fip = cpu_ld(cpu, ea + n * 3, n);
        a->fdp = cpu_ld(cpu, ea + n * 5, n);
        if (n == 4) {
            a->fop = cpu_ld(cpu, ea + 18, 2) & 0x7ff;
        }
    } else {
        unsigned tag = 0;
        for (unsigned i = 0; i < 8; i++) {
            tag |= fp_tag(a, i) << (i * 2);
        }
        cpu_st(cpu, ea, n, 0xffff0000U | a->fcw);
        cpu_st(cpu, ea + n, n, 0xffff0000U | a->fsw);
        cpu_st(cpu, ea + 2 * n, n, 0xffff0000U | tag);
        cpu_st(cpu, ea + 3 * n, n, a->fip);
        cpu_st(cpu, ea + 4 * n, n, (uint32_t)a->fop << 16);
        cpu_st(cpu, ea + 5 * n, n, a->fdp);
        cpu_st(cpu, ea + 6 * n, n, 0);
    }
    if (regs) {
        for (unsigned i = 0; i < 8; i++) {
            unsigned r = st_index(a, i);
            uint64_t slot = ea + n * 7 + i * 10;
            if (restore) {
                *x86_fp_dest(a, r) = fp_load80(cpu, slot);
            } else {
                fp_store80(cpu, slot, x86_fp(a, r));
            }
        }
    }
}

#ifdef CONFIG_USER_ONLY
void x86_legacy_fpstate_transfer(CPUState* cpu, uint64_t ea, bool restore) {
    x87_transfer_env(cpu, ea, 4, restore, true);
}
#endif

static void x87_env(DisasContext* d, uint64_t ea, bool restore, bool regs) {
    CPUArchState* a = cpu_env(d->cpu);
    x87_transfer_env(d->cpu, ea, d->op_size == 2 ? 2 : 4, restore, regs);
    if (!restore) {
        if (regs) {
            fp_init(a);
        } else {
            fp_control_word(a, a->fcw | 0x3f);
        }
    }
}

static floatx80 x87_constant(CPUArchState* a, unsigned i) {
    unsigned rc = a->fcw & FPU_RC_MASK;
    bool down = rc == FPU_RC_DOWN || rc == FPU_RC_CHOP;
    switch (i) {
    case 0:
        return floatx80_one;
    case 1:
        return rc == FPU_RC_UP ? floatx80_l2t_u : floatx80_l2t;
    case 2:
        return down ? floatx80_l2e_d : floatx80_l2e;
    case 3:
        return down ? floatx80_pi_d : floatx80_pi;
    case 4:
        return down ? floatx80_lg2_d : floatx80_lg2;
    case 5:
        return down ? floatx80_ln2_d : floatx80_ln2;
    default:
        return floatx80_zero;
    }
}

/* Exceptions that precede a numeric memory store leave both memory and TOP
 * untouched when unmasked. The next waiting instruction delivers #MF. */
static bool x87_store_ok(CPUArchState* a) {
    x87_merge_exception_flags(a, 0);
    return !(a->fsw & ~a->fcw & (FPUS_IE | FPUS_DE | FPUS_ZE));
}

static void x87_mem(DisasContext* d, unsigned op, unsigned g, uint64_t ea) {
    CPUState* cpu = d->cpu;
    CPUArchState* env = cpu_env(cpu);
    if (d->lock) {
        x86_undefined_instruction(cpu);
    }
    float_status* s = &env->fp_status;
    floatx80 value;
    if (!(op & 1)) {
        if (op == 0xd8) {
            value = float32_to_floatx80(cpu_ld(cpu, ea, 4), s);
        } else if (op == 0xdc) {
            value = float64_to_floatx80(cpu_ld(cpu, ea, 8), s);
        } else if (op == 0xda) {
            value = int32_to_floatx80(cpu_ld(cpu, ea, 4), s);
        } else {
            value = int32_to_floatx80((int16_t)cpu_ld(cpu, ea, 2), s);
        }
        x87_arith(env, g, &ST_DEST(0), value);
        if (g == 3) {
            fpop(env);
        }
    } else if ((op == 0xd9 || op == 0xdd) && (g == 4 || g == 6)) {
        x87_env(d, ea, g == 4, op == 0xdd);
    } else if (op == 0xd9 && g == 5) {
        fp_control_word(env, cpu_ld(cpu, ea, 2));
    } else if ((op == 0xd9 || op == 0xdd) && g == 7) {
        cpu_st(cpu, ea, 2, op == 0xd9 ? env->fcw : env->fsw);
    } else if (op == 0xdf && (g == 4 || g == 6)) {
        if (g == 4) {
            uint8_t bcd[10];
            interp_load_bytes(cpu, ea, bcd, sizeof(bcd), MMU_DATA_LOAD);
            uint64_t mag = 0;
            for (int i = 8; i >= 0; i--) {
                unsigned b = bcd[i];
                mag = 100 * mag + 10 * (b >> 4) + (b & 15);
            }
            value = int64_to_floatx80(mag, s);
            if (bcd[9] & 128) {
                value.high |= 0x8000;
            }
            fpush(env);
            ST_DEST(0) = value;
        } else {
            x86_probe(cpu, ea, 10, true);
            int64_t v = floatx80_to_int64(ST0, s);
            uint64_t mag = v < 0 ? -(uint64_t)v : (uint64_t)v;
            if (mag >= UINT64_C(1000000000000000000) ||
                get_float_exception_flags(s) & float_flag_invalid) {
                /* An out-of-range rounded result raises invalid only. */
                set_float_exception_flags(float_flag_invalid, s);
                if (!x87_store_ok(env)) {
                    return;
                }
                const uint64_t words[] = {UINT64_C(0xc000000000000000), 0xffff};
                interp_store_words(cpu, ea, words, 10);
            } else {
                uint8_t bcd[10];
                for (unsigned i = 0; i < 9; i++, mag /= 100) {
                    bcd[i] = ((mag / 10 % 10) << 4) | (mag % 10);
                }
                bcd[9] = (ST0.high >> 8) & 0x80;
                interp_store_bytes(cpu, ea, bcd, sizeof(bcd));
            }
            fpop(env);
        }
    } else if (g == 0 || (g == 5 && (op == 0xdb || op == 0xdf))) {
        if (op == 0xd9) {
            value = float32_to_floatx80(cpu_ld(cpu, ea, 4), s);
        } else if (op == 0xdd) {
            value = float64_to_floatx80(cpu_ld(cpu, ea, 8), s);
        } else if (op == 0xdb && g == 5) {
            value = fp_load80(cpu, ea);
        } else {
            unsigned n = g == 5 ? 8 : op == 0xdb ? 4
                                                 : 2;
            set_floatx80_rounding_precision(floatx80_precision_x, s);
            value = int64_to_floatx80(sext(cpu_ld(cpu, ea, n), n), s);
        }
        fpush(env);
        ST_DEST(0) = value;
    } else if ((op == 0xd9 || op == 0xdd) && (g == 2 || g == 3)) {
        uint64_t raw = op == 0xd9 ? floatx80_to_float32(ST0, s) : floatx80_to_float64(ST0, s);
        if (!x87_store_ok(env)) {
            return;
        }
        if (get_float_exception_flags(s) & float_flag_inexact) {
            float_status trunc = *s;
            set_float_rounding_mode(float_round_to_zero, &trunc);
            uint64_t down = op == 0xd9 ? floatx80_to_float32(ST0, &trunc)
                                       : floatx80_to_float64(ST0, &trunc);
            if (down != raw) {
                env->fsw |= 0x200;
            }
        }
        cpu_st(cpu, ea, op == 0xd9 ? 4 : 8, raw);
        if (g == 3) {
            fpop(env);
        }
    } else if (op == 0xdb && g == 7) {
        fp_store80(cpu, ea, ST0);
        fpop(env);
    } else if (g == 1 || ((op == 0xdb || op == 0xdf) &&
                          (g == 2 || g == 3 || (op == 0xdf && g == 7)))) {
        unsigned n = op == 0xdd || g == 7 ? 8 : op == 0xdf ? 2
                                                           : 4;
        int64_t v = g == 1 ? floatx80_to_int64_round_to_zero(ST0, s) : floatx80_to_int64(ST0, s);
        if ((get_float_exception_flags(s) & float_flag_invalid) || v != sext(v, n)) {
            set_float_exception_flags(float_flag_invalid, s);
            v = 1ULL << (8 * n - 1);
        }
        if (!x87_store_ok(env)) {
            return;
        }
        if ((get_float_exception_flags(s) & (float_flag_inexact | float_flag_invalid)) ==
            float_flag_inexact) {
            float_status trunc = *s;
            if (v != floatx80_to_int64_round_to_zero(ST0, &trunc)) {
                env->fsw |= 0x200;
            }
        }
        cpu_st(cpu, ea, n, v);
        if (g != 2) {
            fpop(env);
        }
    } else {
        x86_undefined_instruction(cpu);
    }
}

/* Describe the logical stack inputs and the extra push separately. FXAM,
 * FFREE and the environment instructions explicitly accept empty slots. */
static unsigned x87_inputs(unsigned op, unsigned g, unsigned i, bool mem, bool* pushes) {
    *pushes = false;
    if (mem) {
        if (!(op & 1)) {
            return 1;
        }
        if (!g || (g == 5 && (op == 0xdb || op == 0xdf)) || (op == 0xdf && g == 4)) {
            *pushes = true;
            return 0;
        }
        return g == 1 || g == 2 || g == 3 || ((op == 0xdb || op == 0xdf) && g == 7) ||
               (op == 0xdf && g == 6);
    }
    if (op == 0xd8 || op == 0xdc) {
        return 1 | (1U << i);
    }
    if (op == 0xd9) {
        if (g == 0 || g == 5) {
            *pushes = true;
            return g == 0 ? 1U << i : 0;
        }
        if (g == 1) {
            return 1 | (1U << i);
        }
        if (g == 3 || (g == 4 && i != 5)) {
            return 1;
        }
        if (g >= 6) {
            if (g == 6 && i >= 6) {
                return 0;
            }
            *pushes = (g == 6 && (i == 2 || i == 4)) || (g == 7 && i == 3);
            return ((g == 6 && (i == 1 || i == 3 || i == 5)) ||
                    (g == 7 && (i == 0 || i == 1 || i == 5)))
                       ? 3
                       : 1;
        }
    } else if (op == 0xde || (op == 0xda && g == 5) || ((op == 0xda || op == 0xdb) && g < 4) ||
               ((op == 0xdb || op == 0xdf) && (g == 5 || g == 6)) ||
               ((op == 0xdd || op == 0xdf) && g == 1) || (op == 0xdd && (g == 4 || g == 5))) {
        return 1 | (1U << i);
    } else if ((op == 0xdd || op == 0xdf) && (g == 2 || g == 3)) {
        return 1;
    }
    return 0;
}

/* Masked stack faults produce an indefinite value (or an unordered
 * comparison). Only the instruction's destinations become nonempty. */
static void x87_stack_fault(DisasContext* d, Operand rm, unsigned op, bool pushes) {
    CPUArchState* env = cpu_env(d->cpu);
    unsigned g = rm.group, i = rm.reg & 7, top = fp_top(env);
    unsigned index = (top + i) & 7;
    floatx80 indef = floatx80_default_nan(&env->fp_status);
    if (pushes) {
        if (!rm.mem && op == 0xd9 && g >= 6) {
            ST_DEST(0) = indef;
            env->fp_valid |= 1U << top;
        }
        fpush(env);
        ST_DEST(0) = indef;
    } else if (rm.mem && (op & 1)) {
        /* Store of an empty stack slot. The regular conversion handles
         * float, integer and BCD indefinite encodings and any pop. */
        ST_DEST(0) = indef;
        x87_mem(d, op, g, x86_operand_address(d, rm));
    } else if ((!rm.mem && (op == 0xdb || op == 0xdf)) && (g == 5 || g == 6)) {
        x86_set_cc(env, CF | PF | ZF);
        if (op == 0xdf) {
            fpop(env);
        }
    } else if (((rm.mem || op == 0xd8 || op == 0xdc || op == 0xde) && (g == 2 || g == 3)) ||
               (op == 0xda && g == 5) || (op == 0xdd && (g == 4 || g == 5)) ||
               (op == 0xd9 && g == 4 && i == 4)) {
        env->fsw = (env->fsw & ~0x4700) | 0x4500;
        if (g == 3 || g == 5 || (!rm.mem && op == 0xde)) {
            fpop(env);
        }
        if (!rm.mem && ((op == 0xde && g == 3) || (op == 0xda && g == 5))) {
            fpop(env);
        }
    } else if (!rm.mem && g == 1 && (op == 0xd9 || op == 0xdd || op == 0xdf)) {
        floatx80 v = env->fp_valid & (1U << top) ? ST0 : indef;
        ST_DEST(0) = env->fp_valid & (1U << index) ? ST(i) : indef;
        ST_DEST(i) = v;
        env->fp_valid |= (1U << top) | (1U << index);
    } else {
        bool pop = false;
        unsigned target = top;
        if (!rm.mem &&
            (op == 0xdc || op == 0xde || op == 0xdd || op == 0xdf || (op == 0xd9 && g == 3))) {
            target = index;
            pop = op == 0xde || op == 0xdf || g == 3;
        } else if (!rm.mem && op == 0xd9 &&
                   ((g == 6 && (i == 1 || i == 3)) || (g == 7 && i == 1))) {
            target = (top + 1) & 7;
            pop = true;
        }
        *x86_fp_dest(env, target) = indef;
        env->fp_valid |= 1U << target;
        if (pop) {
            fpop(env);
        }
    }
}

void x86_execute_x87(DisasContext* d, unsigned op) {
    /* D8..DF, indexed by ModR/M.reg. Each bit of a register-form entry
     * selects a legal ModR/M.r/m; the memory group has one bit per /digit. */
    static const uint8_t mem_groups[8] = {0xff, 0xfd, 0xff, 0xaf, 0xff, 0xdf, 0xff, 0xff};
    static const uint8_t reg_forms[8][8] = {
        {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff},
        {0xff, 0xff, 0x01, 0xff, 0x33, 0x7f, 0xff, 0xff},
        {0xff, 0xff, 0xff, 0xff, 0x00, 0x02, 0x00, 0x00},
        {0xff, 0xff, 0xff, 0xff, 0x1f, 0xff, 0xff, 0x00},
        {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff},
        {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00},
        {0xff, 0xff, 0xff, 0x02, 0xff, 0xff, 0xff, 0xff},
        {0xff, 0xff, 0xff, 0xff, 0x01, 0xff, 0xff, 0x00},
    };
    CPUState* cpu = d->cpu;
    CPUArchState* env = cpu_env(cpu);
    if (env->cr[0] & 12) {
        x86_fault(cpu, 7, 0);
    }
    Operand rm = x86_decode_modrm(d);
    unsigned g = rm.group, i = rm.reg & 7, sub = g * 8 + i;
    if (rm.mem ? !(mem_groups[op & 7] & (1U << g)) : !(reg_forms[op & 7][g] & (1U << i))) {
        x86_undefined_instruction(cpu);
    }
    if (rm.mem && (op & 1) && g == 1 && !x86_has(env, X86_FEAT_SSE3)) {
        x86_undefined_instruction(cpu);
    }
    bool compare_eflags = !rm.mem && (op == 0xdb || op == 0xdf) && (g == 5 || g == 6);
    bool control = rm.mem ? ((op == 0xd9 || op == 0xdd) && g >= 4)
                          : ((op == 0xdb && g == 4) || (op == 0xdf && sub == 32));
    if ((env->fsw & 0x80) && !(control && (rm.mem ? g >= 6 : true))) {
        x86_fault(cpu, 16, 0);
    }
    x86_x87_configure(env);
    if (!control) {
        env->fip = cpu_env(cpu)->pc;
        env->fop = ((op & 7) << 8) | rm.encoding;
        if (rm.mem) {
            env->fdp = x86_operand_address(d, rm);
        }
        /* FCOMI/FUCOMI and their popping forms leave C1 unchanged. */
        if (!compare_eflags) {
            env->fsw &= ~0x200;
        }
    }
    unsigned top = fp_top(env);
    bool pushes;
    unsigned logical = x87_inputs(op, g, i, rm.mem, &pushes);
    unsigned inputs = ((logical << top) | (logical >> (8 - top))) & 255;
    bool overflow = pushes && (env->fp_valid & (1U << ((top - 1) & 7)));
    if (overflow || (inputs & ~env->fp_valid)) {
        env->fsw |= FPUS_SF;
        env->fsw = (env->fsw & ~0x200) | (overflow ? 0x200 : 0);
        x87_set_exception(env, FPUS_IE);
        if (!(env->fcw & FPUS_IE)) {
            return;
        }
        x87_stack_fault(d, rm, op, pushes);
        return;
    }
    /* Normal arithmetic can raise a deferred exception. Preserve the two
     * destinations and TOP until the pre-computation checks have passed. */
    unsigned dst = (top + i) & 7;
    floatx80 saved0 = x86_fp(env, top), savedi = x86_fp(env, dst);
    uint8_t saved_tags = env->fp_valid;
    uint64_t saved_flags = x86_flags(env);
    if (rm.mem) {
        x87_mem(d, op, g, x86_operand_address(d, rm));
    } else if (op == 0xd8 || op == 0xdc || (op == 0xde && (g < 2 || g >= 4))) {
        if (op == 0xd8 || g == 2 || g == 3) {
            x87_arith(env, g, &ST_DEST(0), ST(i));
        } else {
            x87_arith(env, g < 4 ? g : g ^ 1, &ST_DEST(i), ST0);
        }
        if (g == 3 || op == 0xde) {
            fpop(env);
        }
    } else if (op == 0xd9 && g == 0) {
        floatx80 value = ST(i);
        fpush(env);
        ST_DEST(0) = value;
    } else if ((op == 0xd9 || op == 0xdd || op == 0xdf) && g == 1) {
        floatx80 value = ST0;
        ST_DEST(0) = ST(i);
        ST_DEST(i) = value;
    } else if (op == 0xd9 && sub == 16) {
        /* FNOP */
    } else if (op == 0xd9 && g == 4) {
        if (i == 0) {
            ST_DEST(0).high ^= 0x8000;
        } else if (i == 1) {
            ST_DEST(0).high &= 0x7fff;
        } else if (i == 4) {
            x87_compare(env, ST0, floatx80_zero, false, false);
        } else if (i == 5) {
            x87_fxam(env);
        } else {
            x86_undefined_instruction(cpu);
        }
    } else if (op == 0xd9 && g == 5 && i <= 6) {
        fpush(env);
        ST_DEST(0) = x87_constant(env, i);
    } else if (op == 0xd9 && g >= 6) {
        switch (sub - 48) {
        case 0:
            x87_f2xm1(env);
            break;
        case 1:
            x87_fyl2x(env);
            break;
        case 2:
            x87_fptan(env);
            break;
        case 3:
            x87_fpatan(env);
            break;
        case 4:
            x87_fxtract(env);
            break;
        case 5:
            x87_fprem1(env);
            break;
        case 6:
            fp_set_top(env, fp_top(env) - 1);
            break;
        case 7:
            fp_set_top(env, fp_top(env) + 1);
            break;
        case 8:
            x87_fprem(env);
            break;
        case 9:
            x87_fyl2xp1(env);
            break;
        case 10:
            x87_fsqrt(env);
            break;
        case 11:
            x87_fsincos(env);
            break;
        case 12:
            x87_frndint(env);
            break;
        case 13:
            x87_fscale(env);
            break;
        case 14:
            x87_fsin(env);
            break;
        case 15:
            x87_fcos(env);
            break;
        }
    } else if ((op == 0xda || op == 0xdb) && g < 4) {
        unsigned conds[] = {CF, ZF, CF | ZF, PF};
        if (!!(x86_flags(env) & conds[g]) != (op == 0xdb)) {
            ST_DEST(0) = ST(i);
        }
    } else if (op == 0xde && g == 2) {
        x87_compare(env, ST0, ST(i), false, false);
        fpop(env);
    } else if ((op == 0xda && sub == 41) || (op == 0xde && sub == 25)) {
        x87_compare(env, ST0, ST1, op == 0xda, false);
        fpop(env);
        fpop(env);
    } else if (op == 0xdb && g == 4 && i <= 4) {
        if (i == 2) {
            env->fsw &= 0x7f00;
        }
        if (i == 3) {
            fp_init(env);
        }
    } else if (compare_eflags) {
        x87_compare(env, ST0, ST(i), g == 5, true);
        if (op == 0xdf) {
            fpop(env);
        }
    } else if (op == 0xdd && (g == 4 || g == 5)) {
        x87_compare(env, ST0, ST(i), true, false);
        if (g == 5) {
            fpop(env);
        }
    } else if ((op == 0xdd || op == 0xdf) && g == 0) {
        env->fp_valid &= ~(1U << ((fp_top(env) + i) & 7));
        if (op == 0xdf) {
            fpop(env);
        }
    } else if (((op == 0xdd || op == 0xdf) && (g == 2 || g == 3)) || (op == 0xd9 && g == 3)) {
        ST_DEST(i) = ST0;
        env->fp_valid |= 1U << ((fp_top(env) + i) & 7);
        if (g == 3 || op == 0xdf) {
            fpop(env);
        }
    } else if (op == 0xdf && sub == 32) {
        reg_write(d, R_AX, 2, env->fsw);
    } else {
        x86_undefined_instruction(cpu);
    }
    x87_merge_exception_flags(env, 0);
    if (!control && (env->fsw & ~env->fcw & (FPUS_IE | FPUS_DE | FPUS_ZE))) {
        *x86_fp_dest(env, top) = saved0;
        *x86_fp_dest(env, dst) = savedi;
        env->fp_valid = saved_tags;
        fp_set_top(env, top);
        x86_set_flags(env, saved_flags);
    }
}
