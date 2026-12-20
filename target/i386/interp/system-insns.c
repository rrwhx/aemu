#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "exec/stats.h"
#include "qemu/emu-utils.h"
#include "insns.h"
#include "exec/interp-control.h"
#include "xstate.h"
#ifndef CONFIG_USER_ONLY
#include "hw/intc/apic.h"
#include "hw/core/interp-machine.h"
#endif
#include "linux-user/interp.h"
#include "qemu/bswap.h"
#ifdef CONFIG_USER_ONLY
#include <sched.h>
#ifdef TARGET_I386
#include "linux-user/i386/vm86.h"
#endif
#endif

#ifndef CONFIG_USER_ONLY
void x86_cpu_set_intr(void* opaque, int irq, int level) {
    CPUState* cpu = opaque;
    cpu->runtime.external_irq = level;
}

bool x86_cpu_accepts_intr(const CPUState* cpu) {
    return (x86_flags(cpu_env(cpu)) & (1 << 9)) && cpu->runtime.icount >= cpu_env(cpu)->irq_unmask_at;
}

bool interp_cpu_can_wake(CPUState* cpu) {
    return cpu->runtime.external_irq && x86_cpu_accepts_intr(cpu);
}

bool interp_cpu_deliver_irq(CPUState* cpu) {
    if (interp_cpu_can_wake(cpu) && X86_CPU(cpu)->acknowledge_intr) {
        int vector = X86_CPU(cpu)->acknowledge_intr(X86_CPU(cpu)->intr_controller);
        if (vector >= 0) {
            x86_interrupt(cpu, vector, false, 0);
            return true;
        }
    }
#ifdef TARGET_X86_64
    if (x86_has(cpu_env(cpu), X86_FEAT_UINTR)) {
        int vector = x86_acknowledge_local_ipi(cpu);
        if (vector >= 0 && !x86_uintr_notification(cpu, vector)) {
            x86_interrupt(cpu, vector, false, 0);
            return true;
        }
        return x86_deliver_user_interrupt(cpu);
    }
#endif
    return false;
}
#endif

static bool descriptor_in_table(const CPUArchState* a, uint16_t selector, unsigned size) {
    unsigned limit = selector & 4 ? a->ldt.limit : a->gdt_limit;
    return (selector & ~3U) && (selector & ~7U) + size - 1 <= limit;
}

static uint64_t descriptor_address(const CPUArchState* a, uint16_t selector) {
    uint64_t table = selector & 4 ? a->ldt.base : a->gdt_base;
    return table + (selector & ~7U);
}

static X86Segment decode_segment(uint16_t selector, uint64_t raw) {
    X86Segment seg = {
        .selector = selector,
        .base = ((raw >> 16) & 0xffffff) | ((raw >> 32) & 0xff000000U),
        .attr = ((raw >> 40) & 255) | ((raw >> 40) & 0xf000),
        .limit = (raw & 0xffff) | ((raw >> 32) & 0xf0000),
    };
    if (seg.attr & 0x8000) {
        seg.limit = (seg.limit << 12) | 4095;
    }
    return seg;
}

/* Privileged operations for protected mode and IA-32e mode. */
static X86Segment vm86_segment(uint16_t selector) {
    return (X86Segment){.selector = selector, .base = (uint32_t)selector << 4, .limit = UINT16_MAX, .attr = 0xf3};
}

static X86Segment descriptor(CPUState* cpu, uint16_t selector) {
    CPUArchState* a = cpu_env(cpu);
    X86Segment seg = {.selector = selector};
    if (INTERP_USER_ONLY) {
        unsigned slot = selector >> 3;
        if (selector & 4) {
#ifdef CONFIG_USER_ONLY
            if (cpu->runtime.user.ldt) {
                return decode_segment(selector, le64_to_cpu(cpu->runtime.user.ldt[slot]));
            }
#endif
            return seg;
        }
#ifdef TARGET_I386
        if (slot >= 6 && slot <= 8) {
            seg = a->user_tls[slot - 6];
            seg.selector = selector;
            return seg;
        }
#endif
        switch (slot) {
        case 4:
            seg.attr = 0xc0fb;
            break; /* user32 CS */
        case 5:
            seg.attr = 0xc0f3;
            break; /* user DS */
#ifdef TARGET_X86_64
        case 6:
            seg.attr = 0xa0fb;
            break; /* user64 CS */
#endif
        }
        if (seg.attr) {
            seg.limit = UINT32_MAX;
        }
        return seg;
    }
    if (!(a->cr[0] & 1)) {
        seg.base = (uint32_t)selector << 4;
        seg.limit = 0xffff;
    } else if (selector & ~3U) {
        uint8_t prev = a->supervisor_access;
        a->supervisor_access = X86_SUPERVISOR_IMPLICIT;
        uint64_t address = descriptor_address(a, selector);
        uint64_t raw = cpu_ld(cpu, address, 8);
        seg = decode_segment(selector, raw);
        if ((a->efer & (1 << 10)) && !(seg.attr & 0x10)) {
            seg.base |= cpu_ld(cpu, address + 8, 4) << 32;
        }
        a->supervisor_access = prev;
    }
    return seg;
}

/* Return the descriptor visible to LAR/LSL and VERR/VERW, or attr=0 when
 * the table bounds or privilege check fails. These queries report via ZF. */
X86Segment x86_query_segment(CPUState* cpu, uint16_t sel) {
    CPUArchState* a = cpu_env(cpu);
    X86Segment invalid = {0};
    if (!(sel & ~3U) || (!INTERP_USER_ONLY && !descriptor_in_table(a, sel, 8))) {
        return invalid;
    }
    X86Segment seg = descriptor(cpu, sel);
    unsigned dpl = (seg.attr >> 5) & 3;
    bool conforming = (seg.attr & 0x1c) == 0x1c;
    if (!conforming && (dpl < x86_cpl(a) || dpl < (sel & 3))) {
        return invalid;
    }
    return seg;
}

void x86_require_cpl0(CPUState* cpu) {
    if (INTERP_USER_ONLY || x86_cpl(cpu_env(cpu))) {
        x86_fault(cpu, 13, 0);
    }
}

_Noreturn void x86_undefined_instruction(CPUState* cpu) {
    x86_fault(cpu, 6, 0);
}

/* Unprivileged tasks need a clear bit for every accessed port in the TSS. */
void x86_check_port_access(CPUState* cpu, unsigned port, unsigned size) {
    CPUArchState* a = cpu_env(cpu);
    unsigned cpl = x86_cpl(a);
    if (!INTERP_USER_ONLY && cpl <= ((x86_flags(a) >> 12) & 3)) {
        return;
    }
    if (!INTERP_USER_ONLY && a->tr.limit >= 0x67 && port + size <= 0x10000) {
        a->supervisor_access = X86_SUPERVISOR_IMPLICIT;
        unsigned off = cpu_ld(cpu, a->tr.base + 0x66, 2) + (port >> 3);
        unsigned n = ((port & 7) + size > 8) ? 2 : 1;
        if (off + n - 1 <= a->tr.limit) {
            unsigned bitmap = cpu_ld(cpu, a->tr.base + off, n);
            a->supervisor_access = X86_SUPERVISOR_DEFAULT;
            if (!((bitmap >> (port & 7)) & ((1U << size) - 1))) {
                return;
            }
        }
        a->supervisor_access = X86_SUPERVISOR_DEFAULT;
    }
    x86_require_cpl0(cpu);
}

static void set_segment(CPUArchState* a, unsigned nr, X86Segment seg) {
    a->seg[nr] = seg;
    if (nr == S_CS) {
        a->long_mode = (a->efer & (1 << 10)) && (seg.attr & 0x2000);
    } else if (nr == S_FS) {
        a->fs_base = seg.base;
    } else if (nr == S_GS) {
        a->gs_base = seg.base;
    }
}

void x86_set_segment(CPUState* cpu, unsigned nr, uint16_t selector) {
    if (nr >= 6) {
        cpu_fault(cpu, "invalid segment register %u", nr);
    }
    set_segment(cpu_env(cpu), nr, (x86_flags(cpu_env(cpu)) & X86_EFLAGS_VM) ? vm86_segment(selector) : descriptor(cpu, selector));
}

void x86_load_far_pointer(DisasContext* d, Operand rm, unsigned segment) {
    if (!rm.mem || d->lock) {
        x86_undefined_instruction(d->cpu);
    }
    uint64_t address = x86_operand_address(d, rm);
    unsigned width = d->op_size;
    uint64_t offset = cpu_ld(d->cpu, address, width);
    uint16_t selector = cpu_ld(d->cpu, address + width, 2);

    x86_load_data_segment(d, segment, selector);
    reg_write(d, reg_field(d, rm), width, offset);
}

void x86_load_data_segment(DisasContext* d, unsigned nr, uint16_t sel) {
    CPUState* cpu = d->cpu;
    CPUArchState* a = cpu_env(cpu);
    unsigned fault = 0;
    if (nr >= 6 || nr == S_CS) {
        fault = 6;
    } else if (x86_flags(a) & X86_EFLAGS_VM) {
        /* All real-mode segment values are legal in v8086 mode. */
    } else if (!(sel & ~3U)) {
        if (nr == S_SS && (!a->long_mode || x86_cpl(a))) {
            fault = 13;
        }
    } else if (INTERP_USER_ONLY || (a->cr[0] & 1)) {
        X86Segment s = x86_query_segment(cpu, sel);
        unsigned cpl = x86_cpl(a), type = s.attr & 15;
        if (!(s.attr & 16) || ((type & 8) && !(type & 2)) ||
            (nr == S_SS && (((s.attr >> 5) & 3) != cpl ||
                            (sel & 3) != cpl || (type & 10) != 2))) {
            fault = 13;
        } else if (!(s.attr & 128)) {
            fault = nr == S_SS ? 12 : 11;
        }
    }
    if (fault) {
        x86_fault(cpu, fault, sel & ~3U);
    }
    x86_set_segment(cpu, nr, sel);
    if (nr == S_SS) {
        d->single_step = false;
        a->irq_unmask_at = exec_icount_after(cpu->runtime.icount, 2);
#ifdef TARGET_X86_64
        a->uintr_unmask_at = a->irq_unmask_at;
#endif
    }
}

static X86Segment control_segment(CPUState* cpu, uint16_t sel, bool returning) {
    CPUArchState* a = cpu_env(cpu);
    if (x86_flags(a) & X86_EFLAGS_VM) {
        return vm86_segment(sel);
    }
    if (!(a->cr[0] & 1)) {
        return descriptor(cpu, sel);
    }
    unsigned cpl = x86_cpl(a), rpl = sel & 3;
    unsigned target_cpl = returning ? rpl : cpl;
    if (!(sel & ~3U) || (!INTERP_USER_ONLY && !descriptor_in_table(a, sel, 8)) ||
        (returning && rpl < cpl)) {
        x86_fault(cpu, 13, sel & ~3U);
    }
    X86Segment cs = descriptor(cpu, sel);
    unsigned dpl = (cs.attr >> 5) & 3;
    bool conforming = cs.attr & 4;
    if ((cs.attr & 0x18) != 0x18 ||
        (conforming ? dpl > target_cpl : dpl != target_cpl || (!returning && rpl > cpl))) {
        x86_fault(cpu, 13, sel & ~3U);
    }
    if (!(cs.attr & 0x80)) {
        x86_fault(cpu, 11, sel & ~3U);
    }
    cs.selector = (sel & ~3U) | target_cpl;
    return cs;
}

static X86Segment stack_segment(CPUState* cpu, uint16_t selector, unsigned cpl, unsigned fault) {
    if (!descriptor_in_table(cpu_env(cpu), selector, 8) || (selector & 3) != cpl) {
        x86_fault(cpu, fault, selector & ~3U);
    }
    X86Segment ss = descriptor(cpu, selector);
    if ((ss.attr & 0x7a) != (0x12 | (cpl << 5))) {
        x86_fault(cpu, fault, selector & ~3U);
    }
    if (!(ss.attr & 0x80)) {
        x86_fault(cpu, 12, selector & ~3U);
    }
    return ss;
}

static uint64_t call_gate_stack_address(CPUState* cpu, X86Segment ss, uint64_t offset, unsigned width) {
    unsigned address_size = ss.attr & 0x4000 ? 4 : 2;
    offset &= mask(address_size);
    uint64_t end = offset + width - 1;
    bool expand_down = ss.attr & 4;
    if (end > mask(address_size) || (expand_down ? offset <= ss.limit : end > ss.limit)) {
        x86_fault(cpu, 12, 0);
    }
    return (uint32_t)(ss.base + offset);
}

static uint64_t call_gate_frame(DisasContext* d, uint64_t gate, unsigned width,
                                unsigned cpl, bool long64, X86Segment* ss) {
    CPUState* cpu = d->cpu;
    CPUArchState* a = cpu_env(cpu);
    uint8_t supervisor = a->supervisor_access;
    bool switch_stack = x86_cpl(a) != cpl;
    uint64_t stack = x86_gpr(a, R_SP);
    uint64_t frame[35] = {d->ip, a->seg[S_CS].selector};
    unsigned count = 2;
    if (switch_stack) {
        unsigned parameters = long64 ? 0 : (gate >> 32) & 31;
        for (unsigned i = 0; i < parameters; i++) {
            uint64_t address = call_gate_stack_address(cpu, *ss, stack + i * width, width);
            frame[count++] = cpu_ld(cpu, address, width);
        }
        frame[count++] = stack;
        frame[count++] = ss->selector;

        unsigned tss_width = long64 ? 8 : (a->tr.attr & 8 ? 4 : 2);
        unsigned slot = (tss_width == 2 ? 2 : 4) + (tss_width == 8 ? 8 : 2 * tss_width) * cpl;
        if (slot + tss_width + (long64 ? 0 : 2) - 1 > a->tr.limit) {
            x86_fault(cpu, 10, a->tr.selector & ~3U);
        }
        a->supervisor_access = X86_SUPERVISOR_IMPLICIT;
        stack = cpu_ld(cpu, a->tr.base + slot, tss_width);
        if (long64) {
            *ss = (X86Segment){.selector = cpl};
        } else {
            uint16_t selector = cpu_ld(cpu, a->tr.base + slot + tss_width, 2);
            *ss = stack_segment(cpu, selector, cpl, 10);
        }
    }

    a->supervisor_access = cpl < 3 ? X86_SUPERVISOR_STACK : X86_SUPERVISOR_DEFAULT;
    uint64_t next = stack - count * width;
    if (long64) {
        interp_store_words(cpu, next, frame, count * width);
    } else {
        uint64_t addresses[ARRAY_SIZE(frame)];
        for (unsigned i = 0; i < count; i++) {
            addresses[i] = call_gate_stack_address(cpu, *ss, next + i * width, width);
            x86_probe(cpu, addresses[i], width, true);
        }
        for (unsigned i = 0; i < count; i++) {
            cpu_st(cpu, addresses[i], width, frame[i]);
        }
        uint64_t stack_mask = ss->attr & 0x4000 ? UINT32_MAX : UINT16_MAX;
        next = (stack & ~stack_mask) | (next & stack_mask);
    }
    a->supervisor_access = supervisor;
    return next;
}

static bool x86_far_gate(DisasContext* d, uint16_t selector, bool call) {
    CPUState* cpu = d->cpu;
    CPUArchState* a = cpu_env(cpu);
    bool long64 = a->efer & (1 << 10);
    if (INTERP_USER_ONLY || !(a->cr[0] & 1) || (x86_flags(a) & X86_EFLAGS_VM) ||
        !descriptor_in_table(a, selector, 8)) {
        return false;
    }
    uint8_t supervisor = a->supervisor_access;
    a->supervisor_access = X86_SUPERVISOR_IMPLICIT;
    uint64_t address = descriptor_address(a, selector);
    uint64_t gate = cpu_ld(cpu, address, 8);
    a->supervisor_access = supervisor;
    unsigned type = (gate >> 40) & 31;
    if (type != 12 && (long64 || type != 4)) {
        return false;
    }
    unsigned old_cpl = x86_cpl(a), gate_dpl = (gate >> 45) & 3;
    if (gate_dpl < MAX(old_cpl, selector & 3) ||
        (long64 && !descriptor_in_table(a, selector, 16))) {
        x86_fault(cpu, 13, selector & ~3U);
    }
    if (!(gate & (UINT64_C(1) << 47))) {
        x86_fault(cpu, 11, selector & ~3U);
    }
    uint16_t cs_selector = gate >> 16;
    if (!descriptor_in_table(a, cs_selector, 8)) {
        x86_fault(cpu, 13, cs_selector & ~3U);
    }
    X86Segment cs = descriptor(cpu, cs_selector);
    unsigned dpl = (cs.attr >> 5) & 3;
    if ((cs.attr & 0x18) != 0x18 || dpl > old_cpl || (long64 && (cs.attr & 0x6000) != 0x2000)) {
        x86_fault(cpu, 13, cs_selector & ~3U);
    }
    unsigned cpl = cs.attr & 4 ? old_cpl : dpl;
    if (!call && old_cpl != cpl) {
        x86_fault(cpu, 13, cs_selector & ~3U);
    }
    if (!(cs.attr & 0x80)) {
        x86_fault(cpu, 11, cs_selector & ~3U);
    }
    cs.selector = (cs_selector & ~3U) | cpl;
    uint64_t ip = gate & 0xffff;
    if (type == 12) {
        ip |= (gate >> 32) & 0xffff0000;
    }
    if (long64) {
        a->supervisor_access = X86_SUPERVISOR_IMPLICIT;
        uint64_t high = cpu_ld(cpu, address + 8, 8);
        a->supervisor_access = supervisor;
        ip |= high << 32;
        if (high & (UINT64_C(31) << 40)) {
            x86_fault(cpu, 13, selector & ~3U);
        }
        if (x86_canonicalize(a, ip) != ip) {
            x86_fault(cpu, 13, 0);
        }
    } else if (ip > cs.limit) {
        x86_fault(cpu, 13, 0);
    }
    if (call) {
        unsigned width = long64 ? 8 : type == 12 ? 4
                                                 : 2;
        X86Segment ss = a->seg[S_SS];
        uint64_t stack = call_gate_frame(d, gate, width, cpl, long64, &ss);
        if (a->cr[4] & X86_CR4_CET) {
            x86_shadow_enter(cpu, cpl, long64, 0, d->ip & mask(width));
        }
        set_segment(a, S_SS, ss);
        x86_set_gpr(a, R_SP, stack);
    }
    set_segment(a, S_CS, cs);
    d->ip = ip;
    x86_ibt_track(a, true, false);
    return true;
}

void x86_far_jump(DisasContext* d, uint16_t selector, uint64_t ip) {
    if (x86_far_gate(d, selector, false)) {
        return;
    }
    CPUArchState* a = cpu_env(d->cpu);
    X86Segment cs = control_segment(d->cpu, selector, false);
    bool long64 = (a->efer & (1 << 10)) && (cs.attr & 0x2000);
    if (long64 ? x86_canonicalize(a, ip) != ip : ip > cs.limit) {
        x86_fault(d->cpu, 13, 0);
    }
    if (x86_shadow_enabled(a) && !long64 && a->ssp > UINT32_MAX) {
        x86_fault(d->cpu, 13, 0);
    }
    set_segment(a, S_CS, cs);
    d->ip = ip;
    x86_ibt_track(a, false, false);
}

void x86_far_call(DisasContext* d, uint16_t selector, uint64_t ip, unsigned width) {
    CPUState* cpu = d->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (x86_far_gate(d, selector, true)) {
        return;
    }
    X86Segment cs = control_segment(cpu, selector, false);
    bool long64 = (a->efer & (1 << 10)) && (cs.attr & 0x2000);
    if (long64 ? x86_canonicalize(a, ip) != ip : ip > cs.limit) {
        x86_fault(cpu, 13, 0);
    }
    cpu_st(cpu, x86_stack_address(a, -(int64_t)width), width, a->seg[S_CS].selector);
    cpu_st(cpu, x86_stack_address(a, -2 * (int64_t)width), width, d->ip & mask(width));
    if (a->cr[4] & X86_CR4_CET) {
        x86_shadow_enter(cpu, cs.selector & 3, long64, 0, d->ip & mask(width));
    }
    x86_advance_stack(a, -2 * (int64_t)width);
    set_segment(a, S_CS, cs);
    d->ip = ip;
    x86_ibt_track(a, false, false);
}

void x86_far_return(DisasContext* d, unsigned width, unsigned adjustment) {
    CPUState* cpu = d->cpu;
    CPUArchState* a = cpu_env(cpu);
    uint64_t ip = cpu_ld(cpu, x86_stack_address(a, 0), width);
    uint16_t selector = cpu_ld(cpu, x86_stack_address(a, width), width);
    X86Segment cs = control_segment(cpu, selector, true);
    bool outer = (selector & 3) > x86_cpl(a);
    bool long64 = (a->efer & (1 << 10)) && (cs.attr & 0x2000);
    if (long64 ? x86_canonicalize(a, ip) != ip : ip > cs.limit) {
        x86_fault(cpu, 13, 0);
    }
    uint64_t sp = 0;
    X86Segment ss;
    if (outer) {
        sp = cpu_ld(cpu, x86_stack_address(a, 2 * width + adjustment), width);
        uint16_t sel = cpu_ld(cpu, x86_stack_address(a, 3 * width + adjustment), width);
        ss = stack_segment(cpu, sel, selector & 3, 13);
    }
    if (a->cr[4] & X86_CR4_CET) {
        x86_shadow_leave(cpu, cs, ip, false);
    }
    if (outer) {
        set_segment(a, S_SS, ss);
        x86_set_gpr(a, R_SP, sp);
    } else {
        x86_advance_stack(a, 2 * width);
    }
    set_segment(a, S_CS, cs);
    x86_advance_stack(a, adjustment);
    d->ip = ip;
}

static uint64_t x86_interrupt_target(CPUState* cpu, unsigned vector, bool has_error,
                                     uint32_t error_code, uint64_t return_ip) {
    qemu_log_mask(CPU_LOG_INT, "interrupt vector=%u pc=0x%" PRIx64 " CPL%u error=0x%x"
                               " cr2=0x%" PRIx64 "\n",
                  vector, cpu_env(cpu)->pc, x86_cpl(cpu_env(cpu)),
                  error_code, cpu_env(cpu)->cr[2]);
    if (vector == 6 && qemu_loglevel_mask(LOG_UNIMP | LOG_GUEST_ERROR)) {
        uint64_t address = x86_code_address(cpu_env(cpu), cpu_env(cpu)->pc);
        /* Inspect mapped bytes without another instruction fetch or an MMIO read. */
        qemu_log("#UD pc=0x%" PRIx64 " bytes:", cpu_env(cpu)->pc);
        for (unsigned i = 0; i < X86_MAX_INSN_BYTES && address <= UINT64_MAX - i; i++) {
            uint8_t byte;
            if (!interp_read_virtual(cpu, address + i, &byte, 1)) {
                break;
            }
            qemu_log(" %02x", byte);
        }
        qemu_log("\n");
    }
#ifndef CONFIG_USER_ONLY
    if (interp_is_core(cpu)) {
        bool page_fault = vector == 14;
        interp_commit_pc(cpu, return_ip);
        cpu_env(cpu)->supervisor_access = X86_SUPERVISOR_DEFAULT;
        interp_core_trap(cpu, vector, page_fault, cpu_env(cpu)->cr[2]);
    }
#endif
    CPUArchState* a = cpu_env(cpu);
    if (INTERP_USER_ONLY) {
        interp_commit_pc(cpu, return_ip);
#if defined(CONFIG_USER_ONLY) && defined(TARGET_I386)
        if ((x86_flags(a) & X86_EFLAGS_VM) && linux_user_vm86_trap(cpu, vector)) {
            return cpu_env(cpu)->pc;
        }
#endif
        int sig;
        switch (vector) {
        case 0:
        case 16:
        case 19:
            sig = SIGFPE;
            break;
        case 1:
        case 3:
            sig = SIGTRAP;
            break;
        case 6:
            sig = SIGILL;
            break;
#if defined(CONFIG_USER_ONLY) && defined(TARGET_X86_64)
        case 7:
            sig = a->xfd_err ? SIGILL : SIGSEGV;
            a->xfd_err = 0;
            break;
#endif
        case 11:
        case 12:
        case 17:
            sig = SIGBUS;
            break;
        default:
            sig = SIGSEGV;
            break;
        }
#ifdef CONFIG_USER_ONLY
        LinuxUserFault fault = {.trap = vector, .error = error_code, .code = SI_KERNEL};
        if (vector == 21) {
            fault.code = 10; /* Linux SEGV_CPERR. */
        }
        if (vector == 0 || vector == 1 || vector == 6 || vector == 17) {
            fault.address = cpu_env(cpu)->pc;
            if (vector == 1) {
                fault.code = (a->dr[6] & X86_DR6_SINGLE_STEP) ? TRAP_TRACE : TRAP_BRKPT;
            } else {
                fault.code = vector == 0 ? FPE_INTDIV : vector == 6 ? ILL_ILLOPN
                                                                    : BUS_ADRALN;
            }
        } else if (vector == 16 || vector == 19) {
            unsigned pending = vector == 16 ? a->fsw & ~a->fcw : a->mxcsr & ~(a->mxcsr >> 7);
            fault.address = cpu_env(cpu)->pc;
            fault.code = pending & 1 ? FPE_FLTINV : pending & 4 ? FPE_FLTDIV
                                                : pending & 8   ? FPE_FLTOVF
                                                : pending & 18  ? FPE_FLTUND
                                                : pending & 32  ? FPE_FLTRES
                                                                : FPE_FLTINV;
        }
        cpu_user_fault(cpu, sig, fault);
#else
        cpu_user_signal(cpu, sig);
#endif
    }
    a->irq_unmask_at = 0;
#ifdef TARGET_X86_64
    a->uintr_unmask_at = 0;
#endif
    bool lm = a->efer & (1 << 10);
    /* The page walker can raise #GP or #PF during IDT and stack accesses. */
    if (a->fault_in_delivery == 8 + 1) {
        cpu_fault(cpu, "triple fault during double-fault delivery");
    }
    if ((a->fault_in_delivery == 14 + 1 && (vector == 14 || vector == 13)) ||
        (a->fault_in_delivery == 13 + 1 && vector == 13)) {
        vector = 8;
        has_error = true;
        error_code = 0;
    }
    a->fault_in_delivery = has_error ? vector + 1 : 0;
    a->supervisor_access = X86_SUPERVISOR_IMPLICIT;
    unsigned entry_size = lm ? 16 : 8;
    uint64_t entry = a->idt_base + vector * entry_size;
    if (vector * entry_size + entry_size - 1 > a->idt_limit) {
        cpu_fault(cpu, "interrupt %u exceeds IDT limit", vector);
    }
    uint64_t gate = cpu_ld(cpu, entry, 8);
    uint16_t cs = gate >> 16;
    unsigned type = (gate >> 40) & 15;
    if (!(gate & (1ULL << 47)) || (type != 14 && type != 15)) {
        cpu_fault(cpu, "unhandled interrupt %u (IDT gate %#llx)", vector,
                  (unsigned long long)gate);
    }
    uint64_t target = (gate & 65535) | ((gate >> 32) & 0xffff0000U);
    unsigned ist = (gate >> 32) & 7;
    uint64_t sp = x86_gpr(a, R_SP);
    uint16_t ss = a->seg[S_SS].selector;
    unsigned old_cpl = x86_cpl(a);
    bool vm86 = x86_flags(a) & X86_EFLAGS_VM;
    uint64_t saved_flags = x86_flags(a);
    bool switch_cpl = old_cpl > (cs & 3);
    if (lm) {
        target |= cpu_ld(cpu, entry + 8, 4) << 32;
        uint64_t stack = sp;
        if (ist) {
            stack = cpu_ld(cpu, a->tr.base + 36 + 8 * (ist - 1), 8);
        } else if (switch_cpl) {
            stack = cpu_ld(cpu, a->tr.base + 4 + 8 * (cs & 3), 8);
        }
        uint64_t frame[] = {error_code, return_ip, a->seg[S_CS].selector, x86_flags(a), sp, ss};
        unsigned size = sizeof(frame) - (has_error ? 0 : sizeof(frame[0]));
        stack = (stack & ~UINT64_C(15)) - size;
        a->supervisor_access = (cs & 3) < 3 ? X86_SUPERVISOR_STACK : X86_SUPERVISOR_DEFAULT;
        interp_store_words(cpu, stack, frame + !has_error, size);
        if (a->cr[4] & X86_CR4_CET) {
            x86_shadow_enter(cpu, cs & 3, true, ist, return_ip);
        }
        x86_set_gpr(a, R_SP, stack);
    } else {
        if (switch_cpl) {
            uint64_t slot = a->tr.base + 4 + 8 * (cs & 3);
            uint32_t new_sp = cpu_ld(cpu, slot, 4);
            uint16_t new_ss = cpu_ld(cpu, slot + 4, 2);
            X86Segment stack = descriptor(cpu, new_ss);
            set_segment(a, S_SS, stack);
            a->supervisor_access = X86_SUPERVISOR_STACK;
            x86_set_gpr(a, R_SP, new_sp);
            if (vm86) {
                x86_push(cpu, a->seg[S_GS].selector, 4);
                x86_push(cpu, a->seg[S_FS].selector, 4);
                x86_push(cpu, a->seg[S_DS].selector, 4);
                x86_push(cpu, a->seg[S_ES].selector, 4);
                set_segment(a, S_GS, (X86Segment){0});
                set_segment(a, S_FS, (X86Segment){0});
                set_segment(a, S_DS, (X86Segment){0});
                set_segment(a, S_ES, (X86Segment){0});
            }
            x86_push(cpu, ss, 4);
            x86_push(cpu, sp, 4);
        } else {
            a->supervisor_access = X86_SUPERVISOR_DEFAULT;
        }
        x86_push(cpu, saved_flags, 4);
        x86_push(cpu, a->seg[S_CS].selector, 4);
        x86_push(cpu, return_ip, 4);
        if (has_error) {
            x86_push(cpu, error_code, 4);
        }
        if (a->cr[4] & X86_CR4_CET) {
            x86_shadow_enter(cpu, cs & 3, false, 0, return_ip);
        }
    }
    x86_update_flags(a, X86_EFLAGS_VM | (1U << 16) | (1U << 14), 0);
    x86_set_segment(cpu, S_CS, cs);
    x86_ibt_track(a, false, false);
    a->fault_in_delivery = 0;
    a->supervisor_access = X86_SUPERVISOR_DEFAULT;
    x86_update_flags(a, TF | (type == 14 ? IF : 0), 0);
    cpu->runtime.halted = false;
    return target;
}

void x86_interrupt(CPUState* cpu, unsigned vector, bool has_error, uint32_t error_code) {
    interp_commit_pc(cpu, x86_interrupt_target(cpu, vector, has_error, error_code, cpu_env(cpu)->pc));
}

uint64_t x86_software_interrupt(CPUState* cpu, unsigned vector, uint64_t return_ip) {
    if (vector == 0x80) {
        INTERP_COUNT(cpu, syscalls);
    }
    uint64_t target = x86_interrupt_target(cpu, vector, false, 0, return_ip);
    INTERP_COUNT(cpu, exceptions);
    return target;
}

void x86_iret(DisasContext* d) {
    CPUState* cpu = d->cpu;
    CPUArchState* a = cpu_env(cpu);
    unsigned n = d->op_size, old_cpl = x86_cpl(a);
    bool vm86 = x86_flags(a) & X86_EFLAGS_VM;
    if (vm86 && (x86_flags(a) & 0x3000) != 0x3000) {
        x86_fault(cpu, 13, 0);
    }
    uint64_t ip = cpu_ld(cpu, x86_stack_address(a, 0), n);
    uint16_t selector = cpu_ld(cpu, x86_stack_address(a, n), n);
    uint64_t flags = cpu_ld(cpu, x86_stack_address(a, 2 * n), n);
    if (vm86) {
        if (ip > UINT16_MAX) {
            x86_fault(cpu, 13, 0);
        }
        uint32_t change = n == 2 ? 0x4dd5 : 0x244dd5;
        x86_set_flags(a, (x86_flags(a) & ~change) | (flags & change) | 2);
        x86_advance_stack(a, 3 * n);
        set_segment(a, S_CS, vm86_segment(selector));
        d->ip = ip;
        return;
    }
    if (n == 4 && !old_cpl && !(a->efer & (1U << 10)) && (flags & X86_EFLAGS_VM)) {
        uint32_t sp = cpu_ld(cpu, x86_stack_address(a, 12), 4);
        static const unsigned order[] = {S_SS, S_ES, S_DS, S_FS, S_GS};
        X86Segment segments[5];
        for (unsigned i = 0; i < 5; i++) {
            segments[i] = vm86_segment(cpu_ld(cpu, x86_stack_address(a, 16 + 4 * i), 4));
        }
        for (unsigned i = 0; i < 5; i++) {
            set_segment(a, order[i], segments[i]);
        }
        set_segment(a, S_CS, vm86_segment(selector));
        x86_set_flags(a, (flags & 0x3f7fd5) | 2);
        x86_set_gpr(a, R_SP, sp);
        d->ip = (uint16_t)ip;
        return;
    }
    flags &= ~X86_EFLAGS_VM;
    bool switch_stack = (selector & 3) > old_cpl || n == 8;
    X86Segment cs = control_segment(cpu, selector, true), ss;
    uint64_t sp;
    if (switch_stack) {
        sp = cpu_ld(cpu, x86_stack_address(a, 3 * n), n);
        uint16_t sel = cpu_ld(cpu, x86_stack_address(a, 4 * n), n);
        ss = descriptor(cpu, sel);
    }
    if (a->cr[4] & X86_CR4_CET) {
        x86_shadow_leave(cpu, cs, ip, true);
    }
    if (switch_stack) {
        set_segment(a, S_SS, ss);
        x86_set_gpr(a, R_SP, sp);
    } else {
        x86_advance_stack(a, 3 * n);
    }
    set_segment(a, S_CS, cs);
    d->ip = ip;
    if (old_cpl) {
        unsigned keep = 3U << 12; /* IOPL can only be changed at CPL0. */
        if (old_cpl > ((x86_flags(a) >> 12) & 3)) {
            keep |= IF;
        }
        flags = (flags & ~keep) | (x86_flags(a) & keep);
    }
    x86_set_flags(a, flags | 2);
}

void x86_read_tsc(CPUState* cpu) {
    CPUArchState* a = cpu_env(cpu);
    if ((a->cr[4] & (1U << 2)) && x86_cpl(a)) {
        x86_fault(cpu, 13, 0);
    }
    uint64_t cycles = interp_clock_read(cpu);
    x86_set_edx_eax(a, cycles);
}

void x86_execute_sysenter(DisasContext* ctx, bool exiting) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    uint16_t cs = a->sysenter_cs & 0xfffc;
    if (ctx->lock) {
        x86_undefined_instruction(cpu);
    }
    if (!(a->cr[0] & 1) || !cs || (exiting && x86_cpl(a))) {
        x86_fault(cpu, 13, 0);
    }
    ctx->single_step = false;
    if (!exiting) {
        INTERP_COUNT(cpu, syscalls);
    }
    bool wide = (a->efer & (1 << 10)) && (!exiting || (ctx->rex & 8));
    uint64_t ip = exiting ? x86_gpr(a, R_DX) : a->sysenter_eip;
    uint64_t sp = exiting ? x86_gpr(a, R_CX) : a->sysenter_esp;
    if (wide && (x86_canonicalize(a, ip) != ip || x86_canonicalize(a, sp) != sp)) {
        x86_fault(cpu, 13, 0);
    }
    unsigned dpl = exiting ? 3 : 0;
    if (exiting) {
        cs += wide ? 32 : 16;
    } else {
        x86_shadow_switch_syscall(a);
        x86_update_flags(a, IF | (1U << 16) | (1U << 17), 0); /* Clear IF, RF and VM. */
    }
    a->seg[S_CS] = (X86Segment){
        .selector = cs | dpl,
        .limit = UINT32_MAX,
        .attr = (wide ? 0xa09b : 0xc09b) | (dpl << 5),
    };
    a->seg[S_SS] = (X86Segment){
        .selector = (cs + 8) | dpl,
        .limit = UINT32_MAX,
        .attr = 0xc093 | (dpl << 5),
    };
    a->long_mode = wide;
    x86_set_gpr(a, R_SP, wide ? sp : (uint32_t)sp);
    ctx->ip = wide ? ip : (uint32_t)ip;
    if (exiting) {
        if (x86_shadow_enabled(a)) {
            a->ssp = a->pl_ssp[3];
        }
    } else {
        x86_ibt_track(a, false, false);
    }
}

uint32_t x86_tsc_aux(const CPUArchState* a) {
#ifdef CONFIG_USER_ONLY
    unsigned cpu, node;
    if (getcpu(&cpu, &node) == 0) {
        return (node << 12) | (cpu & 0xfff);
    }
#endif
    return a->tsc_aux;
}

static uint64_t* x86_msr(CPUArchState* a, uint32_t index) {
    switch (index) {
    case 0x1b:
        return &a->apic_base;
    case 0xe1:
        return x86_has(a, X86_FEAT_WAITPKG) ? &a->umwait_control : NULL;
    case 0x174:
        return &a->sysenter_cs;
    case 0x175:
        return &a->sysenter_esp;
    case 0x176:
        return &a->sysenter_eip;
#ifdef TARGET_X86_64
    case X86_MSR_XFD:
        return x86_xfd_supported(a) ? &a->xfd : NULL;
    case X86_MSR_XFD_ERR:
        return x86_xfd_supported(a) ? &a->xfd_err : NULL;
    case X86_MSR_USER_MSR_CTL:
        return x86_has(a, X86_FEAT_USER_MSR) ? &a->user_msr_ctl : NULL;
    case X86_MSR_UARCH_MISC_CTL:
        return x86_has(a, X86_FEAT_USER_MSR) ? &a->uarch_misc_ctl : NULL;
    case X86_MSR_XSS:
        return x86_has_xsaves(a) ? &a->xss : NULL;
    case X86_MSR_U_CET:
        return x86_has_cet(a) ? &a->cet_control[1] : NULL;
    case X86_MSR_S_CET:
        return x86_has_cet(a) ? &a->cet_control[0] : NULL;
    case X86_MSR_PL0_SSP ... X86_MSR_PL3_SSP:
        return x86_has(a, X86_FEAT_CET_SHSTK) ? &a->pl_ssp[index - X86_MSR_PL0_SSP] : NULL;
    case X86_MSR_INTERRUPT_SSP_TABLE:
        return x86_has(a, X86_FEAT_CET_SHSTK) ? &a->interrupt_ssp_table : NULL;
    case X86_MSR_UINTR_RR ... X86_MSR_UINTR_TT:
        return x86_has(a, X86_FEAT_UINTR) ? x86_uintr_msr(&a->uintr, index) : NULL;
#endif
    case X86_MSR_PAT:
        return &a->pat;
    case X86_MSR_BNDCFGS:
        return x86_has(a, X86_FEAT_MPX) ? &a->bndcfgs : NULL;
    case 0xc0000080:
        return &a->efer;
    case 0xc0000081:
        return &a->star;
    case 0xc0000082:
        return &a->lstar;
    case 0xc0000083:
        return &a->cstar;
    case 0xc0000084:
        return &a->sfmask;
    case 0xc0000100:
        return &a->fs_base;
    case 0xc0000101:
        return &a->gs_base;
    case 0xc0000102:
        return &a->kernel_gs_base;
    case X86_MSR_TSC_AUX:
        return x86_has_tsc_aux(a) ? &a->tsc_aux : NULL;
    default:
        return NULL;
    }
}

static bool x86_fault_on_unknown_msr(uint32_t index) {
    switch (index) {
    case X86_MSR_TSC_AUX:
    case X86_MSR_BNDCFGS:
#ifdef TARGET_X86_64
    case X86_MSR_XFD:
    case X86_MSR_XFD_ERR:
    case X86_MSR_USER_MSR_CTL:
    case X86_MSR_ARCH_CAPABILITIES:
    case X86_MSR_UARCH_MISC_CTL:
    case X86_MSR_XSS:
    case X86_MSR_U_CET:
    case X86_MSR_S_CET:
    case X86_MSR_PL0_SSP ... X86_MSR_PL3_SSP:
    case X86_MSR_INTERRUPT_SSP_TABLE:
    case X86_MSR_UINTR_RR ... X86_MSR_UINTR_TT:
#endif
        return true;
    default:
        return false;
    }
}

uint64_t x86_read_msr(CPUState* cpu, uint32_t index, bool require_supported) {
    CPUArchState* a = cpu_env(cpu);
    const uint64_t* value = x86_msr(a, index);
    if (value) {
        return *value;
    }
    if (index == 0x10) { /* IA32_TSC */
        return interp_clock_read(cpu);
    }
#ifdef TARGET_X86_64
    if (index == X86_MSR_ARCH_CAPABILITIES && x86_has(a, X86_FEAT_USER_MSR)) {
        return 1U << 12; /* DOITM */
    }
#endif
    if (require_supported || x86_fault_on_unknown_msr(index)) {
        x86_fault(cpu, 13, 0);
    }
    return 0;
}

void x86_write_msr(CPUState* cpu, uint32_t index, uint64_t value) {
    CPUArchState* a = cpu_env(cpu);
    uint64_t* slot = x86_msr(a, index);
    if (!slot) {
        if (x86_fault_on_unknown_msr(index)) {
            x86_fault(cpu, 13, 0);
        }
        return;
    }
#ifndef CONFIG_USER_ONLY
    if (index == X86_MSR_PAT) {
        /* Check all eight memory types before changing any entry. AEMU
         * completes accesses synchronously and has no CPU cache model. */
        for (unsigned i = 0; i < 8; i++) {
            uint8_t type = value >> (i * 8);
            if (type > 7 || type == 2 || type == 3) {
                x86_fault(cpu, 13, 0);
            }
        }
    }
    if (slot == &a->apic_base && a->apic) {
        /* This board exposes a fixed xAPIC page, without x2APIC. */
        if ((value & ~(uint64_t)(APIC_MSR_ENABLE | APIC_MSR_BSP)) != LAPIC_BASE) {
            x86_fault(cpu, 13, 0);
        }
        value |= APIC_MSR_BSP;
        apic_set_enabled(a->apic, value & APIC_MSR_ENABLE);
    }
#endif
    if ((slot == &a->umwait_control && (value & UINT64_C(0xffffffff00000002))) ||
        (slot == &a->tsc_aux && value > UINT32_MAX) ||
        (slot == &a->bndcfgs && ((value & 0xffc) || x86_canonicalize(a, value) != value))) {
        x86_fault(cpu, 13, 0);
    }
#ifdef TARGET_X86_64
    if (((index == X86_MSR_XFD || index == X86_MSR_XFD_ERR) &&
         (value & ~(uint64_t)x86_xfd_supported(a))) ||
        (index == X86_MSR_USER_MSR_CTL && !x86_valid_user_msr_ctl(a, value)) ||
        (index == X86_MSR_UARCH_MISC_CTL && (value & ~(uint64_t)X86_UARCH_MISC_CTL_DOITM)) ||
        (index == X86_MSR_XSS && (value & ~(uint64_t)x86_supported_xss(a))) ||
        ((index == X86_MSR_U_CET || index == X86_MSR_S_CET) && !x86_cet_control_valid(a, value)) ||
        ((index >= X86_MSR_PL0_SSP && index <= X86_MSR_INTERRUPT_SSP_TABLE) &&
         ((value & (index == X86_MSR_INTERRUPT_SSP_TABLE ? 7 : 3)) || x86_canonicalize(a, value) != value)) ||
        !x86_uintr_msr_valid(a, index, value)) {
        x86_fault(cpu, 13, 0);
    }
#endif
    *slot = value;
    if (slot == &a->efer) {
        interp_tlb_flush(cpu);
    }
}

#ifdef TARGET_X86_64
void x86_execute_user_msr(DisasContext* ctx, unsigned prefix, bool immediate) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (!a->long_mode || !x86_has(a, X86_FEAT_USER_MSR) ||
        !(a->user_msr_ctl & 1) || ctx->lock || ctx->override_op) {
        x86_undefined_instruction(cpu);
    }
    Operand rm = x86_decode_modrm(ctx);
    if (rm.mem || (immediate && rm.group)) {
        x86_undefined_instruction(cpu);
    }
    uint64_t index = immediate ? x86_fetch(ctx, 4) : reg_read(ctx, reg_field(ctx, rm), 8);
    bool write = prefix == X86_PREFIX_F3;
    if (index > 0x3fff) {
        x86_fault(cpu, 13, 0);
    }
    uint64_t bitmap = (a->user_msr_ctl & ~UINT64_C(0xfff)) + (write ? 2048 : 0);
    uint8_t supervisor = a->supervisor_access;
    a->supervisor_access = X86_SUPERVISOR_IMPLICIT;
    unsigned allowed = cpu_ld(cpu, bitmap + (index >> 3), 1);
    a->supervisor_access = supervisor;
    if (!(allowed & (1U << (index & 7))) || (write && index != X86_MSR_UARCH_MISC_CTL)) {
        x86_fault(cpu, 13, 0);
    }
    if (write) {
        x86_write_msr(cpu, index, reg_read(ctx, rm.reg, 8));
    } else {
        reg_write(ctx, rm.reg, 8, x86_read_msr(cpu, index, true));
    }
}

void x86_check_xfd(CPUState* cpu, uint64_t components) {
    CPUArchState* a = cpu_env(cpu);
    /* ACE shares the TILEDATA XFD control and reports bit 18 in XFD_ERR. */
    if (components & X86_XSTATE_SCALEDATA) {
        components |= X86_XSTATE_TILEDATA;
    }
    uint64_t disabled = a->xfd & a->xcr0 & components;
    if (disabled) {
#ifdef CONFIG_USER_ONLY
        if (a->tiledata_permitted) {
            a->xfd &= ~disabled;
            return;
        }
#endif
        a->xfd_err = disabled;
        x86_fault(cpu, 7, 0);
    }
}
#endif

void x86_write_pkru(CPUState* cpu, uint32_t value) {
    if (cpu_env(cpu)->pkru != value) {
        cpu_env(cpu)->pkru = value;
#ifdef CONFIG_USER_ONLY
        memset(cpu->runtime.user.data, 0, sizeof(cpu->runtime.user.data));
#else
        interp_tlb_flush(cpu);
#endif
    }
}

void x86_system_group(DisasContext* d, unsigned opcode) {
    CPUState* cpu = d->cpu;
    CPUArchState* a = cpu_env(cpu);
    Operand rm = x86_decode_modrm(d);
    if (opcode == 1 && x86_shadow_stack_insn(d, opcode, rm)) {
        return;
    }
#ifdef TARGET_X86_64
    if (opcode == 1 && d->rep == 0xf3 && rm.encoding >= 0xec && rm.encoding <= 0xef) {
        x86_execute_uintr(d, rm.encoding);
        return;
    }
#endif
    if (opcode == 1 && (rm.encoding == 0xee || rm.encoding == 0xef)) {
        bool write = rm.encoding == 0xef;
        if (!x86_has(a, X86_FEAT_PKU) || !(a->cr[4] & X86_CR4_PKE) ||
            d->lock || d->rep || d->override_op) {
            x86_undefined_instruction(cpu);
        }
        if ((uint32_t)x86_gpr(a, R_CX) || (write && (uint32_t)x86_gpr(a, R_DX))) {
            x86_fault(cpu, 13, 0);
        }
        if (write) {
            x86_write_pkru(cpu, x86_gpr(a, R_AX));
        } else {
            x86_set_edx_eax(a, a->pkru);
        }
        return;
    }
    if (opcode == 1 && (rm.encoding == 0xca || rm.encoding == 0xcb)) { /* CLAC/STAC */
        if (!x86_has(a, X86_FEAT_SMAP) || d->lock || d->rep || d->override_op) {
            x86_undefined_instruction(cpu);
        }
        if (x86_cpl(a)) {
            x86_undefined_instruction(cpu);
        }
        if (rm.encoding == 0xcb) {
            x86_update_flags(a, X86_EFLAGS_AC, X86_EFLAGS_AC);
        } else {
            x86_update_flags(a, X86_EFLAGS_AC, 0);
        }
        return;
    }
    if (opcode == 1 && rm.encoding == 0xe8) { /* SERIALIZE */
        if (!x86_has(a, X86_FEAT_SERIALIZE) || d->lock || d->rep || d->override_op) {
            x86_undefined_instruction(cpu);
        }
        /* The interpreter completes each instruction before fetching the next. */
        return;
    }
    if (opcode == 1 && rm.encoding == 0xf9) { /* RDTSCP */
        if (!x86_has(a, X86_FEAT_RDTSCP) || d->lock || d->rep || d->override_op) {
            x86_undefined_instruction(cpu);
        }
        x86_read_tsc(cpu);
        x86_set_gpr(a, R_CX, x86_tsc_aux(a));
        return;
    }
    if (opcode == 1 && (rm.encoding == 0xd0 || rm.encoding == 0xd1)) {
        if (!x86_has(a, X86_FEAT_XSAVE) || !(a->cr[4] & X86_CR4_OSXSAVE) ||
            d->lock || d->rep || d->override_op) {
            x86_undefined_instruction(cpu);
        }
        if (rm.encoding == 0xd1) {
            x86_require_cpl0(cpu);
            uint64_t value = x86_edx_eax(a);
            if ((uint32_t)x86_gpr(a, R_CX) || !x86_valid_xcr0(a, value)) {
                x86_fault(cpu, 13, 0);
            }
            a->xcr0 = value;
        } else {
            uint32_t xcr = x86_gpr(a, R_CX);
            if (xcr && (xcr != 1 || !x86_has(a, X86_FEAT_XGETBV1))) {
                x86_fault(cpu, 13, 0);
            }
            uint64_t state = xcr ? x86_xstate_inuse(a, a->xcr0) : a->xcr0;
            x86_set_edx_eax(a, state);
        }
        return;
    }
    if (opcode == 0 && (!(a->cr[0] & 1) || (x86_flags(a) & (1U << 17)))) {
        x86_undefined_instruction(cpu);
    }
    if ((a->cr[4] & X86_CR4_UMIP) && x86_cpl(a)) {
        bool store_descriptor = rm.group <= 1 && (!opcode || rm.mem);
        if (store_descriptor || (opcode == 1 && rm.group == 4)) {
            x86_fault(cpu, 13, 0);
        }
    }
    if ((opcode == 0x00 && (rm.group == 2 || rm.group == 3)) ||
        (opcode == 0x01 && (rm.group == 2 || rm.group == 3 ||
                            rm.group == 6 || rm.group == 7))) {
        x86_require_cpl0(cpu);
    }
    if (opcode == 0x00) {
        switch (rm.group) {
        case 0:
        case 1:
            x86_write_operand(d, rm, rm.mem ? 2 : d->op_size,
                              rm.group ? a->tr.selector : a->ldt.selector);
            break;
        case 2:
            a->ldt = descriptor(cpu, x86_read_operand(d, rm, 2));
            break;
        case 3:
            a->tr = descriptor(cpu, x86_read_operand(d, rm, 2));
            break;
        case 4:
        case 5: {
            X86Segment seg = x86_query_segment(cpu, x86_read_operand(d, rm, 2));
            unsigned type = seg.attr & 15;
            bool can_read = !(type & 8) || (type & 2);
            bool can_write = (type & 10) == 2;
            bool ok = (seg.attr & 16) && (rm.group == 4 ? can_read : can_write);
            x86_update_flags(a, ZF, ok ? ZF : 0);
            break;
        }
        default:
            cpu_fault(cpu, "unsupported 0f00/%u", rm.group);
        }
    } else if (!rm.mem && rm.group == 7 && rm.reg == 0) {
        uint64_t tmp = a->gs_base;
        a->gs_base = a->kernel_gs_base;
        a->kernel_gs_base = tmp;
    } else if (rm.group <= 3 && rm.mem) {
        bool idt = rm.group & 1;
        uint64_t* base = idt ? &a->idt_base : &a->gdt_base;
        uint16_t* limit = idt ? &a->idt_limit : &a->gdt_limit;
        uint64_t ea = x86_operand_address(d, rm);
        unsigned n = a->long_mode ? 8 : 4;
        uint8_t table[10];
        if (rm.group & 2) {
            interp_load_bytes(cpu, ea, table, n + 2, MMU_DATA_LOAD);
            *limit = lduw_le_p(table);
            *base = ldn_le_p(table + 2, n);
            if (d->op_size == 2 && !a->long_mode) {
                *base &= 0xffffff;
            }
        } else {
            stw_le_p(table, *limit);
            stn_le_p(table + 2, n, *base);
            interp_store_bytes(cpu, ea, table, n + 2);
        }
    } else if (rm.group == 4) {
        uint64_t value = a->long_mode && !rm.mem ? a->cr[0] : (uint16_t)a->cr[0];
        x86_write_operand(d, rm, rm.mem ? 2 : d->op_size, value);
    } else if (rm.group == 6) {
        a->cr[0] = (a->cr[0] & ~14ULL) | (x86_read_operand(d, rm, 2) & 15);
        interp_tlb_flush(cpu);
    } else if (rm.group == 7 && rm.mem) {
        interp_tlb_flush(cpu); /* INVLPG, including cached slices of large pages. */
    } else {
        cpu_fault(cpu, "unsupported 0f01/%u", rm.group);
    }
}
