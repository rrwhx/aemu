/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "insns.h"
#ifdef CONFIG_USER_ONLY
#include "linux-user/mmap.h"
#endif

bool x86_cet_control_valid(const CPUArchState* a, uint64_t value) {
    unsigned suppressed_and_waiting = X86_CET_SUPPRESS | X86_CET_WAIT;
    uint64_t reserved = 0x3c0;
    if (!x86_has(a, X86_FEAT_CET_SHSTK)) {
        reserved |= 3;
    }
    if (!x86_has(a, X86_FEAT_CET_IBT)) {
        reserved |= ~UINT64_C(3);
    }
    return !(value & reserved) && (value & suppressed_and_waiting) != suppressed_and_waiting &&
           x86_canonicalize(a, value) == value;
}

static void* shadow_stack_ptr(CPUState* cpu, uint64_t addr, unsigned size, unsigned cpl, bool write) {
    if ((addr & (size - 1)) || x86_canonicalize(cpu_env(cpu), addr) != addr) {
        x86_fault(cpu, 13, 0);
    }
#if defined(CONFIG_USER_ONLY) && defined(TARGET_X86_64)
    return linux_user_shadow_ptr(cpu, addr, size, write);
#elif defined(CONFIG_USER_ONLY)
    x86_undefined_instruction(cpu);
#else
    return x86_shadow_ptr(cpu, addr, size, cpl == 3, write);
#endif
}

uint64_t x86_shadow_load(CPUState* cpu, uint64_t addr, unsigned size, unsigned cpl) {
    return ldn_le_p(shadow_stack_ptr(cpu, addr, size, cpl, false), size);
}

void x86_shadow_store(CPUState* cpu, uint64_t addr, unsigned size, unsigned cpl, uint64_t value) {
    stn_le_p(shadow_stack_ptr(cpu, addr, size, cpl, true), size, value);
}

void x86_shadow_push_return(CPUState* cpu, uint64_t ip) {
    CPUArchState* a = cpu_env(cpu);
    unsigned width = a->long_mode ? 8 : 4;
    uint64_t addr = a->ssp - width;
    x86_shadow_store(cpu, addr, width, x86_cpl(a), ip);
    a->ssp = addr;
}

void x86_shadow_pop_return(CPUState* cpu, uint64_t ip, unsigned error) {
    CPUArchState* a = cpu_env(cpu);
    unsigned width = a->long_mode ? 8 : 4;
    if (x86_shadow_load(cpu, a->ssp, width, x86_cpl(a)) != ip) {
        x86_fault(cpu, 21, error);
    }
    a->ssp += width;
}

static bool shadow_set_busy(CPUState* cpu, uint64_t addr, unsigned cpl, bool busy) {
    void* slot = shadow_stack_ptr(cpu, addr, 8, cpl, true);
    if (ldq_le_p(slot) != (addr | !busy)) {
        return false;
    }
    stq_le_p(slot, addr | busy);
    return true;
}

void x86_shadow_enter(CPUState* cpu, unsigned cpl, bool long64, unsigned ist, uint64_t return_ip) {
    CPUArchState* a = cpu_env(cpu);
    unsigned old_cpl = x86_cpl(a);
    bool privilege_change = old_cpl != cpl;
    uint64_t old_ssp = a->ssp, ssp = old_ssp;

    if (x86_shadow_enabled_for(a, cpl)) {
        bool push_frame = !privilege_change || old_cpl != 3;
        if (privilege_change || ist) {
            ssp = ist ? cpu_ld(cpu, a->interrupt_ssp_table + 8 * ist, 8) : a->pl_ssp[cpl];
            if ((ssp & 7) || (push_frame && (ssp & 31) != 24) ||
                (!long64 && ssp > UINT32_MAX) || !shadow_set_busy(cpu, ssp, cpl, true)) {
                x86_fault(cpu, 13, 0);
            }
        } else if (!long64 && ssp > UINT32_MAX) {
            x86_fault(cpu, 13, 0);
        }
        if (push_frame) {
            if (ssp & 4) {
                x86_shadow_store(cpu, ssp - 4, 4, cpl, 0);
                ssp &= ~UINT64_C(7);
            }
            x86_shadow_store(cpu, ssp - 8, 8, cpl, a->seg[S_CS].selector);
            x86_shadow_store(cpu, ssp - 16, 8, cpl, linear_address(a, S_CS, return_ip));
            x86_shadow_store(cpu, ssp - 24, 8, cpl, old_ssp);
            ssp -= 24;
        }
    }
    if (privilege_change && old_cpl == 3 && x86_shadow_enabled_for(a, 3)) {
        a->pl_ssp[3] = old_ssp;
    }
    a->ssp = ssp;
}

void x86_shadow_leave(CPUState* cpu, X86Segment cs, uint64_t ip, bool iret) {
    CPUArchState* a = cpu_env(cpu);
    unsigned old_cpl = x86_cpl(a), cpl = cs.selector & 3;
    bool returning_to_user = old_cpl < 3 && cpl == 3;
    bool current = x86_shadow_enabled_for(a, old_cpl);
    bool target = x86_shadow_enabled_for(a, cpl);
    bool long64 = (a->efer & (1 << 10)) && (cs.attr & 0x2000);
    uint64_t token = a->ssp, ssp = returning_to_user ? a->pl_ssp[3] : a->ssp;

    if (current) {
        if (token & 7) {
            x86_fault(cpu, 21, 2); /* #CP(FAR-RET/IRET) */
        }
        if (!returning_to_user) {
            uint64_t lip = long64 ? ip : (uint32_t)(cs.base + ip);
            ssp = x86_shadow_load(cpu, token, 8, old_cpl);
            uint64_t saved_lip = x86_shadow_load(cpu, token + 8, 8, old_cpl);
            uint64_t saved_cs = x86_shadow_load(cpu, token + 16, 8, old_cpl);
            if ((ssp & 3) || saved_lip != lip || saved_cs != cs.selector) {
                x86_fault(cpu, 21, 2);
            }
            token += 24;
        }
    }
    if (target && (long64 ? x86_canonicalize(a, ssp) != ssp : ssp > UINT32_MAX)) {
        x86_fault(cpu, 13, 0);
    }
    if (current && old_cpl < 3 &&
        (old_cpl != cpl || (iret && (a->efer & (1 << 10)) && token != (ssp & ~UINT64_C(7))))) {
        shadow_set_busy(cpu, token, old_cpl, false);
    }
    if (target) {
        a->ssp = ssp;
    }
}

void x86_shadow_switch_syscall(CPUArchState* a) {
    if (x86_shadow_enabled(a)) {
        a->pl_ssp[3] = a->ssp;
    }
    if (x86_shadow_enabled_for(a, 0)) {
        a->ssp = 0;
    }
}

static void restore_ssp(CPUState* cpu, uint64_t addr, unsigned cpl) {
    CPUArchState* a = cpu_env(cpu);
    uint64_t token = x86_shadow_load(cpu, addr, 8, cpl);
    if ((token & 3) != a->long_mode || (!a->long_mode && token >> 32) ||
        (((token & ~UINT64_C(1)) - 8) & ~UINT64_C(7)) != addr) {
        x86_fault(cpu, 21, 4); /* #CP(RSTORSSP) */
    }
    x86_shadow_store(cpu, addr, 8, cpl, a->ssp | 2 | a->long_mode);
    a->ssp = addr;
    x86_set_cc(a, ((token >> 2) & CF));
}

static void save_previous_ssp(CPUState* cpu, unsigned cpl) {
    CPUArchState* a = cpu_env(cpu);
    uint64_t token = x86_shadow_load(cpu, a->ssp, 8, cpl);
    bool alignment_hole = x86_flags(a) & CF;
    if (!(token & 2) || (!a->long_mode && token >> 32) ||
        (alignment_hole && (a->long_mode || x86_shadow_load(cpu, a->ssp + 8, 4, cpl)))) {
        x86_fault(cpu, 13, 0);
    }
    uint64_t previous = token & ~UINT64_C(3);
    if (previous & 4) {
        x86_shadow_store(cpu, previous - 4, 4, cpl, 0);
    }
    x86_shadow_store(cpu, (previous & ~UINT64_C(7)) - 8, 8, cpl, previous | a->long_mode);
    a->ssp += alignment_hole ? 12 : 8;
}

bool x86_shadow_stack_insn(DisasContext* ctx, unsigned opcode, Operand rm) {
    if (ctx->rep != 0xf3) {
        return false;
    }
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    unsigned width = ctx->rex & 8 ? 8 : 4;
    bool rdssp = opcode == 0x1e && !rm.mem && rm.group == 1;
    bool incssp = opcode == 0xae && !rm.mem && rm.group == 5;
    bool clear_busy = opcode == 0xae && rm.mem && rm.group == 6;
    bool set_busy = opcode == 1 && rm.encoding == 0xe8;
    bool save_prev = opcode == 1 && rm.encoding == 0xea;
    bool restore = opcode == 1 && rm.mem && rm.group == 5;
    if (!(rdssp || incssp || clear_busy || set_busy || save_prev || restore)) {
        return false;
    }
    if (ctx->lock) {
        x86_undefined_instruction(cpu);
    }
    bool supervisor = set_busy || clear_busy;
    unsigned cpl = x86_cpl(a);
    if (!x86_shadow_enabled_for(a, supervisor ? 0 : cpl)) {
        if (!rdssp) {
            x86_undefined_instruction(cpu);
        }
        return true;
    }
    if (supervisor && cpl) {
        x86_fault(cpu, 13, 0);
    }
    if (rdssp) {
        reg_write(ctx, rm.reg, width, a->ssp);
    } else if (incssp) {
        unsigned count = reg_read(ctx, rm.reg, width) & 255;
        x86_shadow_load(cpu, a->ssp, width, cpl);
        if (count > 1) {
            x86_shadow_load(cpu, a->ssp + (count - 1) * width, width, cpl);
        }
        a->ssp += count * width;
    } else if (save_prev) {
        save_previous_ssp(cpu, cpl);
    } else if (restore) {
        restore_ssp(cpu, x86_operand_address(ctx, rm), cpl);
    } else {
        uint64_t addr = set_busy ? a->pl_ssp[0] : x86_operand_address(ctx, rm);
        bool valid = shadow_set_busy(cpu, addr, 0, set_busy);
        if (set_busy) {
            if (!valid) {
                x86_fault(cpu, 21, 5); /* #CP(SETSSBSY) */
            }
            a->ssp = addr;
        } else {
            x86_set_cc(a, !valid);
            a->ssp = 0;
        }
    }
    return true;
}

bool x86_shadow_explicit_write(DisasContext* ctx, unsigned opcode) {
    if (ctx->rep || (opcode == 0xf5 && !ctx->override_op) || (opcode == 0xf6 && ctx->override_op) ||
        (opcode != 0xf5 && opcode != 0xf6)) {
        return false;
    }
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    Operand rm = x86_decode_modrm(ctx);
    bool user = opcode == 0xf5;
    unsigned cpl = x86_cpl(a);
    unsigned required = X86_CET_SHSTK | X86_CET_WRSS;
    if (ctx->lock || !rm.mem || !x86_has(a, X86_FEAT_CET_SHSTK) || !x86_cet_enabled(a) ||
        (!user && (a->cet_control[cpl == 3] & required) != required)) {
        x86_undefined_instruction(cpu);
    }
    if (user && cpl) {
        x86_fault(cpu, 13, 0);
    }
    unsigned width = ctx->rex & 8 ? 8 : 4;
    x86_shadow_store(cpu, x86_operand_address(ctx, rm), width, user ? 3 : cpl,
                     reg_read(ctx, reg_field(ctx, rm), width));
    return true;
}

void x86_ibt_track(CPUArchState* a, bool near, bool has_no_track_prefix) {
    if (!x86_cet_enabled(a)) {
        return;
    }
    uint64_t* control = &a->cet_control[x86_cet_class(a)];
    if (!(*control & X86_CET_ENDBR) ||
        (near && ((*control & X86_CET_SUPPRESS) || (has_no_track_prefix && (*control & X86_CET_NO_TRACK))))) {
        return;
    }
    *control = (*control & ~(uint64_t)X86_CET_SUPPRESS) | X86_CET_WAIT;
}

void x86_ibt_precheck(DisasContext* ctx, unsigned opcode) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (opcode == 0x0f && ctx->rep == 0xf3 && !ctx->lock) {
        uint64_t ip = ctx->ip;
        bool endbranch = x86_fetch(ctx, 1) == 0x1e &&
                         x86_fetch(ctx, 1) == (a->long_mode ? 0xfa : 0xfb);
        ctx->ip = ip;
        if (endbranch) {
            return;
        }
    }

    uint64_t* control = &a->cet_control[x86_cet_class(a)];
    if (*control & X86_CET_LEGACY_BITMAP) {
        uint64_t ip = linear_address(a, S_CS, cpu_env(cpu)->pc);
        uint64_t page = ip & (a->long_mode ? UINT64_C(0xffffffffffff) : UINT32_MAX);
        uint64_t bitmap_addr = (*control & ~UINT64_C(0xfff)) + (page >> 15);
        if (!(a->efer & (1 << 10))) {
            bitmap_addr = (uint32_t)bitmap_addr;
        }
        if (cpu_ld(cpu, bitmap_addr, 1) & (1U << ((page >> 12) & 7))) {
            *control &= ~(uint64_t)X86_CET_WAIT;
            if (!(*control & X86_CET_SUPPRESS_DISABLE)) {
                *control |= X86_CET_SUPPRESS;
            }
            return;
        }
    }
    x86_fault(cpu, 21, 3); /* #CP(ENDBRANCH) */
}

void x86_ibt_endbranch(CPUArchState* a) {
    if (x86_cet_enabled(a)) {
        uint64_t* control = &a->cet_control[x86_cet_class(a)];
        if (*control & X86_CET_ENDBR) {
            *control &= ~(uint64_t)(X86_CET_WAIT | X86_CET_SUPPRESS);
        }
    }
}
