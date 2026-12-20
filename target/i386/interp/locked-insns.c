/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/host-atomic.h"
#include "insns.h"
#ifdef CONFIG_USER_ONLY
#include "linux-user/mmap.h"
#include <sys/mman.h>
#endif

typedef struct X86RmwResult {
    uint64_t value, flags;
} X86RmwResult;

static X86RmwResult rmw_result(CPUArchState* a, unsigned size, uint64_t old, X86Rmw update) {
    uint64_t flags = x86_flags(a), value;

    switch (update.op) {
    case ADD ... XOR:
        value = x86_alu(a, update.op, size, old, update.source);
        break;
    case X86_RMW_INC:
    case X86_RMW_DEC:
        value = x86_incdec(a, size, old, update.op == X86_RMW_DEC);
        break;
    case X86_RMW_NOT:
        value = ~old;
        break;
    case X86_RMW_NEG:
        value = x86_alu(a, SUB, size, 0, old);
        break;
    case X86_RMW_BTS:
    case X86_RMW_BTR:
    case X86_RMW_BTC:
        x86_set_flags(a, (flags & ~CF) | !!(old & update.source));
        value = update.op == X86_RMW_BTS ? old | update.source : update.op == X86_RMW_BTR ? old & ~update.source
                                                                                          : old ^ update.source;
        break;
    case X86_RMW_XCHG:
        value = update.source;
        break;
    case X86_RMW_CMPXCHG:
        value = old == update.compare ? update.source : old;
        break;
    case X86_RMW_CMPCCXADD:
        x86_alu(a, CMP, size, old, update.compare);
        value = old + (x86_condition(a, update.condition) ? update.source : 0);
        break;
    default:
        g_assert_not_reached();
    }
    X86RmwResult result = {.value = value & mask(size), .flags = update.remote_atomic ? flags : x86_flags(a)};
    x86_set_flags(a, flags);
    return result;
}

#ifdef CONFIG_USER_ONLY
static uint64_t rmw_in_word(CPUArchState* a, uint64_t addr, void* host, unsigned width, unsigned shift,
                            unsigned size, X86Rmw update) {
    uint64_t field = mask(size) << shift;
    uint64_t expected = host_atomic_load_le(host, width), old, desired;
    X86RmwResult result;

    do {
        old = (expected >> shift) & mask(size);
        result = rmw_result(a, size, old, update);
        desired = (expected & ~field) | (result.value << shift);
    } while (!host_atomic_cas_le(host, width, &expected, desired));
    interp_plugin_value(addr, old, size, false);
    interp_plugin_value(addr, result.value, size, true);
    x86_set_flags(a, result.flags);
    return old;
}

static uint64_t rmw_in_pair(CPUArchState* a, uint64_t addr, AtomicPair* host, unsigned shift,
                            unsigned size, X86Rmw update) {
    __uint128_t field = (__uint128_t)mask(size) << shift;
    AtomicPair expected = host_atomic_cas_pair(host, (AtomicPair){0}, (AtomicPair){0});

    for (;;) {
        AtomicPair prior = expected;
        __uint128_t pair = ((__uint128_t)le64_to_cpu(prior.hi) << 64) | le64_to_cpu(prior.lo);
        uint64_t old = (pair >> shift) & mask(size);
        X86RmwResult result = rmw_result(a, size, old, update);
        pair = (pair & ~field) | ((__uint128_t)result.value << shift);
        AtomicPair desired = {cpu_to_le64(pair), cpu_to_le64(pair >> 64)};
        expected = host_atomic_cas_pair(host, prior, desired);
        if (expected.lo == prior.lo && expected.hi == prior.hi) {
            interp_plugin_value(addr, old, size, false);
            interp_plugin_value(addr, result.value, size, true);
            x86_set_flags(a, result.flags);
            return old;
        }
    }
}
#endif

static uint64_t memory_rmw(CPUState* cpu, uint64_t addr, unsigned size, X86Rmw update,
                           bool atomic) {
#ifdef CONFIG_USER_ONLY
    uint8_t* host = linux_user_access(cpu, addr, size, PROT_READ | PROT_WRITE);
    if (atomic) {
        if (!(addr & (size - 1))) {
            return rmw_in_word(cpu_env(cpu), addr, host, size, 0, size, update);
        }
        unsigned word_offset = addr & 7;
        if (word_offset + size <= 8) {
            return rmw_in_word(cpu_env(cpu), addr, host - word_offset, 8, word_offset * 8, size, update);
        }
        unsigned offset = addr & 15;
        if (offset + size <= 16 && host_atomic128_supported()) {
            return rmw_in_pair(cpu_env(cpu), addr, (AtomicPair*)(host - offset), offset * 8,
                               size, update);
        }
    }
#else
    x86_probe(cpu, addr, size, true);
#endif
    /* A split locked operand is serialized by the single guest CPU. */
    uint64_t old = cpu_ld(cpu, addr, size);
    X86RmwResult result = rmw_result(cpu_env(cpu), size, old, update);
    cpu_st(cpu, addr, size, result.value);
    x86_set_flags(cpu_env(cpu), result.flags);
    return old;
}

uint64_t x86_memory_rmw(DisasContext* ctx, Operand rm, unsigned size, X86Rmw update) {
    uint64_t addr = x86_operand_address(ctx, rm);
    bool atomic = ctx->lock || update.remote_atomic || update.op == X86_RMW_XCHG ||
                  update.op == X86_RMW_CMPCCXADD;
    uint64_t old = memory_rmw(ctx->cpu, addr, size, update, atomic);
    if (atomic) {
        interp_plugin_atomic(addr, size, update.op == X86_RMW_CMPXCHG ? AEMU_ATOMIC_CAS : AEMU_ATOMIC_RMW,
                             update.op != X86_RMW_CMPXCHG || old == update.compare);
    }
    return old;
}

void x86_execute_locked_primary(DisasContext* ctx, unsigned op) {
    unsigned size = (op & 1) ? ctx->op_size : 1;
    Operand rm;
    X86Rmw update;

    if (op < 0x38 && (op & 7) < 2) {
        rm = x86_decode_modrm(ctx);
        update = (X86Rmw){.op = op >> 3, .source = reg_read(ctx, reg_field(ctx, rm), size)};
    } else {
        switch (op) {
        case 0x80:
        case 0x81:
        case 0x82:
        case 0x83: {
            if (op == 0x82 && cpu_env(ctx->cpu)->long_mode) {
                x86_undefined_instruction(ctx->cpu);
            }
            rm = x86_decode_modrm(ctx);
            unsigned imm_size = op == 0x83 ? 1 : MIN(size, 4);
            if (rm.group == CMP) {
                x86_undefined_instruction(ctx->cpu);
            }
            update = (X86Rmw){.op = rm.group,
                              .source = sext(x86_fetch(ctx, imm_size), imm_size)};
            break;
        }
        case 0xf6:
        case 0xf7:
            rm = x86_decode_modrm(ctx);
            if (rm.group != 2 && rm.group != 3) {
                x86_undefined_instruction(ctx->cpu);
            }
            update = (X86Rmw){.op = rm.group == 2 ? X86_RMW_NOT : X86_RMW_NEG};
            break;
        case 0xfe:
        case 0xff:
            rm = x86_decode_modrm(ctx);
            if (rm.group > 1) {
                x86_undefined_instruction(ctx->cpu);
            }
            update = (X86Rmw){.op = rm.group == 0 ? X86_RMW_INC : X86_RMW_DEC};
            break;
        default:
            x86_undefined_instruction(ctx->cpu);
        }
    }
    if (!rm.mem) {
        x86_undefined_instruction(ctx->cpu);
    }
    x86_memory_rmw(ctx, rm, size, update);
}
