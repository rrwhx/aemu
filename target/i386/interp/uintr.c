/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "exec/interp-memory.h"
#include "insns.h"
#include "qemu/host-utils.h"

enum {
    UINTR_VECTOR_SHIFT = 32,
    UINTR_ON = 1,
    UINTR_SN = 2,
    APIC_EXTENDED = 1 << 10,
    APIC_ENABLED = 1 << 11,
};

uint64_t* x86_uintr_msr(X86UserInterrupts* u, unsigned index) {
    switch (index) {
    case X86_MSR_UINTR_RR:
        return &u->request;
    case X86_MSR_UINTR_HANDLER:
        return &u->handler;
    case X86_MSR_UINTR_STACKADJUST:
        return &u->stack_adjust;
    case X86_MSR_UINTR_MISC:
        return &u->misc;
    case X86_MSR_UINTR_PD:
        return &u->posted_desc;
    case X86_MSR_UINTR_TT:
        return &u->target_table;
    default:
        abort();
    }
}

bool x86_uintr_msr_valid(const CPUArchState* a, unsigned index, uint64_t value) {
    switch (index) {
    case X86_MSR_UINTR_HANDLER:
    case X86_MSR_UINTR_STACKADJUST:
        return x86_canonicalize(a, value) == value;
    case X86_MSR_UINTR_PD:
        return !(value & 63) && x86_canonicalize(a, value) == value;
    case X86_MSR_UINTR_TT:
        return !(value & 14) && x86_canonicalize(a, value) == value;
    case X86_MSR_UINTR_MISC:
        return !(value >> 40);
    default:
        return true;
    }
}

static unsigned notification_vector(const X86UserInterrupts* u) {
    return (uint8_t)(u->misc >> UINTR_VECTOR_SHIFT);
}

void x86_uintr_xstate(CPUState* cpu, uint64_t addr, bool restore, bool present) {
    static const unsigned fields[] = {
        X86_MSR_UINTR_HANDLER,
        X86_MSR_UINTR_STACKADJUST,
        X86_MSR_UINTR_MISC,
        X86_MSR_UINTR_PD,
        X86_MSR_UINTR_RR,
        X86_MSR_UINTR_TT,
    };
    X86UserInterrupts* u = &cpu_env(cpu)->uintr;
    if (restore) {
        if (notification_vector(u)) {
            x86_fault(cpu, 13, 0);
        }
        X86UserInterrupts loaded = {0};
        if (present) {
            uint64_t values[ARRAY_SIZE(fields)];
            interp_load_words(cpu, addr, values, sizeof(values));
            for (unsigned i = 0; i < ARRAY_SIZE(fields); i++) {
                uint64_t value = values[i];
                if (fields[i] == X86_MSR_UINTR_MISC) {
                    loaded.uif = value >> 63;
                    value &= UINT64_MAX >> 1;
                }
                if (!x86_uintr_msr_valid(cpu_env(cpu), fields[i], value)) {
                    x86_fault(cpu, 13, 0);
                }
                *x86_uintr_msr(&loaded, fields[i]) = value;
            }
        }
        *u = loaded;
    } else {
        for (unsigned i = 0; i < ARRAY_SIZE(fields); i++) {
            uint64_t value = *x86_uintr_msr(u, fields[i]);
            if (fields[i] == X86_MSR_UINTR_MISC) {
                value |= (uint64_t)u->uif << 63;
            }
            cpu_st(cpu, addr + 8 * i, 8, value);
        }
        u->misc &= UINT32_MAX;
    }
}

static void check_uintr(DisasContext* ctx) {
    const CPUArchState* a = cpu_env(ctx->cpu);
    if (!a->long_mode || !x86_has(a, X86_FEAT_UINTR) || !(a->cr[4] & X86_CR4_UINTR) ||
        ctx->lock || ctx->override_op) {
        x86_undefined_instruction(ctx->cpu);
    }
}

static void check_stack(CPUState* cpu, uint64_t addr, unsigned size) {
    uint64_t last = addr + size - 1;
    if (last < addr || x86_canonicalize(cpu_env(cpu), addr) != addr || x86_canonicalize(cpu_env(cpu), last) != last) {
        x86_fault(cpu, 12, 0);
    }
}

void x86_execute_uintr(DisasContext* ctx, unsigned encoding) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    check_uintr(ctx);
    switch (encoding) {
    case 0xec: { /* UIRET */
        uint64_t stack = x86_gpr(a, R_SP);
        check_stack(cpu, stack, 24);
        uint64_t rip = cpu_ld(cpu, stack, 8);
        uint64_t flags = cpu_ld(cpu, stack + 8, 8);
        uint64_t sp = cpu_ld(cpu, stack + 16, 8);
        if (x86_canonicalize(a, rip) != rip) {
            x86_fault(cpu, 13, 0);
        }
        if (x86_shadow_enabled(a)) {
            x86_shadow_pop_return(cpu, rip, 2); /* #CP(FAR-RET/IRET) */
        }
        const uint64_t changed = 0x254dd5;
        x86_set_flags(a, (x86_flags(a) & ~changed) | (flags & changed) | 2);
        a->uintr.uif = flags & 2;
        x86_set_gpr(a, R_SP, sp);
        ctx->ip = rip;
        break;
    }
    case 0xed: /* TESTUI */
        x86_set_cc(a, a->uintr.uif);
        break;
    case 0xee: /* CLUI */
        a->uintr.uif = false;
        break;
    case 0xef: /* STUI */
        a->uintr.uif = true;
        break;
    }
}

void x86_send_uipi(DisasContext* ctx, Operand rm) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    X86UserInterrupts* u = &a->uintr;
    check_uintr(ctx);
    if (!(u->target_table & 1)) {
        x86_undefined_instruction(cpu);
    }
    uint64_t index = reg_read(ctx, rm.reg, 8);
    if (index > (uint32_t)u->misc) {
        x86_fault(cpu, 13, 0);
    }

    uint8_t was_supervisor = a->supervisor_access;
    a->supervisor_access = X86_SUPERVISOR_IMPLICIT;
    uint64_t entry = (u->target_table & ~UINT64_C(15)) + 16 * index;
    uint64_t target = cpu_ld(cpu, entry, 8);
    uint64_t descriptor = cpu_ld(cpu, entry + 8, 8);
    if ((target & ~UINT64_C(0x3f00)) != 1 || (descriptor & 63)) {
        a->supervisor_access = was_supervisor;
        x86_fault(cpu, 13, 0);
    }

    uint64_t control = cpu_ld(cpu, descriptor, 8);
    uint64_t requests = cpu_ld(cpu, descriptor + 8, 8);
    if (control & UINT64_C(0xff00fffc)) {
        a->supervisor_access = was_supervisor;
        x86_fault(cpu, 13, 0);
    }
    bool notify = !(control & (UINTR_ON | UINTR_SN));
    unsigned vector = (target >> 8) & 63;
    x86_probe(cpu, descriptor, 16, true);
    cpu_st(cpu, descriptor, 8, control | (notify ? UINTR_ON : 0));
    cpu_st(cpu, descriptor + 8, 8, requests | (UINT64_C(1) << vector));
    a->supervisor_access = was_supervisor;

    /* This PC has one logical processor, with physical APIC ID zero. */
    unsigned destination = control >> 32;
    if (!(a->apic_base & APIC_EXTENDED)) {
        destination = (destination >> 8) & 255;
    }
    unsigned notification = (uint8_t)(control >> 16);
    if (notify && (a->apic_base & APIC_ENABLED) && !destination && notification >= 16) {
        a->local_ipi[notification / 64] |= UINT64_C(1) << (notification % 64);
    }
}

#ifndef CONFIG_USER_ONLY
static bool user_interrupt_ready(const CPUState* cpu) {
    const CPUArchState* a = cpu_env(cpu);
    return a->uintr.request && a->uintr.uif && (a->cr[4] & X86_CR4_UINTR) && a->long_mode &&
           x86_cpl(a) == 3 && cpu->runtime.icount >= a->uintr_unmask_at;
}

int x86_acknowledge_local_ipi(CPUState* cpu) {
    if (!x86_cpu_accepts_intr(cpu)) {
        return -1;
    }
    uint64_t* pending = cpu_env(cpu)->local_ipi;
    for (int i = 3; i >= 0; i--) {
        if (pending[i]) {
            unsigned bit = 63 - clz64(pending[i]);
            pending[i] &= ~(UINT64_C(1) << bit);
            return i * 64 + bit;
        }
    }
    return -1;
}

bool x86_uintr_notification(CPUState* cpu, unsigned vector) {
    CPUArchState* a = cpu_env(cpu);
    X86UserInterrupts* u = &a->uintr;
    if (!(a->cr[4] & X86_CR4_UINTR) || !(a->efer & (1 << 10)) || vector != notification_vector(u)) {
        return false;
    }
    uint8_t was_supervisor = a->supervisor_access;
    a->supervisor_access = X86_SUPERVISOR_IMPLICIT;
    uint64_t descriptor = u->posted_desc;
    x86_probe(cpu, descriptor, 16, true);
    uint64_t control = cpu_ld(cpu, descriptor, 8);
    uint64_t requests = cpu_ld(cpu, descriptor + 8, 8);
    cpu_st(cpu, descriptor, 8, control & ~(uint64_t)UINTR_ON);
    cpu_st(cpu, descriptor + 8, 8, 0);
    a->supervisor_access = was_supervisor;
    u->request |= requests;
    return true;
}

bool x86_deliver_user_interrupt(CPUState* cpu) {
    if (!user_interrupt_ready(cpu)) {
        return false;
    }
    CPUArchState* a = cpu_env(cpu);
    X86UserInterrupts* u = &a->uintr;
    if (x86_canonicalize(a, u->handler) != u->handler) {
        x86_fault(cpu, 13, 0);
    }
    uint64_t old_sp = x86_gpr(a, R_SP);
    uint64_t sp = ((u->stack_adjust & 1 ? u->stack_adjust : old_sp - u->stack_adjust) & ~UINT64_C(15)) - 32;
    unsigned vector = 63 - clz64(u->request);
    check_stack(cpu, sp, 32);
    x86_probe(cpu, sp, 32, true);
    if (x86_shadow_enabled(a)) {
        x86_shadow_push_return(cpu, cpu_env(cpu)->pc);
    }
    cpu_st(cpu, sp + 24, 8, old_sp);
    cpu_st(cpu, sp + 16, 8, x86_flags(a) | 2);
    cpu_st(cpu, sp + 8, 8, cpu_env(cpu)->pc);
    cpu_st(cpu, sp, 8, vector);
    x86_set_gpr(a, R_SP, sp);
    x86_update_flags(a, TF | (1U << 16), 0); /* Clear TF and RF on entry. */
    a->irq_unmask_at = 0;
    u->request &= ~(UINT64_C(1) << vector);
    u->uif = false;
    cpu_env(cpu)->pc = u->handler;
    x86_ibt_track(a, false, false);
    return true;
}
#endif
