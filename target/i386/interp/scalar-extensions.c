/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bit-permute.h"
#include "qemu/host-atomic.h"
#include "qemu/crc32.h"
#include "insns.h"
#ifdef CONFIG_USER_ONLY
#include "linux-user/mmap.h"
#include <sys/mman.h>
#endif

void x86_decimal_adjust(DisasContext* ctx, unsigned opcode) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned ax = reg_read(ctx, R_AX, 2), al = (uint8_t)ax;
    bool low_adjust = (al & 15) > 9 || (x86_flags(a) & AF);
    bool carry = x86_flags(a) & CF;

    if (a->long_mode || ctx->lock) {
        x86_undefined_instruction(ctx->cpu);
    }
    switch (opcode) {
    case 0x27:
    case 0x2f: { /* DAA, DAS */
        bool subtract = opcode == 0x2f;
        bool high_adjust = al > 0x99 || carry;
        unsigned flags = low_adjust ? AF : 0;

        if (high_adjust || (subtract && low_adjust && al < 6)) {
            flags |= CF;
        }
        int adjustment = (low_adjust ? 6 : 0) + (high_adjust ? 0x60 : 0);
        al = (uint8_t)(subtract ? al - adjustment : al + adjustment);
        reg_write(ctx, R_AX, 1, al);
        x86_set_cc(a, flags | x86_szp_flags(al, 1));
        break;
    }
    case 0x37:
    case 0x3f: /* AAA, AAS */
        if (low_adjust) {
            ax += opcode == 0x37 ? 0x106 : -0x106;
        }
        reg_write(ctx, R_AX, 2, ax & 0xff0f);
        x86_update_flags(a, AF | CF, low_adjust ? AF | CF : 0);
        break;
    case 0xd4:
    case 0xd5: { /* AAM, AAD */
        unsigned radix = x86_fetch(ctx, 1);

        if (opcode == 0xd4) {
            if (!radix) {
                x86_fault(ctx->cpu, 0, 0);
            }
            ax = (al / radix) << 8 | al % radix;
        } else {
            ax = (uint8_t)(al + (ax >> 8) * radix);
        }
        reg_write(ctx, R_AX, 2, ax);
        x86_set_cc(a, x86_szp_flags(ax, 1));
        break;
    }
    }
}

void x86_execute_rao_int(DisasContext* ctx, unsigned prefix, unsigned width) {
    CPUState* cpu = ctx->cpu;
    if (!x86_has(cpu_env(cpu), X86_FEAT_RAO_INT) || ctx->lock) {
        x86_undefined_instruction(cpu);
    }
    Operand rm = x86_decode_modrm(ctx);
    if (!rm.mem) {
        x86_undefined_instruction(cpu);
    }
    if (x86_operand_address(ctx, rm) & (width - 1)) {
        x86_fault(cpu, 13, 0);
    }
    static const unsigned ops[] = {[X86_PREFIX_NONE] = ADD, [X86_PREFIX_66] = AND, [X86_PREFIX_F2] = OR, [X86_PREFIX_F3] = XOR};
    X86Rmw update = {.op = ops[prefix], .source = reg_read(ctx, reg_field(ctx, rm), width), .remote_atomic = true};
    x86_memory_rmw(ctx, rm, width, update);
}

bool x86_execute_scalar_0f38(DisasContext* ctx, unsigned opcode) {
#ifdef TARGET_X86_64
    if (opcode == 0xf8 && (ctx->rep == 0xf2 || ctx->rep == 0xf3)) {
        x86_execute_user_msr(ctx, ctx->rep == 0xf2 ? X86_PREFIX_F2 : X86_PREFIX_F3, false);
        return true;
    }
#endif
    if (opcode == 0xfc) {
        unsigned prefix = ctx->rep == 0xf2 ? X86_PREFIX_F2 : ctx->rep == 0xf3 ? X86_PREFIX_F3
                                                         : ctx->override_op   ? X86_PREFIX_66
                                                                              : X86_PREFIX_NONE;
        x86_execute_rao_int(ctx, prefix, ctx->rex & 8 ? 8 : 4);
        return true;
    }
    if (opcode == 0x8a || opcode == 0x8b) {
        CPUState* cpu = ctx->cpu;
        if (!x86_has(cpu_env(cpu), X86_FEAT_MOVRS) || !cpu_env(cpu)->long_mode || ctx->lock || ctx->rep) {
            x86_undefined_instruction(cpu);
        }
        Operand rm = x86_decode_modrm(ctx);
        if (!rm.mem) {
            x86_undefined_instruction(cpu);
        }
        unsigned width = opcode == 0x8a ? 1 : ctx->op_size;
        reg_write(ctx, reg_field(ctx, rm), width, x86_read_operand(ctx, rm, width));
        return true;
    }
    if (opcode == 0xf8 || opcode == 0xf9) {
        CPUState* cpu = ctx->cpu;
        bool copy_line = opcode == 0xf8;
        X86Feature feature = copy_line ? X86_FEAT_MOVDIR64B : X86_FEAT_MOVDIRI;
        if (!x86_has(cpu_env(cpu), feature) || ctx->lock || ctx->rep ||
            copy_line != ctx->override_op) {
            x86_undefined_instruction(cpu);
        }
        Operand rm = x86_decode_modrm(ctx);
        if (!rm.mem) {
            x86_undefined_instruction(cpu);
        }
        unsigned reg = reg_field(ctx, rm);
        if (copy_line) {
            Operand dst = {.offset = reg_read(ctx, reg, ctx->addr_size), .segment = S_ES};
            uint8_t line[64];
            uint64_t addr = x86_operand_address(ctx, dst);
            if (addr & (sizeof(line) - 1)) {
                x86_fault(cpu, 13, 0);
            }
            interp_load_bytes(cpu, x86_operand_address(ctx, rm), line, sizeof(line), MMU_DATA_LOAD);
            x86_probe(cpu, addr, sizeof(line), true);
            interp_store_bytes(cpu, addr, line, sizeof(line));
        } else {
            unsigned width = ctx->rex & 8 ? 8 : 4;
            x86_write_operand(ctx, rm, width, reg_read(ctx, reg, width));
        }
        return true;
    }
    if (opcode == 0xf6) { /* ADCX and ADOX use independent carry chains. */
        CPUArchState* a = cpu_env(ctx->cpu);
        unsigned carry = ctx->rep == 0xf3 ? OF : ctx->override_op && !ctx->rep ? CF
                                                                               : 0;

        if (!x86_has(a, X86_FEAT_ADX) || ctx->lock || !carry) {
            x86_undefined_instruction(ctx->cpu);
        }
        Operand rm = x86_decode_modrm(ctx);
        unsigned reg = reg_field(ctx, rm);
        unsigned n = (ctx->rex & 8) ? 8 : 4;
        __uint128_t sum = (__uint128_t)reg_read(ctx, reg, n) +
                          x86_read_operand(ctx, rm, n) + !!(x86_flags(a) & carry);

        x86_update_flags(a, carry, (sum >> (8 * n) ? carry : 0));
        reg_write(ctx, reg, n, sum);
        return true;
    }
    if (opcode != 0xf0 && opcode != 0xf1) {
        return false;
    }
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    bool crc = ctx->rep == 0xf2;
    if (ctx->lock || (!crc && ctx->rep) ||
        !x86_has(a, crc ? X86_FEAT_SSE42 : X86_FEAT_MOVBE)) {
        x86_undefined_instruction(cpu);
    }
    Operand rm = x86_decode_modrm(ctx);
    unsigned reg = reg_field(ctx, rm);
    unsigned n = ctx->op_size;

    if (crc) {
        uint64_t value = x86_read_operand(ctx, rm, opcode == 0xf0 ? 1 : n);
        uint32_t result = crc32_update_le(x86_gpr(a, reg), value, opcode == 0xf0 ? 1 : n,
                                          crc32_castagnoli);
        reg_write(ctx, reg, 4, result);
    } else {
        if (!rm.mem) {
            x86_undefined_instruction(cpu);
        }
        uint64_t value = opcode == 0xf0 ? x86_read_operand(ctx, rm, n) : reg_read(ctx, reg, n);
        switch (n) {
        case 2:
            value = bswap16(value);
            break;
        case 4:
            value = bswap32(value);
            break;
        default:
            value = bswap64(value);
            break;
        }
        if (opcode == 0xf0) {
            reg_write(ctx, reg, n, value);
        } else {
            x86_write_operand(ctx, rm, n, value);
        }
    }
    return true;
}

void x86_cmpxchg16b(DisasContext* ctx, Operand operand) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    uint64_t addr = x86_operand_address(ctx, operand);
    uint64_t expected[] = {x86_gpr(a, R_AX), x86_gpr(a, R_DX)};
    uint64_t desired[] = {x86_gpr(a, R_BX), x86_gpr(a, R_CX)};
    uint64_t old[2];

    if (!x86_has(a, X86_FEAT_CX16) || (ctx->rex & 4) || ctx->rep || ctx->override_op) {
        x86_undefined_instruction(cpu);
    }
    if (addr & 15) {
        x86_fault(cpu, 13, 0);
    }
    void* host = NULL;
    if (ctx->lock && host_atomic128_supported()) {
#ifdef CONFIG_USER_ONLY
        host = linux_user_access(cpu, addr, 16, PROT_READ | PROT_WRITE);
#else
        uint64_t phys = interp_translate(cpu, addr, MMU_DATA_STORE);
        host = interp_phys_ptr(cpu, phys, 16, true);
#endif
    }
    if (host) {
        AtomicPair e = {cpu_to_le64(expected[0]), cpu_to_le64(expected[1])};
        AtomicPair d = {cpu_to_le64(desired[0]), cpu_to_le64(desired[1])};
        AtomicPair observed = host_atomic_cas_pair(host, e, d);
        old[0] = le64_to_cpu(observed.lo);
        old[1] = le64_to_cpu(observed.hi);
    } else {
        x86_probe(cpu, addr, 16, true);
        interp_load_words(cpu, addr, old, 16);
    }
    /* A mismatch also performs a write cycle, but the exchange failed. */
    bool equal = expected[0] == old[0] && expected[1] == old[1];
    uint64_t* written = equal ? desired : old;
    if (host) {
        interp_plugin_value(addr, ((__uint128_t)old[1] << 64) | old[0], 16, false);
        interp_plugin_value(addr, ((__uint128_t)written[1] << 64) | written[0], 16, true);
    } else {
        interp_store_words(cpu, addr, written, 16);
    }
    if (ctx->lock) {
        interp_plugin_atomic(addr, 16, AEMU_ATOMIC_CAS, equal);
    }
    x86_update_flags(a, ZF, equal ? ZF : 0);
    if (!equal) {
        x86_set_gpr(a, R_AX, old[0]);
        x86_set_gpr(a, R_DX, old[1]);
    }
}

#ifdef TARGET_X86_64
bool x86_execute_cmpccxadd(DisasContext* ctx, const X86Vex* vex) {
    if (vex->map != 2 || (vex->opcode & 0xf0) != 0xe0) {
        return false;
    }
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (!a->long_mode || !x86_has(a, X86_FEAT_CMPCCXADD) || vex->vector256 ||
        vex->prefix != X86_PREFIX_66) {
        x86_undefined_instruction(cpu);
    }
    Operand rm = x86_decode_modrm(ctx);
    if (!rm.mem) {
        x86_undefined_instruction(cpu);
    }
    unsigned size = vex->wide ? 8 : 4;
    uint64_t address = x86_canonical_operand_address(ctx, rm, size);
    if ((address & (size - 1)) && (a->cr[0] & (1U << 18)) &&
        (x86_flags(a) & (1U << 18)) && x86_cpl(a) == 3) {
        /* A page fault has priority over an alignment-check fault. */
        x86_probe(cpu, address, size, true);
        x86_fault(cpu, 17, 0);
    }
    unsigned reg = reg_field(ctx, rm);
    X86Rmw update = {
        .op = X86_RMW_CMPCCXADD,
        .condition = vex->opcode & 15,
        .compare = reg_read(ctx, reg, size),
        .source = reg_read(ctx, vex->vvvv, size),
    };
    reg_write(ctx, reg, size, x86_memory_rmw(ctx, rm, size, update));
    return true;
}
#endif

bool x86_execute_bmi(DisasContext* ctx, const X86Vex* vex) {
    bool rotate = vex->map == 3 && vex->opcode == 0xf0;
    if (!rotate && (vex->map != 2 || vex->opcode < 0xf2 ||
                    vex->opcode > 0xf7 || vex->opcode == 0xf4)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned pp = vex->prefix;
    unsigned op = vex->opcode;
    unsigned n = a->long_mode && vex->wide ? 8 : 4, bits = n * 8;
    unsigned dst = vex->vvvv;
    unsigned reg;
    uint64_t input, control, result, flags = 0;
    bool write_flags = false;

    /* ANDN, BLS* and BEXTR are BMI1. The other VEX integer forms use BMI2. */
    bool bmi1 = op == 0xf2 || op == 0xf3 || (op == 0xf7 && !pp);
    if (!x86_has(a, bmi1 ? X86_FEAT_BMI1 : X86_FEAT_BMI2) || vex->vector256 ||
        (rotate && (pp != X86_PREFIX_F2 || dst)) ||
        (!rotate && ((op < 0xf5 && pp) ||
                     (op == 0xf5 && pp == X86_PREFIX_66) ||
                     (op == 0xf6 && pp != X86_PREFIX_F2)))) {
        x86_undefined_instruction(ctx->cpu);
    }
    Operand rm = x86_decode_modrm(ctx);
    if ((!rm.mem && (ctx->rex & X86_REX_X4)) ||
        (!rotate && op == 0xf3 && ((ctx->rex & (4 | X86_REX_R4)) || rm.group < 1 || rm.group > 3))) {
        x86_undefined_instruction(ctx->cpu);
    }
    reg = reg_field(ctx, rm);
    control = rotate ? x86_fetch(ctx, 1) : reg_read(ctx, dst, n);
    input = x86_read_operand(ctx, rm, n);

    if (rotate) {
        result = insn_ror(input, control, bits);
        reg_write(ctx, reg, n, result);
        return true;
    }

    switch (op) {
    case 0xf2: /* ANDN */
        result = input & ~control;
        write_flags = true;
        break;
    case 0xf3: /* BLSR, BLSMSK, BLSI */
        if (rm.group == 1) {
            result = input & (input - 1);
        } else if (rm.group == 2) {
            result = input ^ (input - 1);
        } else {
            result = input & -input;
        }
        flags = (rm.group == 3 ? input != 0 : input == 0) ? CF : 0;
        write_flags = true;
        reg = dst;
        break;
    case 0xf5:
        if (pp) { /* PEXT / PDEP */
            result = pp == X86_PREFIX_F2 ? bit_deposit_mask(control, input) : bit_extract_mask(control, input);
        } else { /* BZHI */
            unsigned index = (uint8_t)control;
            result = index < bits ? input & ((UINT64_C(1) << index) - 1) : input;
            flags = index >= bits ? CF : 0;
            write_flags = true;
        }
        break;
    case 0xf6: { /* MULX */
        __uint128_t product = (__uint128_t)reg_read(ctx, R_DX, n) * input;
        reg_write(ctx, dst, n, product);
        result = product >> bits;
        break;
    }
    default: /* BEXTR, SHLX, SARX, SHRX */
        if (pp == X86_PREFIX_NONE) {
            unsigned start = (uint8_t)control;
            unsigned len = (uint8_t)(control >> 8);
            result = start < bits ? input >> start : 0;
            if (len < bits) {
                result &= (UINT64_C(1) << len) - 1;
            }
            write_flags = true;
        } else {
            unsigned shift = control & (bits - 1);
            if (pp == X86_PREFIX_66) {
                result = input << shift;
            } else if (pp == X86_PREFIX_F3) {
                result = sext(input, n) >> shift;
            } else {
                result = input >> shift;
            }
        }
        break;
    }
    if (write_flags) {
        x86_set_cc(a, flags | x86_szp_flags(result, n));
    }
    reg_write(ctx, reg, n, result);
    return true;
}
