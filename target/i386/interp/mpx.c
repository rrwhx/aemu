/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "insns.h"

uint64_t x86_mpx_config(const CPUArchState* a) {
    if (!(a->cr[4] & X86_CR4_OSXSAVE) || (a->xcr0 & X86_XSTATE_MPX) != X86_XSTATE_MPX) {
        return 0;
    }
    return x86_cpl(a) == 3 ? a->bndcfgu : a->bndcfgs;
}

void x86_mpx_branch_update(CPUArchState* a) {
    if ((x86_mpx_config(a) & 3) == 1) {
        memset(a->bounds, 0, sizeof(a->bounds));
    }
}

static uint64_t mpx_address(CPUState* cpu, int segment, uint64_t offset, unsigned size) {
    const CPUArchState* a = cpu_env(cpu);
    const X86Segment* seg = &a->seg[segment];
    uint64_t addr = linear_address(a, segment, offset);
    if (a->long_mode) {
        uint64_t last = addr + size - 1;
        if (last < addr || x86_canonicalize(a, addr) != addr || x86_canonicalize(a, last) != last) {
            x86_fault(cpu, segment == S_SS ? 12 : 13, 0);
        }
    } else {
        bool expand_down = (seg->attr & 0x1c) == 0x14;
        uint64_t maximum = seg->attr & 0x4000 ? UINT32_MAX : UINT16_MAX;
        bool outside = expand_down ? offset <= seg->limit || offset + size - 1 > maximum
                                   : offset + size - 1 > seg->limit;
        if (outside || ((a->cr[0] & 1) && !(x86_flags(a) & (1 << 17)) && !(seg->selector & ~3U))) {
            x86_fault(cpu, segment == S_SS ? 12 : 13, 0);
        }
    }
    return addr;
}

static void bound_table_access(CPUState* cpu, bool store, uint64_t config, uint64_t base,
                               uint64_t pointer, uint64_t bounds[2]) {
    CPUArchState* a = cpu_env(cpu);
    unsigned width = a->long_mode ? 8 : 4;
    unsigned page_shift = a->long_mode ? 20 : 12;
    unsigned pointer_shift = a->long_mode ? 3 : 2;
    base &= a->long_mode ? UINT64_C(0xffffffffffff) : UINT32_MAX;
    uint64_t entry = ((config & ~UINT64_C(0xfff)) + ((base >> page_shift) * width)) & mask(width);
    if (a->long_mode && x86_canonicalize(a, entry) != entry) {
        x86_fault(cpu, 13, 0);
    }
    uint64_t directory = cpu_ld(cpu, entry, width);
    if (!(directory & 1)) {
        a->bndstatus = entry | 2;
        x86_fault(cpu, 5, 0);
    }
    /* A table entry is four times the size of a pointer. */
    uint64_t offset = ((base & ((UINT64_C(1) << page_shift) - 1)) >> pointer_shift) * 4 * width;
    uint64_t table = ((directory & ~(uint64_t)(width - 1)) + offset) & mask(width);
    uint64_t addr = mpx_address(cpu, S_DS, table, 3 * width);
    if (store) {
        x86_probe(cpu, addr, 3 * width, true);
        cpu_st(cpu, addr, width, bounds[0]);
        cpu_st(cpu, addr + width, width, bounds[1]);
        cpu_st(cpu, addr + 2 * width, width, pointer);
    } else {
        uint64_t lower = cpu_ld(cpu, addr, width);
        uint64_t upper = cpu_ld(cpu, addr + width, width);
        bool matches = cpu_ld(cpu, addr + 2 * width, width) == pointer;
        bounds[0] = matches ? lower : 0;
        bounds[1] = matches ? upper : 0;
    }
}

void x86_execute_mpx(DisasContext* ctx, unsigned opcode) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    unsigned byte = x86_fetch(ctx, 1);
    bool store = opcode == 0x1b;
    bool mib = !ctx->rep && !ctx->override_op;
    bool make = store && ctx->rep == 0xf3;
    unsigned width = a->long_mode ? 8 : 4;
    uint64_t config = x86_mpx_config(a);
    if (ctx->lock) {
        x86_undefined_instruction(cpu);
    }
    if (!(config & 1) || (byte >= 0xc0 && (mib || make))) {
        x86_decode_modrm_byte(ctx, byte);
        return;
    }
    if (a->long_mode) {
        ctx->addr_size = 8; /* MPX memory operands ignore 67h in 64-bit mode. */
    } else if (byte < 0xc0 && ctx->addr_size == 2) {
        x86_undefined_instruction(cpu);
    }
    uint64_t base, pointer;
    Operand rm = x86_decode_mpx_operand(ctx, byte, mib, &base, &pointer);
    unsigned reg = reg_field(ctx, rm);
    bool move = !ctx->rep && ctx->override_op;
    if (reg >= ARRAY_SIZE(a->bounds) || (move && !rm.mem && rm.reg >= ARRAY_SIZE(a->bounds)) ||
        ((mib || make) && rm.rip_relative)) {
        x86_undefined_instruction(cpu);
    }
    uint64_t* bounds = a->bounds[reg];
    uint64_t offset = (rm.offset + (rm.rip_relative ? ctx->ip : 0)) & mask(width);

    if (mib) {
        uint64_t linear = linear_address(a, rm.segment, offset);
        bound_table_access(cpu, store, config, linear, pointer, bounds);
    } else if (make) {
        if (a->long_mode && x86_canonicalize(a, offset) != offset) {
            x86_fault(cpu, rm.segment == S_SS ? 12 : 13, 0);
        }
        bounds[0] = base;
        bounds[1] = ~offset & mask(width);
    } else if (move) {
        if (!rm.mem) {
            uint64_t* dst = store ? a->bounds[rm.reg] : bounds;
            const uint64_t* src = store ? bounds : a->bounds[rm.reg];
            dst[0] = src[0];
            dst[1] = src[1];
        } else {
            uint64_t addr = mpx_address(cpu, rm.segment, offset, 2 * width);
            if (store) {
                x86_probe(cpu, addr, 2 * width, true);
                cpu_st(cpu, addr, width, bounds[0]);
                cpu_st(cpu, addr + width, width, bounds[1]);
            } else {
                uint64_t lower = cpu_ld(cpu, addr, width);
                bounds[1] = cpu_ld(cpu, addr + width, width);
                bounds[0] = lower;
            }
        }
    } else {
        uint64_t value = rm.mem ? offset : reg_read(ctx, rm.reg, width);
        uint64_t upper = (store ? bounds[1] : ~bounds[1]) & mask(width);
        if (ctx->rep == 0xf3 ? value < bounds[0] : value > upper) {
            a->bndstatus = 1;
            x86_fault(cpu, 5, 0);
        }
    }
}
