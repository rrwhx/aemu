/* SPDX-License-Identifier: GPL-2.0-or-later */
/* A64 atomics and ordered accesses on little-endian guest memory. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/host-atomic.h"
#include "exec/interp-memory.h"
#include "exec/interp-runtime.h"
#include "insns.h"

#ifdef CONFIG_USER_ONLY
#include "linux-user/mmap.h"
#include <sys/mman.h>
#else
#include "hw/core/interp-machine.h"
#endif

uint64_t a64_atomic_address(DisasContext* ctx, unsigned rn, int offset,
                            unsigned size, bool store, bool ordered) {
    CPUState* cpu = ctx->cpu;
    uint64_t addr = reg_sp(cpu_env(cpu), rn) + offset;
#ifdef CONFIG_USER_ONLY
    addr = aarch64_untag_user(addr);
#endif

    a64_check_sp(cpu, rn);
    bool misaligned = (addr & (size - 1)) != 0;
    if (misaligned && size < 16 && dc_isar_feature(aa64_lse2, ctx) && !(cpu_env(cpu)->sctlr & 2)) {
        /* SCTLR_EL1.nAA relaxes the granule check for ordered accesses. */
        misaligned = (addr & 15) + size > 16 && !(ordered && (cpu_env(cpu)->sctlr & (1u << 6)));
#ifndef CONFIG_USER_ONLY
        if (!misaligned) {
            MMUAccessType access = store ? MMU_DATA_STORE : MMU_DATA_LOAD;
            misaligned = !a64_atomic_normal_memory(cpu, addr, access);
            /* An ordered access with nAA enabled may span two pages. */
            if (!misaligned && (addr & 0xfff) + size > 0x1000) {
                misaligned = !a64_atomic_normal_memory(cpu, (addr | 0xfff) + 1, access);
            }
        }
#endif
    }
    if (misaligned) {
        a64_alignment_fault(cpu, addr, store, false);
    }
    return addr;
}

static void* atomic_write_ptr(CPUState* cpu, uint64_t addr, unsigned size) {
#ifdef CONFIG_USER_ONLY
    return linux_user_access(cpu, addr, size, PROT_WRITE);
#else
    uint64_t pa = interp_translate(cpu, addr, MMU_DATA_STORE);
    void* host = interp_phys_ptr(cpu, pa, size, true);
    if (!host) {
        if (interp_is_core(cpu)) {
            interp_core_access_fault(cpu, AEMU_CORE_ADDRESS_PHYSICAL, pa);
        }
        /* This board's devices do not implement atomic read-modify-write. */
        interp_mmio_fault(cpu, addr, pa, size, MMU_DATA_STORE);
    }
    return host;
#endif
}

static __uint128_t cas_pair(void* host, __uint128_t expected, __uint128_t desired) {
    AtomicPair e = {cpu_to_le64(expected), cpu_to_le64(expected >> 64)};
    AtomicPair d = {cpu_to_le64(desired), cpu_to_le64(desired >> 64)};
    AtomicPair old = interp_cas_pair(host, e, d);

    return (__uint128_t)le64_to_cpu(old.hi) << 64 | le64_to_cpu(old.lo);
}

/* LSE2 accesses may lie anywhere within an aligned 16-byte granule. */
static __uint128_t atomic_cas(void* host, unsigned size, __uint128_t expect, __uint128_t new) {
    unsigned offset = (uintptr_t)host & 15;

    if (size == 16) {
        return cas_pair(host, expect, new);
    }
    if (!(offset & (size - 1))) {
        uint64_t old = expect;
        host_atomic_cas_le(host, size, &old, new);
        return old;
    }

    __uint128_t word_mask = ones(size * 8);
    unsigned shift = offset * 8;
    __uint128_t mask = word_mask << shift;
    void* base = (uint8_t*)host - offset;
    __uint128_t word = cas_pair(base, 0, 0);

    for (;;) {
        __uint128_t observed = (word >> shift) & word_mask;
        if (observed != expect) {
            return observed;
        }
        __uint128_t changed = (word & ~mask) | (new << shift);
        __uint128_t old = cas_pair(base, word, changed);
        if (old == word) {
            return observed;
        }
        word = old;
    }
}

#ifdef CONFIG_USER_ONLY
static __uint128_t atomic_load(CPUState* cpu, uint64_t addr, unsigned size) {
    uint8_t* host = linux_user_access(cpu, addr, size, PROT_READ);

    if (size < 16 && !(addr & (size - 1))) {
        return host_atomic_load_le(host, size);
    }
    unsigned offset = addr & 15;
    if (size < 16 && (offset & 7) + size <= 8) {
        unsigned in_word = offset & 7;
        uint64_t word = host_atomic_load_le(host - in_word, 8);
        return (word >> (in_word * 8)) & ones(size * 8);
    }
    __uint128_t word;
    if (host_atomic128_supported() && linux_user_host(cpu, addr - offset, 16, PROT_WRITE)) {
        word = cas_pair(host - offset, 0, 0);
    } else {
        /* Read-only mappings cannot be read with a writeback CAS. */
        uint64_t lo = host_atomic_load_le(host - offset, 8);
        uint64_t hi = host_atomic_load_le(host - offset + 8, 8);
        word = (__uint128_t)hi << 64 | lo;
    }
    return size == 16 ? word : (word >> (offset * 8)) & ones(size * 8);
}
#endif

static __uint128_t pair_value(uint64_t lo, uint64_t hi, unsigned size) {
    return (__uint128_t)hi << (size * 8) | (lo & ones(size * 8));
}

static void put_pair(CPUArchState* a, unsigned lo, unsigned hi, unsigned size, __uint128_t v) {
    putreg(a, lo, (uint64_t)v & ones(size * 8), 64);
    putreg(a, hi, v >> (size * 8), 64);
}

bool a64_ordered(DisasContext* ctx, unsigned rn, unsigned rt, int offset,
                 unsigned size, bool load, bool sign, bool ext) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    uint64_t addr = a64_atomic_address(ctx, rn, offset, size, !load, true);

    if (load) {
#ifdef CONFIG_USER_ONLY
        uint64_t data = atomic_load(cpu, addr, size);
        interp_plugin_value(addr, data, size, false);
#else
        uint64_t data = cpu_ld(cpu, addr, size);
#endif
        putreg(a, rt, sign ? (uint64_t)sext(data, size * 8) : data, ext ? 32 : 64);
    } else {
        uint64_t value = reg(a, rt) & ones(size * 8);
#ifdef CONFIG_USER_ONLY
        void* host = atomic_write_ptr(cpu, addr, size);
        if (!(addr & (size - 1))) {
            host_atomic_store_le(host, size, value);
        } else {
            uint64_t old = 0, seen;
            do {
                seen = old;
                old = atomic_cas(host, size, seen, value);
            } while (old != seen);
        }
        interp_plugin_value(addr, value, size, true);
#else
        cpu_st(cpu, addr, size, value);
#endif
        a->exclusive_size = 0;
    }
    return true;
}

#ifdef CONFIG_USER_ONLY
bool a64_user_exclusive(DisasContext* ctx, arg_stxr* p, bool load, bool pair) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    unsigned size = 1U << p->sz, total = size << pair;
    uint64_t addr = aarch64_untag_user(reg_sp(a, p->rn));
    bool match = a->exclusive == addr && a->exclusive_size == (int)total;

    if (load) {
        addr = a64_atomic_address(ctx, p->rn, 0, total, false, false);
        __uint128_t data = atomic_load(cpu, addr, total);
        interp_plugin_value(addr, data, total, false);
        if (pair) {
            put_pair(a, p->rt, p->rt2, size, data);
        } else {
            putreg(a, p->rt, data, 64);
        }
        interp_plugin_atomic(addr, total, AEMU_ATOMIC_LR, true);
        a->exclusive = addr;
        a->exclusive_size = total;
        a->exclusive_data[0] = data;
        a->exclusive_data[1] = data >> 64;
    } else {
        a->exclusive_size = 0;
        if (match) {
            void* host = atomic_write_ptr(cpu, addr, total);
            __uint128_t old = pair_value(a->exclusive_data[0], a->exclusive_data[1], 8);
            __uint128_t value = reg(a, p->rt) & ones(size * 8);
            if (pair) {
                value = pair_value(value, reg(a, p->rt2), size);
            }
            match = atomic_cas(host, total, old, value) == old;
            if (match) {
                interp_plugin_value(addr, value, total, true);
            }
        }
        interp_plugin_atomic(addr, total, AEMU_ATOMIC_SC, match);
        putreg(a, p->rs, !match, 32);
    }
    return true;
}
#endif

static bool compare_exchange(DisasContext* ctx, unsigned rs, unsigned rt,
                             unsigned rn, unsigned size, bool pair) {
    if (!dc_isar_feature(aa64_lse, ctx) || (pair && ((rs | rt) & 1))) {
        return false;
    }
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    unsigned total = size << pair;
    uint64_t addr = a64_atomic_address(ctx, rn, 0, total, true, false);
    void* host = atomic_write_ptr(cpu, addr, total);
    __uint128_t expected = reg(a, rs) & ones(size * 8);
    __uint128_t value = reg(a, rt) & ones(size * 8);

    if (pair) {
        expected = pair_value(expected, reg(a, rs + 1), size);
        value = pair_value(value, reg(a, rt + 1), size);
    }
    __uint128_t old = atomic_cas(host, total, expected, value);
    interp_plugin_value(addr, old, total, false);
    if (old == expected) {
        interp_plugin_value(addr, value, total, true);
    }
    interp_plugin_atomic(addr, total, AEMU_ATOMIC_CAS, old == expected);
    if (pair) {
        put_pair(a, rs, rs + 1, size, old);
    } else {
        putreg(a, rs, old, 64);
    }
    return true;
}

TRANS(CAS, compare_exchange(ctx, p->rs, p->rt, p->rn, 1U << p->sz, false))
TRANS(CASP, compare_exchange(ctx, p->rs, p->rt, p->rn, 1U << p->sz, true))

typedef enum AtomicOp {
    ATOMIC_SWAP,
    ATOMIC_ADD,
    ATOMIC_CLEAR,
    ATOMIC_XOR,
    ATOMIC_SET,
    ATOMIC_SMAX,
    ATOMIC_SMIN,
    ATOMIC_UMAX,
    ATOMIC_UMIN,
} AtomicOp;

static __uint128_t atomic_result(AtomicOp op, __uint128_t old, __uint128_t src, unsigned size) {
    unsigned bits = size * 8;

    switch (op) {
    case ATOMIC_SWAP:
        return src;
    case ATOMIC_ADD:
        return (old + src) & ones(bits);
    case ATOMIC_CLEAR:
        return old & ~src;
    case ATOMIC_XOR:
        return old ^ src;
    case ATOMIC_SET:
        return old | src;
    case ATOMIC_SMAX:
        return sext(old, bits) > sext(src, bits) ? old : src;
    case ATOMIC_SMIN:
        return sext(old, bits) < sext(src, bits) ? old : src;
    case ATOMIC_UMAX:
        return MAX(old, src);
    case ATOMIC_UMIN:
        return MIN(old, src);
    }
    g_assert_not_reached();
}

static bool atomic_rmw(DisasContext* ctx, unsigned rn, unsigned rs, unsigned rt,
                       unsigned rt2, unsigned size, AtomicOp op) {
    bool pair = size == 16;
    if (!(pair ? dc_isar_feature(aa64_lse128, ctx) : dc_isar_feature(aa64_lse, ctx)) ||
        (pair && (rt == 31 || rt2 == 31 || rt == rt2))) {
        return false;
    }

    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    uint64_t addr = a64_atomic_address(ctx, rn, 0, size, true, false);
    void* host = atomic_write_ptr(cpu, addr, size);
    __uint128_t src = pair ? pair_value(reg(a, rt), reg(a, rt2), 8)
                           : reg(a, rs) & ones(size * 8);
    __uint128_t old = 0, seen, value;

    do {
        seen = old;
        value = atomic_result(op, seen, src, size);
        old = atomic_cas(host, size, seen, value);
    } while (old != seen);
    interp_plugin_value(addr, old, size, false);
    interp_plugin_value(addr, value, size, true);
    interp_plugin_atomic(addr, size, AEMU_ATOMIC_RMW, true);

    if (pair) {
        put_pair(a, rt, rt2, 8, old);
    } else {
        putreg(a, rt, old, 64);
    }
    return true;
}

#define ATOMIC(name, op) \
    TRANS(name, atomic_rmw(ctx, p->rn, p->rs, p->rt, 31, 1U << p->sz, ATOMIC_##op))
#define ATOMIC_PAIR(name, op) \
    TRANS(name, atomic_rmw(ctx, p->rn, 31, p->rt, p->rt2, 16, ATOMIC_##op))

ATOMIC(LDADD, ADD)
ATOMIC(LDCLR, CLEAR)
ATOMIC(LDEOR, XOR)
ATOMIC(LDSET, SET)
ATOMIC(LDSMAX, SMAX)
ATOMIC(LDSMIN, SMIN)
ATOMIC(LDUMAX, UMAX)
ATOMIC(LDUMIN, UMIN)
ATOMIC(SWP, SWAP)
ATOMIC_PAIR(LDCLRP, CLEAR)
ATOMIC_PAIR(LDSETP, SET)
ATOMIC_PAIR(SWPP, SWAP)

TRANS(LDAPR, dc_isar_feature(aa64_rcpc, ctx) &&
                 a64_ordered(ctx, p->rn, p->rt, 0, 1U << p->sz, true, false, false))
TRANS(LDAPR_i, dc_isar_feature(aa64_rcpc2, ctx) &&
                   a64_ordered(ctx, p->rn, p->rt, p->imm, 1U << p->sz, true, p->sign, p->ext))
TRANS(STLR_i, dc_isar_feature(aa64_rcpc2, ctx) &&
                  a64_ordered(ctx, p->rn, p->rt, p->imm, 1U << p->sz, false, false, false))
