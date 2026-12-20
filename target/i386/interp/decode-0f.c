#include "qemu/osdep.h"
#include "exec/stats.h"
#include "qemu/bitops.h"
#include "insns.h"
#include "linux-user/interp.h"
#include "xstate.h"
#ifndef CONFIG_USER_ONLY
#include "hw/intc/apic.h"
#endif
#include "sse2.h"
#include <sys/random.h>

/* F3 BC/BD keep BSF/BSR semantics on CPUs without TZCNT/LZCNT. */
void x86_bit_scan(CPUArchState* a, unsigned dst, unsigned size, uint64_t value, bool reverse, bool f3) {
    unsigned bits = 8 * size;
    unsigned index;
    if (f3 && x86_has(a, reverse ? X86_FEAT_LZCNT : X86_FEAT_BMI1)) {
        index = !value ? bits : reverse ? __builtin_clzll(value) - (64 - bits)
                                        : __builtin_ctzll(value);
        x86_set_cc(a, (!value ? CF : 0) | x86_szp_flags(index, size));
    } else {
        x86_update_flags(a, ZF, value ? 0 : ZF);
        if (!value) {
            return;
        }
        index = reverse ? 63 - __builtin_clzll(value) : __builtin_ctzll(value);
    }
    x86_gpr_write(a, dst, size, 0, index);
}

static void bitop(DisasContext* ctx, Operand rm, int64_t bit, unsigned op) {
    unsigned n = ctx->op_size, bits = n * 8;
    uint64_t b = UINT64_C(1) << (bit & (bits - 1));

    if (rm.mem) {
        rm.offset += (bit >> __builtin_ctz(bits)) * n;
    }
    if (ctx->lock) {
        if (!rm.mem || !op) {
            x86_undefined_instruction(ctx->cpu);
        }
        x86_memory_rmw(ctx, rm, n, (X86Rmw){.op = X86_RMW_BTS + op - 1, .source = b});
        return;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    uint64_t old_flags = x86_flags(a), v = x86_read_operand(ctx, rm, n);
    x86_set_flags(a, (old_flags & ~CF) | !!(v & b));
    if (op) {
        uint64_t result = op == 1 ? v | b : op == 2 ? v & ~b
                                                    : v ^ b;
        x86_write_operand_with_flags(ctx, rm, n, result, old_flags);
    }
}

uint64_t x86_double_shift(CPUArchState* a, unsigned n, uint64_t x, uint64_t y,
                          unsigned count, bool right) {
    unsigned bits = 8 * n, carry;
    uint64_t result;

    count &= n == 8 ? 63 : 31;
    if (!count) {
        return x;
    }
    if (n == 2) {
        uint32_t pair = right ? (y << 16) | x : (x << 16) | y;
        uint32_t rotated = right ? ror32(pair, count) : rol32(pair, count);
        result = right ? rotated & 0xffff : rotated >> 16;
        carry = (pair >> (right ? count - 1 : 32 - count)) & 1;
    } else {
        result = right ? (x >> count) | (y << (bits - count)) : (x << count) | (y >> (bits - count));
        carry = (x >> (right ? count - 1 : bits - count)) & 1;
    }
    x86_set_cc(a, x86_szp_flags(result, n) | carry |
                      (sext(x ^ result, n) < 0 ? OF : 0));
    return result;
}

void x86_execute_0f(DisasContext* ctx, unsigned op) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    unsigned n = ctx->op_size, reg;
    Operand rm;
    uint64_t x, y;
#ifdef X86_HAVE_APX
    if (ctx->rex2 && ((op >= 0x30 && op < 0x40) || (op >= 0x80 && op < 0x90))) {
        x86_undefined_instruction(cpu);
    }
#endif
    if (unlikely(ctx->lock)) {
        switch (op) {
        case 0xa3:
        case 0xab:
        case 0xb3:
        case 0xba:
        case 0xbb:
        case 0xb0:
        case 0xb1:
        case 0xc0:
        case 0xc1:
        case 0xc7:
            break;
        default:
            x86_undefined_instruction(cpu);
        }
    }
    if (op == 0x77 || op == 0x0e) { /* EMMS, FEMMS */
        if (op == 0x0e && !x86_has(a, X86_FEAT_3DNOW)) {
            x86_undefined_instruction(cpu);
        }
        if (ctx->lock || ctx->override_op || ctx->rep || (a->cr[0] & 4)) {
            x86_undefined_instruction(cpu);
        }
        if (a->cr[0] & 8) {
            x86_fault(cpu, 7, 0);
        }
        a->fp_valid = 0;
        return;
    }
    if (x86_is_sse_opcode(op)) {
        x86_execute_sse(ctx, op);
        return;
    }

    if (op == 0x06 || op == 0x07 || op == 0x08 || op == 0x09 ||
        (op >= 0x20 && op <= 0x23) || op == 0x30 || op == 0x32) {
        x86_require_cpl0(cpu);
    }

    if (op >= 0x80 && op <= 0x8f) {
        unsigned ds = n == 2 && !a->long_mode ? 2 : 4;
        int64_t disp = sext(x86_fetch(ctx, ds), ds);
        if (x86_condition(a, op)) {
            ctx->ip += disp;
        }
        x86_mpx_branch(a, ctx->rep);
        return;
    }
    if (op >= 0x90 && op <= 0x9f) {
        rm = x86_decode_modrm(ctx);
        x86_write_operand(ctx, rm, 1, x86_condition(a, op));
        return;
    }
    if (op >= 0x40 && op <= 0x4f) {
        rm = x86_decode_modrm(ctx);
        x = x86_read_operand(ctx, rm, n);
        reg = reg_field(ctx, rm);
        reg_write(ctx, reg, n, x86_condition(a, op) ? x : reg_read(ctx, reg, n));
        return;
    }
    if (op >= 0xc8 && op <= 0xcf) {
        reg = (op & 7) | x86_rex_base(ctx->rex);
        x = reg_read(ctx, reg, n);
        reg_write(ctx, reg, n, n == 8 ? __builtin_bswap64(x) : __builtin_bswap32(x));
        return;
    }
    switch (op) {
    case 0x0d: /* AMD prefetch hints */
        rm = x86_decode_modrm(ctx);
        if (!rm.mem || ctx->lock) {
            x86_undefined_instruction(cpu);
        }
        break;
    case 0x0f:
        x86_execute_3dnow(ctx);
        break;
    case 0x00:
    case 0x01:
        x86_system_group(ctx, op);
        break;
    case 0x02:
    case 0x03: { /* LAR, LSL */
        rm = x86_decode_modrm(ctx);
        X86Segment seg = x86_query_segment(cpu, x86_read_operand(ctx, rm, 2));
        unsigned type = seg.attr & 15;
        /* LDT/TSS descriptors support both queries; LAR also accepts gates. */
        bool system_ok = type == 1 || type == 2 || type == 3 || type == 9 ||
                         type == 11 || (op == 2 && (type == 4 || type == 5 || type == 12));
        bool ok = seg.attr && ((seg.attr & 16) || system_ok);
        x86_update_flags(a, ZF, ok ? ZF : 0);
        if (ok) {
            reg_write(ctx, reg_field(ctx, rm), n, op == 2 ? (uint32_t)seg.attr << 8 : seg.limit);
        }
        break;
    }
    case 0x05:
        ctx->single_step = false;
        x86_set_gpr(a, R_CX, ctx->ip);
        x86_set_gpr(a, 11, x86_flags(a));
#ifdef CONFIG_USER_ONLY
#ifdef TARGET_I386
        ctx->ip = linux_user_syscall(cpu, LINUX_SYSCALL_I386, ctx->ip);
#else
        ctx->ip = linux_user_syscall(cpu, LINUX_SYSCALL_NATIVE, ctx->ip);
#endif
#else
        INTERP_COUNT(cpu, syscalls);
        if (unlikely(a->cr[4] & X86_CR4_CET)) {
            x86_shadow_switch_syscall(a);
        }
        x86_update_flags(a, a->sfmask, 0);
        x86_set_segment(cpu, S_CS, (a->star >> 32) & 0xfffc);
        x86_set_segment(cpu, S_SS, ((a->star >> 32) & 0xfffc) + 8);
        x86_ibt_track(a, false, false);
        ctx->ip = a->lstar;
#endif
        break;
    case 0x07:
        reg = (a->star >> 48) + (n == 8 ? 16 : 0);
        x86_set_segment(cpu, S_CS, reg | 3);
        x86_set_segment(cpu, S_SS, ((a->star >> 48) + 8) | 3);
        if (x86_shadow_enabled(a)) {
            a->ssp = a->pl_ssp[3];
        }
        ctx->ip = x86_gpr(a, R_CX);
        x86_set_flags(a, x86_gpr(a, 11) | 2);
        break;
    case 0x06:
        a->cr[0] &= ~8ULL;
        break;
    case 0x08:
    case 0x09:
        break; /* Caches are coherent. */
    case 0x0b:
        x86_undefined_instruction(cpu);
    case 0x33: /* RDPMC */
        /* Match Bochs' unavailable event counters and legacy fast-read index. */
        if ((x86_gpr(a, R_CX) & 0x7fffffff) >= 18 ||
            (!(a->cr[4] & X86_CR4_PCE) && (a->cr[0] & 1) &&
             (INTERP_USER_ONLY || x86_cpl(a) || (x86_flags(a) & (1U << 17))))) {
            x86_fault(cpu, 13, 0);
        }
        x86_set_edx_eax(a, 0);
        break;
    case 0x1c: /* CLDEMOTE is a cache hint. */
        rm = x86_decode_modrm(ctx);
        if (!x86_has(a, X86_FEAT_CLDEMOTE) || !rm.mem || rm.group ||
            ctx->lock || ctx->override_op || ctx->rep) {
            x86_undefined_instruction(cpu);
        }
        break;
    case 0x18:
    case 0x1f:
        x86_decode_modrm(ctx); /* Prefetch hints and multibyte NOP. */
        break;
    case 0x1e:
        rm = x86_decode_modrm(ctx);
        if (!x86_shadow_stack_insn(ctx, op, rm) && ctx->rep == 0xf3 && !ctx->lock &&
            rm.encoding == (a->long_mode ? 0xfa : 0xfb)) {
            x86_ibt_endbranch(a);
        }
        break;
    case 0x1a:
    case 0x1b:
        x86_execute_mpx(ctx, op);
        break;
    case 0x20:
    case 0x21:
    case 0x22:
    case 0x23: {
        rm = x86_decode_modrm(ctx);
        reg = reg_field(ctx, rm);
        if (rm.mem || reg > ((op & 1) ? 7 : 8)) {
            cpu_fault(cpu, "invalid control/debug register encoding");
        }
        x86_require_cpl0(cpu);
#ifndef CONFIG_USER_ONLY
        if (reg == 8 && a->apic) {
            if (op == 0x22) {
                uint64_t priority = x86_gpr(a, rm.reg);
                if (priority > 15) {
                    x86_fault(cpu, 13, 0);
                }
                apic_set_tpr(a->apic, priority << 4);
            } else {
                reg_write(ctx, rm.reg, 8, a->apic->tpr >> 4);
            }
            break;
        }
#endif
        uint64_t* bank = op & 1 ? a->dr : a->cr;
        if (op & 2) {
            uint64_t value = x86_gpr(a, rm.reg);
            if (op == 0x22 && reg == 4 && !x86_has(a, X86_FEAT_XSAVE) &&
                (value & X86_CR4_OSXSAVE)) {
                x86_fault(cpu, 13, 0);
            }
            if (op == 0x22 && reg == 4) {
                if (!x86_paging_supported(a, value) ||
                    (((a->cr[4] ^ value) & X86_CR4_LA57) && (a->cr[0] & (UINT64_C(1) << 31))) ||
                    ((value & X86_CR4_PKE) && !x86_has(a, X86_FEAT_PKU)) ||
                    ((value & X86_CR4_CET) && (!x86_has_cet(a) || !(a->cr[0] & (1 << 16)))) ||
                    ((value & X86_CR4_UINTR) && !x86_has(a, X86_FEAT_UINTR))) {
                    x86_fault(cpu, 13, 0);
                }
            }
            if (op == 0x22 && reg == 0 && (a->cr[4] & X86_CR4_CET) && !(value & (1 << 16))) {
                x86_fault(cpu, 13, 0);
            }
            bank[reg] = value;
            if (op == 0x22 && (reg == 0 || reg == 3 || reg == 4)) {
                interp_tlb_flush(cpu);
            }
            if (op == 0x22 && reg == 0 && (a->efer & 0x100)) {
                a->efer = (a->efer & ~0x400ULL) | ((a->cr[0] >> 21) & 0x400);
            }
        } else {
            reg_write(ctx, rm.reg, a->long_mode ? 8 : 4, bank[reg]);
        }
        break;
    }
    case 0x30:
    case 0x32: {
        uint32_t index = x86_gpr(a, R_CX);
        if (op == 0x30) {
            x86_write_msr(cpu, index, x86_edx_eax(a));
        } else {
            x = x86_read_msr(cpu, index, false);
            x86_set_edx_eax(a, x);
        }
        break;
    }
    case 0x31:
        x86_read_tsc(cpu);
        break;
    case 0x34:
    case 0x35:
        x86_execute_sysenter(ctx, op == 0x35);
        break;
    case 0x38:
    case 0x3a: {
        unsigned opcode = x86_fetch(ctx, 1);
        if (!(op == 0x38 && (x86_shadow_explicit_write(ctx, opcode) || x86_execute_scalar_0f38(ctx, opcode))) &&
            !x86_execute_simd_extra(ctx, op == 0x38 ? 2 : 3, opcode, NULL)) {
            x86_undefined_instruction(cpu);
        }
        break;
    }
    case 0xa0:
    case 0xa8:
        x86_push(cpu, a->seg[op == 0xa0 ? S_FS : S_GS].selector, x86_stack_operand_size(ctx));
        break;
    case 0xa1:
    case 0xa9:
        x86_load_data_segment(ctx, op == 0xa1 ? S_FS : S_GS, x86_pop(cpu, x86_stack_operand_size(ctx)));
        break;
    case 0xa2: { /* CPUID */
        uint32_t regs[4];
        x86_cpuid(a, x86_gpr_read(a, R_AX, 4, 0), x86_gpr_read(a, R_CX, 4, 0), regs);
        for (unsigned r = 0; r < ARRAY_SIZE(regs); r++) {
            x86_gpr_write(a, r, 4, 0, regs[r]);
        }
        break;
    }
    case 0xa3:
    case 0xab:
    case 0xb3:
    case 0xbb:
        rm = x86_decode_modrm(ctx);
        bitop(ctx, rm, sext(reg_read(ctx, reg_field(ctx, rm), n), n), (op >> 3) & 3);
        break;
    case 0xba:
        rm = x86_decode_modrm(ctx);
        if (rm.group < 4) {
            x86_undefined_instruction(cpu);
        }
        x = x86_fetch(ctx, 1) & (8 * n - 1);
        bitop(ctx, rm, x, rm.group & 3);
        break;
    case 0xa4:
    case 0xa5:
    case 0xac:
    case 0xad: {
        rm = x86_decode_modrm(ctx);
        unsigned count = op & 1 ? x86_gpr(a, R_CX) : x86_fetch(ctx, 1);
        /* Even a zero count is a read-modify-write for a memory operand. */
        x = x86_read_operand(ctx, rm, n);
        y = reg_read(ctx, reg_field(ctx, rm), n);
        uint64_t old_flags = x86_flags(a);
        uint64_t result = x86_double_shift(a, n, x, y, count, op & 8);
        x86_write_operand_with_flags(ctx, rm, n, result, old_flags);
        break;
    }
    case 0xae:
        rm = x86_decode_modrm(ctx);
        if (x86_shadow_stack_insn(ctx, op, rm)) {
            break;
        }
        if (!rm.mem && rm.group == 6 && x86_has(a, X86_FEAT_WAITPKG) &&
            !ctx->lock && (ctx->rep || ctx->override_op) && !(ctx->rep && ctx->override_op)) {
            if (ctx->rep == 0xf3) { /* UMONITOR checks its address as a byte read. */
                Operand addr = {.offset = reg_read(ctx, rm.reg, ctx->addr_size),
                                .segment = ctx->segment < 0 ? S_DS : ctx->segment};
                x86_probe(cpu, x86_operand_address(ctx, addr), 1, false);
            } else { /* UMWAIT and TPAUSE are hints. Resume without entering a C0 substate. */
                if (((a->cr[4] & 4) && x86_cpl(a)) ||
                    (reg_read(ctx, rm.reg, 4) & ~1U)) {
                    x86_fault(cpu, 13, 0);
                }
                x86_update_flags(a, CC_MASK, 0);
            }
            break;
        }
        if (!rm.mem && ctx->rep == 0xf3 && !ctx->lock &&
            rm.group < 4 && a->long_mode && x86_has(a, X86_FEAT_FSGSBASE) &&
            (a->cr[4] & X86_CR4_FSGSBASE)) {
            uint64_t* base = (rm.group & 1) ? &a->gs_base : &a->fs_base;
            unsigned width = ctx->rex & 8 ? 8 : 4;

            if (rm.group < 2) {
                reg_write(ctx, rm.reg, width, *base);
            } else {
                uint64_t value = reg_read(ctx, rm.reg, width);
                if (value != x86_canonicalize(a, value)) {
                    x86_fault(cpu, 13, 0); /* A 64-bit segment base must be canonical. */
                }
                *base = value;
            }
            break;
        }
        if (rm.mem && ctx->override_op && !ctx->rep && !ctx->lock && rm.group >= 6 &&
            x86_has(a, rm.group == 6 ? X86_FEAT_CLWB : X86_FEAT_CLFLUSHOPT)) {
            x86_probe(cpu, x86_operand_address(ctx, rm), 1, false);
            break;
        }
        if (ctx->lock || ctx->override_op || ctx->rep) {
            x86_undefined_instruction(cpu);
        }
        if (!rm.mem && rm.group >= 5) {
            break; /* LFENCE/MFENCE/SFENCE in a single-CPU machine. */
        }
        if (!rm.mem) {
            cpu_fault(cpu, "invalid 0fae encoding");
        }
        x = x86_operand_address(ctx, rm);
        if (rm.group < 2) {
            x86_fxstate_transfer(cpu, x, ctx->rex & 8, rm.group == 1);
        } else if (rm.group == 2 || rm.group == 3) {
            if ((a->cr[0] & 4) || !(a->cr[4] & 0x200)) {
                x86_undefined_instruction(cpu);
            }
            if (a->cr[0] & 8) {
                x86_fault(cpu, 7, 0);
            }
            if (rm.group == 2) {
                uint32_t value = cpu_ld(cpu, x, 4);
                if (value >> 16) {
                    x86_fault(cpu, 13, 0);
                }
                a->mxcsr = value;
            } else {
                cpu_st(cpu, x, 4, a->mxcsr);
            }
        } else if (rm.group == 4 || rm.group == 5 ||
                   (rm.group == 6 && x86_has(a, X86_FEAT_XSAVEOPT))) {
#ifdef X86_HAVE_APX
            if (ctx->rex2) {
                x86_undefined_instruction(cpu);
            }
#endif
            uint64_t requested = x86_edx_eax(a);
            static const X86XStateOperation operations[] = {X86_XSAVE, X86_XRSTOR, X86_XSAVEOPT};
            x86_xstate_transfer(cpu, x, requested, ctx->rex & 8, operations[rm.group - 4]);
        } else if (rm.group == 7) {
            x86_probe(cpu, x, 1, false); /* CLFLUSH checks its linear address. */
        } else {
            x86_undefined_instruction(cpu);
        }
        break;
    case 0xaf:
        rm = x86_decode_modrm(ctx);
        reg = reg_field(ctx, rm);
        reg_write(ctx, reg, n, x86_imul(a, reg_read(ctx, reg, n), x86_read_operand(ctx, rm, n), n));
        break;
    case 0xb0:
    case 0xb1: {
        rm = x86_decode_modrm(ctx);
        n = op & 1 ? n : 1;
        y = reg_read(ctx, R_AX, n);
        uint64_t desired = reg_read(ctx, reg_field(ctx, rm), n);
        if (rm.mem) {
            x = x86_memory_rmw(ctx, rm, n, (X86Rmw){.op = X86_RMW_CMPXCHG, .source = desired, .compare = y});
        } else {
            if (ctx->lock) {
                x86_undefined_instruction(cpu);
            }
            x = reg_read(ctx, rm.reg, n);
            if (x == y) {
                reg_write(ctx, rm.reg, n, desired);
            }
        }
        x86_alu(a, CMP, n, y, x);
        if (x != y) {
            reg_write(ctx, R_AX, n, x);
        }
        break;
    }
    case 0xb2:
    case 0xb4:
    case 0xb5: { /* LSS, LFS, LGS */
        rm = x86_decode_modrm(ctx);
        unsigned seg = op == 0xb2 ? S_SS : op == 0xb4 ? S_FS
                                                      : S_GS;
        x86_load_far_pointer(ctx, rm, seg);
        break;
    }
    case 0xb6:
    case 0xb7:
    case 0xbe:
    case 0xbf:
        rm = x86_decode_modrm(ctx);
        reg = (op & 1) + 1;
        x = x86_read_operand(ctx, rm, reg);
        reg_write(ctx, reg_field(ctx, rm), n, op & 8 ? (uint64_t)sext(x, reg) : x);
        break;
    case 0xb8: /* POPCNT */
        if (ctx->rep != 0xf3 || ctx->lock || !x86_has(a, X86_FEAT_POPCNT)) {
            x86_undefined_instruction(cpu);
        }
        rm = x86_decode_modrm(ctx);
        x = x86_read_operand(ctx, rm, n);
        x86_set_cc(a, x ? 0 : ZF);
        reg_write(ctx, reg_field(ctx, rm), n, __builtin_popcountll(x));
        break;
    case 0xbc:
    case 0xbd:
        rm = x86_decode_modrm(ctx);
        x = x86_read_operand(ctx, rm, n);
        x86_bit_scan(a, reg_field(ctx, rm), n, x, op == 0xbd, ctx->rep == 0xf3);
        break;
    case 0xc0:
    case 0xc1:
        rm = x86_decode_modrm(ctx);
        n = (op & 1) ? n : 1;
        reg = reg_field(ctx, rm);
        y = reg_read(ctx, reg, n);
        if (rm.mem) {
            x = x86_memory_rmw(ctx, rm, n, (X86Rmw){.op = ADD, .source = y});
        } else {
            if (ctx->lock) {
                x86_undefined_instruction(cpu);
            }
            x = reg_read(ctx, rm.reg, n);
            reg_write(ctx, rm.reg, n, x86_alu(a, ADD, n, x, y));
        }
        if (rm.mem || reg != rm.reg) {
            reg_write(ctx, reg, n, x);
        }
        break;
    case 0xc7:
        rm = x86_decode_modrm(ctx);
        if (rm.mem && rm.group >= 3 && rm.group <= 5 &&
            (rm.group == 4 ? x86_has_xsavec(a) : x86_has_xsaves(a))) {
            if (ctx->lock || ctx->override_op || ctx->rep
#ifdef X86_HAVE_APX
                || ctx->rex2
#endif
            ) {
                x86_undefined_instruction(cpu);
            }
            uint64_t requested = x86_edx_eax(a);
            static const X86XStateOperation operations[] = {X86_XRSTORS, X86_XSAVEC, X86_XSAVES};
            x86_xstate_transfer(cpu, x86_operand_address(ctx, rm), requested, ctx->rex & 8,
                                operations[rm.group - 3]);
            break;
        }
#ifdef TARGET_X86_64
        if (!rm.mem && rm.group == 6 && ctx->rep == 0xf3) {
            x86_send_uipi(ctx, rm);
            break;
        }
#endif
        if (!rm.mem && rm.group == 7 && ctx->rep == 0xf3 && !ctx->lock &&
            x86_has(a, X86_FEAT_RDPID)) {
            reg_write(ctx, rm.reg, 4, x86_tsc_aux(a)); /* RDPID */
            break;
        }
        if (!rm.mem && (rm.group == 6 || rm.group == 7) && !ctx->rep &&
            !ctx->lock && x86_has(a, rm.group == 6 ? X86_FEAT_RDRAND : X86_FEAT_RDSEED)) {
            uint64_t value;
            bool ready = getrandom(&value, sizeof(value), GRND_NONBLOCK) == sizeof(value);

            /* RDRAND and RDSEED share the same host entropy source. */
            reg_write(ctx, rm.reg, n, ready ? value : 0);
            x86_set_cc(a, ready ? CF : 0);
            break;
        }
        if (rm.group != 1 || !rm.mem || ctx->override_op || ctx->rep) {
            x86_undefined_instruction(cpu);
        }
        if (n == 8) {
            x86_cmpxchg16b(ctx, rm);
            break;
        }
        y = x86_edx_eax(a);
        x = x86_memory_rmw(ctx, rm, 8, (X86Rmw){.op = X86_RMW_CMPXCHG, .compare = y, .source = (x86_gpr(a, R_CX) << 32) | (uint32_t)x86_gpr(a, R_BX)});
        x86_update_flags(a, ZF, 0);
        if (x == y) {
            x86_update_flags(a, ZF, ZF);
        } else {
            x86_set_edx_eax(a, x);
        }
        break;
    default:
        x86_undefined_instruction(cpu);
    }
}
