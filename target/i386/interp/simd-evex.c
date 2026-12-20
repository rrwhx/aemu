/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "sse2.h"

static void avx512_check(CPUState* cpu) {
    const CPUArchState* a = cpu_env(cpu);
    if (!x86_has(a, X86_FEAT_AVX512F) || (a->xcr0 & X86_XSTATE_ZMM) != X86_XSTATE_ZMM) {
        x86_undefined_instruction(cpu);
    }
    x86_avx_check(cpu);
}

bool x86_execute_opmask(DisasContext* ctx, const X86Vex* vex) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    unsigned op = vex->opcode, prefix = vex->prefix;
    if (!x86_has(a, X86_FEAT_AVX512F)) {
        return false;
    }

    bool shift = vex->map == 3 && prefix == X86_PREFIX_66 && op >= 0x30 && op <= 0x33;
    bool move = vex->map == 1 && op >= 0x90 && op <= 0x93;
    bool binary = false;
    if (!shift && !move) {
        if (vex->map != 1) {
            return false;
        }
        switch (op) {
        case 0x41:
        case 0x42:
        case 0x45:
        case 0x46:
        case 0x47:
        case 0x4a:
        case 0x4b:
            binary = true;
            break;
        case 0x44:
        case 0x98:
        case 0x99:
            break;
        default:
            return false;
        }
    }

    unsigned width;
    if (shift) {
        width = (op & 1 ? 4U : 1U) << vex->wide;
    } else if (move && op >= 0x92 && prefix == X86_PREFIX_F2) {
        width = vex->wide ? 8 : 4;
    } else if (prefix == X86_PREFIX_66 || prefix == X86_PREFIX_NONE) {
        if (move && op >= 0x92 && vex->wide) {
            return false;
        }
        width = (prefix == X86_PREFIX_66 ? 1U : 2U) << (2 * vex->wide);
        if (op == 0x4b && vex->wide) {
            if (prefix != X86_PREFIX_NONE) {
                return false;
            }
            width = 4;
        }
    } else {
        return false;
    }

    X86Feature feature = X86_FEAT_AVX512F;
    if (width >= 4 || (op == 0x4b && width == 2)) {
        feature = X86_FEAT_AVX512BW;
    } else if (op != 0x4b && (width == 1 || op == 0x4a || op == 0x99)) {
        feature = X86_FEAT_AVX512DQ;
    }
    if (!x86_has(a, feature) || binary != vex->vector256 ||
        (binary ? vex->vvvv >= 8 : vex->vvvv != 0)) {
        return false;
    }

    Operand rm = x86_decode_modrm(ctx);
    unsigned reg = reg_field(ctx, rm);
    if ((!move && rm.mem) || (op == 0x91 && !rm.mem) || (move && op >= 0x92 && rm.mem) ||
        (op != 0x93 && reg >= 8) || (op != 0x92 && !rm.mem && rm.reg >= 8) ||
        (move && op >= 0x92 && width == 8 && !a->long_mode)) {
        x86_undefined_instruction(cpu);
    }
    unsigned count = shift ? x86_fetch(ctx, 1) : 0;
    avx512_check(cpu);
    uint64_t bits = mask(width);
    if (shift) {
        uint64_t value = x86_kreg(a, rm.reg) & bits;
        x86_set_kreg(a, reg, count >= 8 * width ? 0 : op & 2 ? (value << count) & bits
                                                             : value >> count);
        return true;
    }
    uint64_t value = 0;
    uint64_t src = binary ? x86_kreg(a, vex->vvvv) & bits : 0;
    switch (op) {
    case 0x41:
        value = src & x86_kreg(a, rm.reg);
        break; /* KAND */
    case 0x42:
        value = ~src & x86_kreg(a, rm.reg);
        break; /* KANDN */
    case 0x44:
        value = ~x86_kreg(a, rm.reg);
        break; /* KNOT */
    case 0x45:
        value = src | x86_kreg(a, rm.reg);
        break; /* KOR */
    case 0x46:
        value = ~(src ^ x86_kreg(a, rm.reg));
        break; /* KXNOR */
    case 0x47:
        value = src ^ x86_kreg(a, rm.reg);
        break; /* KXOR */
    case 0x4a:
        value = src + x86_kreg(a, rm.reg);
        break; /* KADD */
    case 0x4b: /* KUNPCK takes two half-width inputs. */
        value = (src << (8 * width)) | (x86_kreg(a, rm.reg) & bits);
        bits = mask(2 * width);
        break;
    case 0x90: /* KMOV k, k/m */
        value = rm.mem ? x86_read_operand(ctx, rm, width) : x86_kreg(a, rm.reg);
        break;
    case 0x91: /* KMOV m, k */
        x86_write_operand(ctx, rm, width, x86_kreg(a, reg));
        return true;
    case 0x92: /* KMOV k, GPR */
        value = reg_read(ctx, rm.reg, MAX(4, width));
        break;
    case 0x93: /* KMOV GPR, k */
        reg_write(ctx, reg, MAX(4, width), x86_kreg(a, rm.reg) & bits);
        return true;
    case 0x98: /* KORTEST */
        value = (x86_kreg(a, reg) | x86_kreg(a, rm.reg)) & bits;
        x86_set_cc(a, (value == bits ? CF : 0) | (!value ? ZF : 0));
        return true;
    case 0x99: /* KTEST */
        value = x86_kreg(a, rm.reg) & bits;
        x86_set_cc(a, (!(~x86_kreg(a, reg) & value) ? CF : 0) |
                          (!(x86_kreg(a, reg) & value) ? ZF : 0));
        return true;
    }
    x86_set_kreg(a, reg, value & bits);
    return true;
}

static uint64_t evex_address(DisasContext* ctx, Operand rm, unsigned alignment) {
    uint64_t addr = x86_operand_address(ctx, rm);
    if (alignment && (addr & (alignment - 1))) {
        x86_fault(ctx->cpu, 13, 0);
    }
    return addr;
}

static uint64_t evex_full_mask(unsigned bytes, unsigned lane) {
    return bytes ? UINT64_MAX >> (64 - bytes / lane) : 0;
}

static unsigned evex_vector_bytes(const CPUArchState* a, unsigned p2) {
    unsigned length = (p2 >> 5) & 3;
    if (length == 3 || (length < 2 && !x86_has(a, X86_FEAT_AVX512VL))) {
        return 0;
    }
    return 16U << length;
}

static Operand evex_modrm(DisasContext* ctx, unsigned p0, unsigned modrm, unsigned disp8_scale) {
    ctx->rex = x86_evex_rex(p0, modrm);
    return x86_decode_modrm_scaled(ctx, modrm, disp8_scale);
}

static Operand evex_apx_memory_modrm(DisasContext* ctx, const X86Evex* evex,
                                     unsigned modrm, unsigned disp8_scale) {
    bool apx = modrm < 0xc0 && x86_apx_enabled(cpu_env(ctx->cpu));
    unsigned b4 = evex->p0 & 8 ? X86_REX_B4 : 0;
    unsigned x4 = evex->p1 & 4 ? 0 : X86_REX_X4;
    if (!apx && (b4 || x4)) {
        x86_undefined_instruction(ctx->cpu);
    }
    ctx->rex = x86_evex_rex(evex->p0, modrm) | b4 | x4;
    return x86_decode_modrm_scaled(ctx, modrm, disp8_scale);
}

static X86Vector evex_load(DisasContext* ctx, Operand rm, unsigned bytes, unsigned lane,
                           uint64_t active, unsigned alignment, bool broadcast) {
    if (!rm.mem) {
        return cpu_env(ctx->cpu)->vec[rm.reg];
    }
    X86Vector value = {0};
    if (active) {
        uint64_t addr = evex_address(ctx, rm, alignment);
        if (broadcast) {
            uint64_t element = cpu_ld(ctx->cpu, addr, lane);
            for (unsigned i = 0; i < bytes / lane; i++) {
                vec_put(&value, i, lane, element);
            }
        } else if (active == evex_full_mask(bytes, lane)) {
            interp_load_words(ctx->cpu, addr, value.q, bytes);
        } else {
            for (unsigned i = 0; i < bytes / lane; i++) {
                if (active & (UINT64_C(1) << i)) {
                    vec_put(&value, i, lane, cpu_ld(ctx->cpu, addr + i * lane, lane));
                }
            }
        }
    }
    return value;
}

static void evex_store(DisasContext* ctx, Operand rm, const X86Vector* value, unsigned bytes,
                       unsigned lane, uint64_t active, unsigned alignment, bool full_probe) {
    if (!active && !full_probe) {
        return;
    }
    uint64_t addr = evex_address(ctx, rm, alignment);
    bool store_all = active == evex_full_mask(bytes, lane);
    /* Probe before writing any elements so a fault leaves the store uncommitted. */
    if (store_all || full_probe) {
        x86_probe(ctx->cpu, addr, bytes, true);
    } else {
        for (uint64_t pending = active; pending; pending &= pending - 1) {
            x86_probe(ctx->cpu, addr + ctz64(pending) * lane, lane, true);
        }
    }
    if (store_all) {
        interp_store_words(ctx->cpu, addr, value->q, bytes);
    } else {
        for (uint64_t pending = active; pending; pending &= pending - 1) {
            unsigned i = ctz64(pending);
            cpu_st(ctx->cpu, addr + i * lane, lane, vec_lane(value, i, lane));
        }
    }
}

static void evex_write(CPUArchState* a, unsigned dest, X86Vector* value, unsigned bytes,
                       unsigned lane, uint64_t active, bool zero) {
    for (unsigned i = 0; i < bytes / lane; i++) {
        if (!(active & (UINT64_C(1) << i))) {
            vec_put(value, i, lane, zero ? 0 : vec_lane(x86_vec(a, dest), i, lane));
        }
    }
    x86_simd_write(a, dest, false, value, bytes);
}

#ifdef TARGET_X86_64
static bool execute_evex_bsr(DisasContext* ctx, const X86Evex* evex) {
    unsigned p0 = evex->p0, p1 = evex->p1, p2 = evex->p2;
    if ((p0 & 7) != 6 || evex->opcode != 0x95) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned prefix = p1 & 3;
    bool write = p1 & 0x80, full = prefix == X86_PREFIX_NONE;
    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    unsigned modrm = x86_fetch(ctx, 1);
    bool memory = modrm < 0xc0;
    if (prefix == X86_PREFIX_66 || (full ? !write : src != 0) ||
        (p2 & ~8U) != 0x40 || (modrm & 0x38) || (p0 & 0x90) != 0x90) {
        x86_undefined_instruction(ctx->cpu);
    }
    Operand rm = evex_apx_memory_modrm(ctx, evex, modrm, 64);
    x86_ace_check(ctx->cpu, true);
    unsigned half = prefix == X86_PREFIX_F2;
    uint64_t addr = memory ? x86_canonical_operand_address(ctx, rm, 64) : 0;
    if (write) {
        X86Vector value;
        if (memory) {
            interp_load_words(ctx->cpu, addr, value.q, sizeof(value));
        } else {
            value = *x86_vec(a, rm.reg);
        }
        a->scaledata[half] = value;
        if (full) {
            a->scaledata[1] = *x86_vec(a, src);
        }
    } else if (memory) {
        x86_probe(ctx->cpu, addr, 64, true);
        interp_store_words(ctx->cpu, addr, a->scaledata[half].q, 64);
    } else {
        *x86_vec_dest(a, rm.reg) = a->scaledata[half];
    }
    return true;
}
#endif

static bool execute_evex_bmm(DisasContext* ctx, const X86Evex* evex) {
    unsigned p0 = evex->p0, p1 = evex->p1, p2 = evex->p2;
    unsigned op = evex->opcode;
    if ((p0 & 15) != 6 || (op != 0x80 && op != 0x81)) {
        return false;
    }
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    bool reverse = op == 0x81, wide = p1 & 0x80, zero = p2 & 0x80;
    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    unsigned k = p2 & 7, bytes = evex_vector_bytes(a, p2);
    if (!bytes || (p1 & 7) != 4 || (p2 & 0x10) || (zero && !k) ||
        (reverse ? wide || src : bytes < 32 || k || zero)) {
        x86_undefined_instruction(cpu);
    }
    Operand rm = evex_modrm(ctx, p0, x86_fetch(ctx, 1), bytes);
    avx512_check(cpu);
    unsigned dst = reg_field(ctx, rm);
    uint64_t active = evex_full_mask(bytes, 1);
    if (k) {
        active &= x86_kreg(a, k);
    }
    X86Vector right = evex_load(ctx, rm, bytes, 1, active, 0, false);
    if (reverse) {
        for (uint64_t bits = active; bits; bits &= bits - 1) {
            unsigned lane = ctz64(bits);
            right.b[lane] = revbit8(right.b[lane]);
        }
        evex_write(a, dst, &right, bytes, 1, active, zero);
        return true;
    }

    /* Each 256-bit lane contains sixteen row-major 16-bit rows. */
    X86Vector result = *x86_vec(a, dst);
    for (unsigned lane = 0; lane < bytes; lane += 32) {
        unsigned first = lane / 2;
        for (unsigned row = first; row < first + 16; row++) {
            uint16_t value = result.w[row];
            for (unsigned bits = x86_vec(a, src)->w[row]; bits; bits &= bits - 1) {
                uint16_t selected = right.w[first + ctz32(bits)];
                value = wide ? value ^ selected : value | selected;
            }
            result.w[row] = value;
        }
    }
    x86_simd_write(a, dst, false, &result, bytes);
    return true;
}

static void evex_move(DisasContext* ctx, Operand rm, unsigned reg, unsigned bytes, unsigned lane,
                      uint64_t active, bool zero, bool store, unsigned alignment) {
    CPUArchState* a = cpu_env(ctx->cpu);
    if (!store) {
        X86Vector value = evex_load(ctx, rm, bytes, lane, active, alignment, false);
        evex_write(a, reg, &value, bytes, lane, active, zero);
    } else {
        X86Vector value = *x86_vec(a, reg);
        if (rm.mem) {
            evex_store(ctx, rm, &value, bytes, lane, active, alignment, false);
        } else {
            evex_write(a, rm.reg, &value, bytes, lane, active, zero);
        }
    }
}

static bool execute_evex_pmov(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, op = evex->opcode;
    unsigned prefix = p1 & 3, family = op >> 4, index = op & 15;
    bool narrow = prefix == X86_PREFIX_F3;
    bool symmetric = narrow && op == 0x41 && x86_has(a, X86_FEAT_AVX10_V2_AUX);
    unsigned bytes = evex_vector_bytes(a, p2);
    unsigned k = p2 & 7;
    bool zero = p2 & 0x80;
    unsigned map = evex->p0 & (symmetric ? 7 : 15);
    if (map != 2 || (p1 & 0x78) != 0x78 || (!(p1 & 4) && !symmetric) || (p2 & 0x18) != 8 ||
        !bytes || (zero && !k) || index >= 6 ||
        (!index && !x86_has(a, X86_FEAT_AVX512BW))) {
        return false;
    }
    if (narrow) {
        if ((!symmetric && (family < 1 || family > 3)) || (p1 & 0x80)) {
            return false;
        }
    } else if (prefix != X86_PREFIX_66 || (family != 2 && family != 3) ||
               (index == 5 && (p1 & 0x80))) {
        return false;
    }

    unsigned small = x86_pmov_small_size[index], large = x86_pmov_large_size[index];
    unsigned elements = bytes / large, small_bytes = elements * small;
    unsigned modrm = x86_fetch(ctx, 1);
    if (narrow && zero && modrm < 0xc0) {
        x86_undefined_instruction(ctx->cpu);
    }
    Operand rm = symmetric ? evex_apx_memory_modrm(ctx, evex, modrm, small_bytes) : evex_modrm(ctx, evex->p0, modrm, small_bytes);
    avx512_check(ctx->cpu);

    unsigned reg = reg_field(ctx, rm);
    uint64_t full_mask = evex_full_mask(bytes, large);
    uint64_t active = k ? x86_kreg(a, k) & full_mask : full_mask;
    X86Vector result = {0};
    if (!narrow) {
        X86Vector value = evex_load(ctx, rm, small_bytes, small, active, 0, false);
        x86_pmov_widen(&result, &value, elements, small, large, family == 2);
        evex_write(a, reg, &result, bytes, large, active, zero);
    } else {
        for (unsigned i = 0; i < elements; i++) {
            uint64_t value = vec_lane(x86_vec(a, reg), i, large);
            uint64_t converted = symmetric ? MIN(MAX((int32_t)value, -127), 127) : x86_pmov_narrow(value, small, large, op);
            vec_put(&result, i, small, converted);
        }
        if (rm.mem) {
            evex_store(ctx, rm, &result, small_bytes, small, active, 0, false);
        } else {
            evex_write(a, rm.reg, &result, small_bytes, small, active, zero);
        }
    }
    return true;
}

static unsigned evex_packed_get(const X86Vector* source, unsigned bit, unsigned size) {
    unsigned value = source->b[bit / 8];
    unsigned shift = bit % 8;
    if (shift + size > 8) {
        value |= (unsigned)source->b[bit / 8 + 1] << 8;
    }
    return (value >> shift) & ((1U << size) - 1);
}

static bool execute_evex_vunpackb(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p2 = evex->p2, k = p2 & 7;
    unsigned bytes = evex_vector_bytes(a, p2);
    bool zero = p2 & 0x80;
    if ((evex->p0 & 7) != 3 || evex->opcode != 0x3d) {
        return false;
    }
    if ((evex->p1 & ~4U) != 0x78 || (p2 & 0x18) != 8 || !bytes || (zero && !k)) {
        x86_undefined_instruction(ctx->cpu);
    }
    Operand rm = evex_apx_memory_modrm(ctx, evex, x86_fetch(ctx, 1), bytes);
    unsigned immediate = x86_fetch(ctx, 1);
    avx512_check(ctx->cpu);
    uint64_t full = evex_full_mask(bytes, 1);
    /* The complete operand is read even when the destination mask is zero. */
#ifdef TARGET_X86_64
    if (rm.mem && a->long_mode) {
        x86_canonical_operand_address(ctx, rm, bytes);
    }
#endif
    X86Vector source = evex_load(ctx, rm, bytes, 1, full, 0, false);
    unsigned size = MAX((immediate >> 2) & 7, 2U);
    unsigned start = immediate & 3;
    if (size != 2) {
        start = size <= 4 ? MIN(start, 1U) : 0;
    }
    unsigned element_mask = (1U << size) - 1;
    unsigned sign_bit = immediate & 0x20 ? 1U << (size - 1) : 0;
    X86Vector result;
    for (unsigned i = 0, bit = start * bytes * size; i < bytes; i++, bit += size) {
        unsigned value = evex_packed_get(&source, bit, size);
        result.b[i] = value & sign_bit ? value | ~element_mask : value;
    }
    evex_write(a, reg_field(ctx, rm), &result, bytes, 1, k ? x86_kreg(a, k) & full : full, zero);
    return true;
}

static bool execute_evex_compress_expand(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, op = evex->opcode;
    unsigned bytes = evex_vector_bytes(a, p2), k = p2 & 7;
    bool small = op == 0x62 || op == 0x63;
    bool zero = p2 & 0x80, compress = small ? op == 0x63 : (op & 2) != 0;
    if ((evex->p0 & 15) != 2 || (p1 & 0x7f) != (0x7c | X86_PREFIX_66) ||
        (p2 & 0x18) != 8 || !bytes || (zero && !k) ||
        (small ? !x86_has(a, X86_FEAT_AVX512VBMI2) : (op < 0x88 || op > 0x8b))) {
        return false;
    }

    unsigned modrm = x86_fetch(ctx, 1);
    if (compress && zero && modrm < 0xc0) {
        x86_undefined_instruction(ctx->cpu);
    }
    unsigned lane = (small ? 1 : 4) << (p1 >> 7);
    Operand rm = evex_modrm(ctx, evex->p0, modrm, lane);
    avx512_check(ctx->cpu);

    unsigned reg = reg_field(ctx, rm);
    uint64_t full_mask = evex_full_mask(bytes, lane);
    uint64_t active = k ? x86_kreg(a, k) & full_mask : full_mask;
    uint64_t packed_mask = evex_full_mask(ctpop64(active) * lane, lane);
    X86Vector result = {0};
    if (compress) {
        unsigned out = 0;
        for (uint64_t pending = active; pending; pending &= pending - 1) {
            vec_put(&result, out++, lane, vec_lane(x86_vec(a, reg), ctz64(pending), lane));
        }
        if (rm.mem) {
            evex_store(ctx, rm, &result, bytes, lane, packed_mask, 0, false);
        } else {
            evex_write(a, rm.reg, &result, bytes, lane, packed_mask, zero);
        }
    } else {
        X86Vector value = evex_load(ctx, rm, bytes, lane, packed_mask, 0, false);
        unsigned in = 0;
        for (uint64_t pending = active; pending; pending &= pending - 1) {
            vec_put(&result, ctz64(pending), lane, vec_lane(&value, in++, lane));
        }
        evex_write(a, reg, &result, bytes, lane, active, zero);
    }
    return true;
}

static unsigned evex_bw_lane(unsigned op) {
    switch (op) {
    case 0xfc:
    case 0xf8: /* VPADDB, VPSUBB */
    case 0xec:
    case 0xdc:
    case 0xe8:
    case 0xd8: /* Saturating byte add/subtract */
    case 0xe0:
    case 0xda:
    case 0xde: /* VPAVGB, VPMINUB, VPMAXUB */
        return 1;
    case 0xfd:
    case 0xf9: /* VPADDW, VPSUBW */
    case 0xed:
    case 0xdd:
    case 0xe9:
    case 0xd9: /* Saturating word add/subtract */
    case 0xe3:
    case 0xea:
    case 0xee: /* VPAVGW, VPMINSW, VPMAXSW */
    case 0xd5:
    case 0xe4:
    case 0xe5: /* VPMULLW, VPMULHUW, VPMULHW */
        return 2;
    default:
        return 0;
    }
}

static bool execute_evex_int(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p0 = evex->p0, p1 = evex->p1, p2 = evex->p2;
    unsigned op = evex->opcode, prefix = p1 & 3;
    unsigned bytes = evex_vector_bytes(a, p2);
    bool move = op == 0x6f || op == 0x7f;
    if ((p0 & 15) != 1 || !(p1 & 4) || !bytes ||
        (prefix != X86_PREFIX_66 && !(move && (prefix == X86_PREFIX_F3 || prefix == X86_PREFIX_F2)))) {
        return false;
    }

    bool wide = p1 & 0x80;
    unsigned lane = wide ? 8 : 4;
    bool requires_bw = false, full_read = false;
    switch (op) {
    case 0x60:
    case 0x61:
    case 0x68:
    case 0x69: /* VPUNPCK[HL][BW/WD] */
        lane = 1U << (op & 1);
        requires_bw = full_read = true;
        break;
    case 0x62:
    case 0x6a:
    case 0x6c:
    case 0x6d: /* VPUNPCK[HL][DQ/QDQ] */
        if (wide != (op >= 0x6c)) {
            return false;
        }
        full_read = true;
        break;
    case 0x63:
    case 0x67:
    case 0x6b: /* VPACKSSWB, VPACKUSWB, VPACKSSDW */
        lane = op == 0x6b ? 2 : 1;
        requires_bw = full_read = true;
        break;
    case 0xf4: /* VPMULUDQ */
        if (!wide) {
            return false;
        }
        break;
    case 0xf5:
    case 0xf6: /* VPMADDWD, VPSADBW */
        lane = op == 0xf5 ? 4 : 8;
        requires_bw = full_read = true;
        break;
    case 0xd4:
    case 0xfb: /* VPADDQ, VPSUBQ */
    case 0xfe:
    case 0xfa: /* VPADDD, VPSUBD */
        if (wide != (op == 0xd4 || op == 0xfb)) {
            return false;
        }
        break;
    case 0xdb:
    case 0xdf:
    case 0xeb:
    case 0xef: /* VPAND[DQ], VPANDN[DQ], VPOR[DQ], VPXOR[DQ] */
        break;
    case 0x6f:
    case 0x7f: /* VMOVDQA[DQ], VMOVDQU[8/16/32/64] */
        if (prefix == X86_PREFIX_F2) {
            lane = wide ? 2 : 1;
        }
        break;
    default:
        lane = evex_bw_lane(op);
        if (!lane) {
            return false;
        }
        requires_bw = true;
    }

    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    unsigned k = p2 & 7;
    bool broadcast = p2 & 0x10, zero = p2 & 0x80;
    if ((zero && !k) || (move && (src || broadcast)) ||
        ((requires_bw || lane < 4) && (!x86_has(a, X86_FEAT_AVX512BW) || broadcast)) ||
        (op == 0xf6 && k)) {
        return false;
    }
    unsigned modrm = x86_fetch(ctx, 1);
    bool memory = modrm < 0xc0;
    if ((broadcast && !memory) || (zero && memory && op == 0x7f)) {
        x86_undefined_instruction(ctx->cpu);
    }

    Operand rm = evex_modrm(ctx, p0, modrm, broadcast ? lane : bytes);
    avx512_check(ctx->cpu);

    unsigned reg = reg_field(ctx, rm);
    uint64_t full_mask = evex_full_mask(bytes, lane);
    uint64_t active = k ? x86_kreg(a, k) & full_mask : full_mask;
    unsigned alignment = move && prefix == X86_PREFIX_66 ? bytes : 0;
    if (move) {
        evex_move(ctx, rm, reg, bytes, lane, active, zero, op == 0x7f, alignment);
    } else {
        X86Vector right = evex_load(ctx, rm, bytes, lane, full_read ? full_mask : active,
                                    alignment, broadcast);
        X86Vector result;
        x86_sse_packed_int(op, bytes, &result, x86_vec(a, src), &right);
        evex_write(a, reg, &result, bytes, lane, active, zero);
    }
    return true;
}

static bool execute_evex_int_0f38(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, op = evex->opcode;
    unsigned bytes = evex_vector_bytes(a, p2), k = p2 & 7;
    bool zero = p2 & 0x80, broadcast = p2 & 0x10, wide = p1 & 0x80;
    if ((evex->p0 & 15) != 2 || (p1 & 7) != (4 | X86_PREFIX_66) ||
        !bytes || (zero && !k)) {
        return false;
    }

    unsigned lane, memory_lane;
    bool absolute = op >= 0x1c && op <= 0x1f;
    bool requires_bw = true, full_read = false;
    switch (op) {
    case 0:
    case 4: /* VPSHUFB, VPMADDUBSW */
        lane = op == 4 ? 2 : 1;
        full_read = true;
        break;
    case 0x0b:
    case 0x1c:
    case 0x1d: /* VPMULHRSW, VPABS[BW] */
        lane = op == 0x1c ? 1 : 2;
        break;
    case 0x1e:
    case 0x1f: /* VPABS[DQ] */
        if (wide != (op == 0x1f)) {
            return false;
        }
        lane = wide ? 8 : 4;
        requires_bw = false;
        break;
    case 0x28: /* VPMULDQ */
        if (!wide) {
            return false;
        }
        lane = 8;
        requires_bw = false;
        break;
    case 0x2b: /* VPACKUSDW */
        if (wide) {
            return false;
        }
        lane = 2;
        full_read = true;
        break;
    case 0x38:
    case 0x3a:
    case 0x3c:
    case 0x3e: /* VPMIN/PMAX[BW] */
        lane = op & 2 ? 2 : 1;
        break;
    case 0x39:
    case 0x3b:
    case 0x3d:
    case 0x3f: /* VPMIN/PMAX[DQ] */
    case 0x40: /* VPMULL[DQ] */
        if (op == 0x40 && wide && !x86_has(a, X86_FEAT_AVX512DQ)) {
            return false;
        }
        lane = wide ? 8 : 4;
        requires_bw = false;
        break;
    default:
        return false;
    }

    memory_lane = op == 0x2b ? 4 : lane;
    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    if ((requires_bw && !x86_has(a, X86_FEAT_AVX512BW)) ||
        (broadcast && memory_lane < 4) || (absolute && src)) {
        return false;
    }
    unsigned modrm = x86_fetch(ctx, 1);
    if (broadcast && modrm >= 0xc0) {
        x86_undefined_instruction(ctx->cpu);
    }
    Operand rm = evex_modrm(ctx, evex->p0, modrm, broadcast ? memory_lane : bytes);
    avx512_check(ctx->cpu);

    uint64_t full_mask = evex_full_mask(bytes, lane);
    uint64_t active = k ? x86_kreg(a, k) & full_mask : full_mask;
    uint64_t read_mask = full_read ? evex_full_mask(bytes, memory_lane) : active;
    X86Vector right = evex_load(ctx, rm, bytes, memory_lane, read_mask, 0, broadcast);
    X86Vector result;
    x86_simd_int_0f38(op, bytes, lane, &result, x86_vec(a, src), &right);
    evex_write(a, reg_field(ctx, rm), &result, bytes, lane, active, zero);
    return true;
}

static bool execute_evex_mask_move(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, op = evex->opcode;
    unsigned bytes = evex_vector_bytes(a, p2);
    bool to_mask = op & 1, small = !(op & 0x10);
    if ((evex->p0 & 15) != 2 || (p1 & 0x7f) != (0x7c | X86_PREFIX_F3) ||
        (p2 & 0x9f) != 8 || !bytes || (op & ~0x11U) != 0x28 ||
        !x86_has(a, small ? X86_FEAT_AVX512BW : X86_FEAT_AVX512DQ)) {
        return false;
    }

    unsigned modrm = x86_fetch(ctx, 1);
    if (modrm < 0xc0) {
        x86_undefined_instruction(ctx->cpu);
    }
    Operand rm = evex_modrm(ctx, evex->p0, modrm, 1);
    avx512_check(ctx->cpu);

    unsigned reg = reg_field(ctx, rm);
    unsigned lane = (small ? 1 : 4) << (p1 >> 7);
    if (to_mask) {
        uint64_t result = 0;
        for (unsigned i = 0; i < bytes / lane; i++) {
            uint64_t element = vec_lane(x86_vec(a, rm.reg), i, lane);
            result |= (element >> (lane * 8 - 1)) << i;
        }
        x86_set_kreg(a, rm.group, result);
    } else {
        uint64_t active = x86_kreg(a, rm.reg & 7);
        X86Vector result;
        for (unsigned i = 0; i < bytes / lane; i++) {
            vec_put(&result, i, lane, -((active >> i) & 1));
        }
        x86_simd_write(a, reg, false, &result, bytes);
    }
    return true;
}

static bool execute_evex_broadcast(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, op = evex->opcode;
    unsigned bytes = evex_vector_bytes(a, p2), k = p2 & 7;
    bool zero = p2 & 0x80, wide = p1 & 0x80;
    if ((evex->p0 & 15) != 2 || (p1 & 0x7f) != (0x7c | X86_PREFIX_66) ||
        (p2 & 0x18) != 8 || !bytes || (zero && !k)) {
        return false;
    }

    unsigned lane, tuple_bytes, min_bytes = 16;
    X86Feature feature = X86_FEAT_AVX512F;
    bool gpr = op >= 0x7a && op <= 0x7c;
    if (gpr || op == 0x78 || op == 0x79) {
        if (wide && op != 0x7c) {
            return false;
        }
        lane = op == 0x7c ? (wide && a->long_mode ? 8 : 4) : 1U << (op & 1);
        tuple_bytes = lane;
        if (lane < 4) {
            feature = X86_FEAT_AVX512BW;
        }
    } else {
        switch (op) {
        case 0x18:
        case 0x58: /* VBROADCASTSS, VPBROADCASTD */
            if (wide) {
                return false;
            }
            lane = tuple_bytes = 4;
            break;
        case 0x19:
        case 0x59: /* [V/VP]BROADCAST[SD/Q], VBROADCAST[F/I]32X2 */
            lane = wide ? 8 : 4;
            tuple_bytes = 8;
            if (!wide) {
                feature = X86_FEAT_AVX512DQ;
            }
            min_bytes = op == 0x19 ? 32 : 16;
            break;
        case 0x1a:
        case 0x5a: /* VBROADCAST[F/I][32X4/64X2] */
            lane = wide ? 8 : 4;
            tuple_bytes = 16;
            min_bytes = 32;
            if (wide) {
                feature = X86_FEAT_AVX512DQ;
            }
            break;
        case 0x1b:
        case 0x5b: /* VBROADCAST[F/I][32X8/64X4] */
            lane = wide ? 8 : 4;
            tuple_bytes = 32;
            min_bytes = 64;
            if (!wide) {
                feature = X86_FEAT_AVX512DQ;
            }
            break;
        default:
            return false;
        }
    }
    if (bytes < min_bytes || !x86_has(a, feature)) {
        return false;
    }
    unsigned modrm = x86_fetch(ctx, 1);
    bool mem = modrm < 0xc0;
    if ((gpr && mem) || (tuple_bytes >= 16 && !mem)) {
        x86_undefined_instruction(ctx->cpu);
    }
    Operand rm = evex_modrm(ctx, evex->p0, modrm, tuple_bytes);
    avx512_check(ctx->cpu);

    uint64_t full_mask = evex_full_mask(bytes, lane);
    uint64_t active = k ? x86_kreg(a, k) & full_mask : full_mask;
    X86Vector source = gpr ? (X86Vector){.q = {x86_gpr(a, rm.reg & 15)}} : evex_load(ctx, rm, tuple_bytes, lane, active ? evex_full_mask(tuple_bytes, lane) : 0, 0, false);
    X86Vector result;
    x86_simd_broadcast(&result, bytes, &source, tuple_bytes);
    evex_write(a, reg_field(ctx, rm), &result, bytes, lane, active, zero);
    return true;
}

static bool execute_evex_gather_scatter(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p0 = evex->p0, p1 = evex->p1, p2 = evex->p2, op = evex->opcode;
    unsigned bytes = evex_vector_bytes(a, p2), k = p2 & 7;
    unsigned family = op & 0xfc;
    if ((p0 & 15) != 2 || (p1 & 0x7f) != (0x7c | X86_PREFIX_66) ||
        (p2 & 0x90) || !bytes || !k || (family != 0x90 && family != 0xa0)) {
        return false;
    }

    unsigned lane = p1 & 0x80 ? 8 : 4;
    unsigned index_lane = op & 1 ? 8 : 4;
    unsigned index, scale;
    ctx->rex = 0x40 | ((~p0 >> 5) & 7) | ((p0 & 0x10) ? 0 : X86_REX_R4);
    Operand rm = x86_decode_vsib(ctx, &index, &scale, lane);
    index |= (~p2 & 8) << 1;
    unsigned reg = reg_field(ctx, rm);
    bool scatter = family == 0xa0;
    if (!scatter && reg == index) {
        x86_undefined_instruction(ctx->cpu);
    }
    avx512_check(ctx->cpu);

    unsigned count = bytes / MAX(lane, index_lane);
    X86Vector* data = scatter ? NULL : x86_vec_dest(a, reg);
    const X86Vector* indices = x86_vec(a, index);
    uint64_t active = x86_kreg(a, k) & evex_full_mask(count * lane, lane);
    for (; active; active &= active - 1) {
        unsigned i = ctz64(active);
        uint64_t offset = sext(vec_lane(indices, i, index_lane), index_lane);
        uint64_t addr = x86_vsib_address(ctx, rm, offset, scale);
        if (scatter) {
            x86_probe(ctx->cpu, addr, lane, true);
            cpu_st(ctx->cpu, addr, lane, vec_lane(x86_vec(a, reg), i, lane));
        } else {
            vec_put(data, i, lane, cpu_ld(ctx->cpu, addr, lane));
        }
        /* A fault leaves this lane pending so the instruction can resume. */
        x86_set_kreg(a, k, x86_kreg(a, k) & ~(UINT64_C(1) << i));
    }
    x86_set_kreg(a, k, 0);
    if (!scatter) {
        memset(data->b + count * lane, 0, sizeof(*data) - count * lane);
    }
    return true;
}

static bool execute_evex_insert_extract(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, op = evex->opcode;
    unsigned bytes = evex_vector_bytes(a, p2), k = p2 & 7;
    unsigned tuple_bytes = op & 2 ? 32 : 16;
    bool wide = p1 & 0x80, zero = p2 & 0x80, extract = op & 1;
    if ((evex->p0 & 15) != 3 || (p1 & 7) != (4 | X86_PREFIX_66) ||
        (p2 & 0x10) || bytes <= tuple_bytes || (zero && !k) ||
        (op & ~0x23U) != 0x18 ||
        ((wide == (tuple_bytes == 16)) && !x86_has(a, X86_FEAT_AVX512DQ))) {
        return false;
    }

    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    if (extract && src) {
        return false;
    }
    unsigned modrm = x86_fetch(ctx, 1);
    if (extract && modrm < 0xc0 && zero) {
        x86_undefined_instruction(ctx->cpu);
    }
    Operand rm = evex_modrm(ctx, evex->p0, modrm, tuple_bytes);
    unsigned offset = (x86_fetch(ctx, 1) & (bytes / tuple_bytes - 1)) * tuple_bytes;
    avx512_check(ctx->cpu);

    unsigned reg = reg_field(ctx, rm), lane = wide ? 8 : 4;
    unsigned output_bytes = extract ? tuple_bytes : bytes;
    uint64_t full_mask = evex_full_mask(output_bytes, lane);
    uint64_t active = k ? x86_kreg(a, k) & full_mask : full_mask;
    X86Vector result;
    if (!extract) {
        X86Vector part = evex_load(ctx, rm, tuple_bytes, lane,
                                   evex_full_mask(tuple_bytes, lane), 0, false);
        result = *x86_vec(a, src);
        memcpy(result.b + offset, part.b, tuple_bytes);
        evex_write(a, reg, &result, bytes, lane, active, zero);
    } else {
        memcpy(result.b, x86_vec(a, reg)->b + offset, tuple_bytes);
        if (rm.mem) {
            evex_store(ctx, rm, &result, tuple_bytes, lane, active, 0, true);
        } else {
            evex_write(a, rm.reg, &result, tuple_bytes, lane, active, zero);
        }
    }
    return true;
}

static uint64_t ternary_logic(uint64_t a, uint64_t b, uint64_t c, unsigned imm) {
    uint64_t combinations[] = {
        ~a & ~b,
        ~a & b,
        a & ~b,
        a & b,
    };
    uint64_t result = 0;
    for (unsigned i = 0; i < ARRAY_SIZE(combinations); i++, imm >>= 2) {
        uint64_t truth = (imm & 1 ? ~c : 0) | (imm & 2 ? c : 0);
        result |= combinations[i] & truth;
    }
    return result;
}

static bool execute_evex_select(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, op = evex->opcode, map = evex->p0 & 15;
    bool ternary = map == 3 && op == 0x25;
    bool blend = map == 2 && op >= 0x64 && op <= 0x66;
    bool small = blend && op == 0x66;
    unsigned bytes = evex_vector_bytes(a, p2), k = p2 & 7;
    bool broadcast = p2 & 0x10, zero = p2 & 0x80;
    if ((!ternary && !blend) || (p1 & 7) != (4 | X86_PREFIX_66) || !bytes ||
        (zero && !k) || (small && (!x86_has(a, X86_FEAT_AVX512BW) || broadcast))) {
        return false;
    }

    unsigned modrm = x86_fetch(ctx, 1);
    if (broadcast && modrm >= 0xc0) {
        x86_undefined_instruction(ctx->cpu);
    }
    unsigned lane = (small ? 1 : 4) << (p1 >> 7);
    Operand rm = evex_modrm(ctx, evex->p0, modrm, broadcast ? lane : bytes);
    unsigned imm = ternary ? x86_fetch(ctx, 1) : 0;
    avx512_check(ctx->cpu);

    unsigned dst = reg_field(ctx, rm);
    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    uint64_t full_mask = evex_full_mask(bytes, lane);
    uint64_t active = k ? x86_kreg(a, k) & full_mask : full_mask;
    X86Vector right = evex_load(ctx, rm, bytes, lane, active, 0, broadcast);
    X86Vector result;
    if (ternary) {
        for (unsigned i = 0; i < bytes / 8; i++) {
            result.q[i] = ternary_logic(x86_vec(a, dst)->q[i], x86_vec(a, src)->q[i], right.q[i], imm);
        }
        evex_write(a, dst, &result, bytes, lane, active, zero);
    } else {
        for (unsigned i = 0; i < bytes / lane; i++) {
            uint64_t value = active & (UINT64_C(1) << i) ? vec_lane(&right, i, lane) : zero ? 0
                                                                                            : vec_lane(x86_vec(a, src), i, lane);
            vec_put(&result, i, lane, value);
        }
        x86_simd_write(a, dst, false, &result, bytes);
    }
    return true;
}

static bool execute_evex_shuffle_0f(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, op = evex->opcode, prefix = p1 & 3;
    unsigned bytes = evex_vector_bytes(a, p2), k = p2 & 7;
    bool wide = p1 & 0x80, zero = p2 & 0x80, broadcast = p2 & 0x10;
    if ((evex->p0 & 15) != 1 || !(p1 & 4) || !bytes || (zero && !k)) {
        return false;
    }
    bool duplicate = op == 0x12 || op == 0x16;
    bool packed_integer = op == 0x70;
    unsigned lane = wide ? 8 : 4;
    if (duplicate) {
        if (broadcast || (wide ? prefix != X86_PREFIX_F2 || op != 0x12 : prefix != X86_PREFIX_F3)) {
            return false;
        }
    } else if (packed_integer) { /* VPSHUF[D/HW/LW] */
        if (prefix == X86_PREFIX_NONE || (prefix == X86_PREFIX_66 && wide)) {
            return false;
        }
        lane = prefix == X86_PREFIX_66 ? 4 : 2;
        if (lane == 2 && (broadcast || !x86_has(a, X86_FEAT_AVX512BW))) {
            return false;
        }
    } else if ((op != 0x14 && op != 0x15 && op != 0xc6) ||
               prefix != (wide ? X86_PREFIX_66 : X86_PREFIX_NONE)) {
        return false;
    }

    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    if ((duplicate || packed_integer) && src) {
        return false;
    }
    unsigned modrm = x86_fetch(ctx, 1);
    if (broadcast && modrm >= 0xc0) {
        x86_undefined_instruction(ctx->cpu);
    }
    unsigned input_bytes = duplicate && wide && bytes == 16 ? 8 : bytes;
    Operand rm = evex_modrm(ctx, evex->p0, modrm, broadcast ? lane : input_bytes);
    unsigned imm = op == 0x70 || op == 0xc6 ? x86_fetch(ctx, 1) : 0;
    avx512_check(ctx->cpu);

    X86Vector right = evex_load(ctx, rm, input_bytes, lane, evex_full_mask(input_bytes, lane),
                                0, broadcast);
    X86Vector result;
    if (duplicate) {
        for (unsigned i = 0; i < bytes / lane; i++) {
            vec_put(&result, i, lane, vec_lane(&right, (i & ~1U) | (op == 0x16), lane));
        }
    } else if (packed_integer) {
        if (lane == 4) {
            x86_shuffle_dwords(&result, &right, bytes, imm);
        } else {
            x86_shuffle_words(&result, &right, bytes, imm, prefix == X86_PREFIX_F3);
        }
    } else if (op == 0xc6) {
        x86_shuffle_fp(&result, x86_vec(a, src), &right, bytes, lane, imm);
    } else {
        unsigned unpack = wide ? 0x6c + (op & 1) : 0x62 + 8 * (op & 1);
        x86_sse_packed_int(unpack, bytes, &result, x86_vec(a, src), &right);
    }
    uint64_t full_mask = evex_full_mask(bytes, lane);
    uint64_t active = k ? x86_kreg(a, k) & full_mask : full_mask;
    evex_write(a, reg_field(ctx, rm), &result, bytes, lane, active, zero);
    return true;
}

static bool execute_evex_permute_variable(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, op = evex->opcode;
    unsigned bytes = evex_vector_bytes(a, p2), k = p2 & 7;
    bool wide = p1 & 0x80, zero = p2 & 0x80, broadcast = p2 & 0x10;
    if ((evex->p0 & 15) != 2 || (p1 & 7) != (4 | X86_PREFIX_66) ||
        !bytes || (zero && !k)) {
        return false;
    }

    bool local = op == 0x0c || op == 0x0d;
    bool table_i = op >= 0x75 && op <= 0x77;
    bool table_t = op >= 0x7d && op <= 0x7f;
    bool small = op == 0x75 || op == 0x7d || op == 0x8d;
    if (small) {
        X86Feature feature = wide ? X86_FEAT_AVX512BW : X86_FEAT_AVX512VBMI;
        if (broadcast || !x86_has(a, feature)) {
            return false;
        }
    } else if (local) {
        if (wide != (op == 0x0d)) {
            return false;
        }
    } else if (!table_i && !table_t && ((op != 0x16 && op != 0x36) || bytes == 16)) {
        return false;
    }

    unsigned modrm = x86_fetch(ctx, 1);
    if (broadcast && modrm >= 0xc0) {
        x86_undefined_instruction(ctx->cpu);
    }
    unsigned lane = (small ? 1 : 4) << wide;
    Operand rm = evex_modrm(ctx, evex->p0, modrm, broadcast ? lane : bytes);
    avx512_check(ctx->cpu);

    unsigned dst = reg_field(ctx, rm);
    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    const X86Vector *left = x86_vec(a, src), *old = x86_vec(a, dst);
    uint64_t full_mask = evex_full_mask(bytes, lane);
    X86Vector right = evex_load(ctx, rm, bytes, lane, full_mask, 0, broadcast);
    X86Vector result;
    unsigned count = bytes / lane;
    if (local) {
        unsigned block = 16 / lane;
        for (unsigned i = 0; i < count; i++) {
            unsigned index = (vec_lane(&right, i, lane) >> wide) & (block - 1);
            vec_put(&result, i, lane, vec_lane(left, (i & ~(block - 1)) + index, lane));
        }
    } else {
        const X86Vector* indices = table_i ? old : left;
        const X86Vector* first = table_i ? left : table_t ? old
                                                          : &right;
        for (unsigned i = 0; i < count; i++) {
            unsigned index = vec_lane(indices, i, lane);
            const X86Vector* table = index & count ? &right : first;
            vec_put(&result, i, lane, vec_lane(table, index & (count - 1), lane));
        }
    }
    uint64_t active = k ? x86_kreg(a, k) & full_mask : full_mask;
    evex_write(a, dst, &result, bytes, lane, active, zero);
    return true;
}

static bool execute_evex_permute_immediate(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, op = evex->opcode;
    unsigned bytes = evex_vector_bytes(a, p2), k = p2 & 7;
    bool wide = p1 & 0x80, zero = p2 & 0x80, broadcast = p2 & 0x10;
    if ((evex->p0 & 15) != 3 || (p1 & 7) != (4 | X86_PREFIX_66) ||
        !bytes || (zero && !k)) {
        return false;
    }

    unsigned lane = wide ? 8 : 4;
    switch (op) {
    case 0:
    case 1: /* VPERMQ, VPERMPD */
        if (!wide || bytes == 16) {
            return false;
        }
        break;
    case 0x04:
    case 0x05: /* VPERMILPS/PD */
        if (wide != (op == 0x05)) {
            return false;
        }
        break;
    case 0x23:
    case 0x43: /* VSHUF[F/I][32X4/64X2] */
        if (bytes == 16) {
            return false;
        }
        break;
    case 0x0f:
    case 0x42: /* VPALIGNR, VDBPSADBW */
        if ((op == 0x42 && wide) || broadcast || !x86_has(a, X86_FEAT_AVX512BW)) {
            return false;
        }
        lane = op == 0x0f ? 1 : 2;
        break;
    case 0x03: /* VALIGN[DQ] */
        break;
    default:
        return false;
    }

    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    if ((op < 2 || op == 4 || op == 5) && src) {
        return false;
    }
    unsigned modrm = x86_fetch(ctx, 1);
    if (broadcast && modrm >= 0xc0) {
        x86_undefined_instruction(ctx->cpu);
    }
    Operand rm = evex_modrm(ctx, evex->p0, modrm, broadcast ? lane : bytes);
    unsigned imm = x86_fetch(ctx, 1);
    avx512_check(ctx->cpu);

    uint64_t full_mask = evex_full_mask(bytes, lane);
    X86Vector right = evex_load(ctx, rm, bytes, lane, full_mask, 0, broadcast);
    const X86Vector* left = x86_vec(a, src);
    X86Vector result;
    switch (op) {
    case 0:
    case 1:
        for (unsigned i = 0; i < bytes / 8; i++) {
            result.q[i] = right.q[(i & ~3U) + ((imm >> (2 * (i & 3))) & 3)];
        }
        break;
    case 3:
        x86_align_elements(&result, left, &right, bytes, bytes, lane, imm & (bytes / lane - 1));
        break;
    case 4:
        x86_shuffle_dwords(&result, &right, bytes, imm);
        break;
    case 5:
        x86_shuffle_fp(&result, &right, &right, bytes, lane, imm);
        break;
    case 0x0f:
        x86_align_elements(&result, left, &right, bytes, 16, 1, imm);
        break;
    case 0x23:
    case 0x43: {
        unsigned count = bytes / 16;
        unsigned select_bits = count == 2 ? 1 : 2;
        for (unsigned i = 0; i < count; i++, imm >>= select_bits) {
            const X86Vector* table = i < count / 2 ? left : &right;
            memcpy(result.b + i * 16, table->b + (imm & (count - 1)) * 16, 16);
        }
        break;
    }
    case 0x42: {
        X86Vector shuffled;
        x86_shuffle_dwords(&shuffled, &right, bytes, imm);
        for (unsigned base = 0; base < bytes; base += 16) {
            for (unsigned i = 0; i < 8; i++) {
                unsigned first = base + (i & ~1U) * 2;
                unsigned second = base + i + (i & 4);
                unsigned sum = 0;
                for (unsigned j = 0; j < 4; j++) {
                    sum += abs(left->b[first + j] - shuffled.b[second + j]);
                }
                result.w[base / 2 + i] = sum;
            }
        }
        break;
    }
    default:
        g_assert_not_reached();
    }
    uint64_t active = k ? x86_kreg(a, k) & full_mask : full_mask;
    evex_write(a, reg_field(ctx, rm), &result, bytes, lane, active, zero);
    return true;
}

static bool execute_evex_scalar_move(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, op = evex->opcode, prefix = p1 & 3;
    unsigned k = p2 & 7;
    bool wide = p1 & 0x80, zero = p2 & 0x80;
    bool fp16 = (evex->p0 & 15) == 5;
    bool move_word = fp16 && !wide && prefix == X86_PREFIX_F3 && (op == 0x6e || op == 0x7e);
    bool move_dq = !fp16 && ((op == 0xd6 && prefix == X86_PREFIX_66) ||
                             (op == 0x7e && prefix == X86_PREFIX_F3));
    bool partial = move_word || move_dq;
    if ((fp16 ? !move_word && !x86_has(a, X86_FEAT_AVX512FP16) : (evex->p0 & 15) != 1) ||
        (partial && !wide && !x86_has(a, X86_FEAT_AVX10_2)) ||
        !(p1 & 4) || (p2 & 0x10) || (zero && !k)) {
        return false;
    }

    bool scalar = (op == 0x10 || op == 0x11) && prefix >= X86_PREFIX_F3;
    bool half = !fp16 && op >= 0x12 && op <= 0x17 && op != 0x14 && op != 0x15 &&
                prefix == (wide ? X86_PREFIX_66 : X86_PREFIX_NONE);
    bool gpr = (op == 0x6e || op == 0x7e) && prefix == X86_PREFIX_66;
    if (scalar ? wide != (prefix == X86_PREFIX_F2) : (!half && !gpr && !partial) || (p2 & 0xe7)) {
        return false;
    }
    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    if ((gpr || partial || (half && (op & 1))) && src) {
        return false;
    }

    unsigned modrm = x86_fetch(ctx, 1);
    bool memory = modrm < 0xc0;
    if ((half && !memory && (wide || (op & 1))) ||
        (scalar && memory && (src || (op == 0x11 && zero)))) {
        x86_undefined_instruction(ctx->cpu);
    }
    unsigned lane = fp16 ? 2 : half || wide ? 8
                                            : 4;
    Operand rm = evex_modrm(ctx, evex->p0, modrm, lane);
    unsigned reg = reg_field(ctx, rm);
    avx512_check(ctx->cpu);

    if (scalar) {
        bool active = !k || (x86_kreg(a, k) & 1);
        if (memory && op == 0x11) {
            evex_store(ctx, rm, x86_vec(a, reg), lane, lane, active, 0, false);
        } else {
            unsigned dst = op == 0x11 ? rm.reg : reg;
            const X86Vector* old = x86_vec(a, dst);
            X86Vector result = memory ? (X86Vector){0} : *x86_vec(a, src);
            if (active) {
                X86Vector value = op == 0x11 ? *x86_vec(a, reg) : evex_load(ctx, rm, lane, lane, 1, 0, false);
                vec_put(&result, 0, lane, vec_lane(&value, 0, lane));
            } else if (!zero) {
                vec_put(&result, 0, lane, vec_lane(old, 0, lane));
            } else {
                vec_put(&result, 0, lane, 0);
            }
            x86_simd_write(a, dst, false, &result, 16);
        }
    } else if (half) {
        bool high = op >= 0x16;
        if (op & 1) {
            x86_write_operand(ctx, rm, 8, x86_vec(a, reg)->q[high]);
        } else {
            X86Vector result = *x86_vec(a, src);
            result.q[high] = memory ? x86_read_operand(ctx, rm, 8) : x86_vec(a, rm.reg)->q[!high];
            x86_simd_write(a, reg, false, &result, 16);
        }
    } else if (gpr) {
        rm.reg &= 15;
        if (op == 0x6e) {
            X86Vector result = {.q = {x86_read_operand(ctx, rm, lane)}};
            x86_simd_write(a, reg, false, &result, 16);
        } else {
            x86_write_operand(ctx, rm, fp16 && !rm.mem ? 4 : lane,
                              fp16 ? x86_vec(a, reg)->w[0] : x86_vec(a, reg)->q[0]);
        }
    } else {
        bool store = op == 0xd6 || (move_word && op == 0x7e);
        evex_move(ctx, rm, reg, lane, lane, 1, false, store, 0);
    }
    return true;
}

static bool execute_evex_nt_move(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, op = evex->opcode, map = evex->p0 & 15;
    bool wide = p1 & 0x80;
    unsigned bytes = evex_vector_bytes(a, p2);
    bool load = map == 2 && op == 0x2a && !wide;
    bool store = map == 1 && (op == 0x2b || (op == 0xe7 && !wide));
    unsigned prefix = op == 0x2b && !wide ? X86_PREFIX_NONE : X86_PREFIX_66;
    if ((!load && !store) || !bytes || (p1 & 0x7f) != (0x7c | prefix) || (p2 & 0x9f) != 8) {
        return false;
    }
    unsigned modrm = x86_fetch(ctx, 1);
    if (modrm >= 0xc0) {
        x86_undefined_instruction(ctx->cpu);
    }
    Operand rm = evex_modrm(ctx, evex->p0, modrm, bytes);
    avx512_check(ctx->cpu);
    evex_move(ctx, rm, reg_field(ctx, rm), bytes, 4, evex_full_mask(bytes, 4), false, store, bytes);
    return true;
}

static bool execute_evex_movrs(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, prefix = p1 & 3;
    unsigned k = p2 & 7;
    bool zero = p2 & 0x80;
    unsigned bytes = evex_vector_bytes(a, p2);
    if ((evex->p0 & 15) != 5 || evex->opcode != 0x6f ||
        !a->long_mode || !bytes || (p1 & 0x7c) != 0x7c ||
        (prefix != X86_PREFIX_F2 && prefix != X86_PREFIX_F3) ||
        (p2 & 0x18) != 8 || (zero && !k)) {
        return false;
    }
    unsigned modrm = x86_fetch(ctx, 1);
    if (modrm >= 0xc0) {
        x86_undefined_instruction(ctx->cpu);
    }
    unsigned lane = (prefix == X86_PREFIX_F2 ? 1U : 4U) << (p1 >> 7);
    Operand rm = evex_modrm(ctx, evex->p0, modrm, bytes);
    uint64_t active = evex_full_mask(bytes, lane);
    if (k) {
        active &= x86_kreg(a, k);
    }
    avx512_check(ctx->cpu);
    /* The read-shared hint does not affect the architectural result. */
    evex_move(ctx, rm, reg_field(ctx, rm), bytes, lane, active, zero, false, 0);
    return true;
}

static bool execute_evex_single_element(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, op = evex->opcode, map = evex->p0 & 15;
    if ((p1 & 7) != (4 | X86_PREFIX_66) || (p2 & 0xf7)) {
        return false;
    }
    bool word = map == 1 && (op == 0xc4 || op == 0xc5);
    bool extract = word ? op == 0xc5 : map == 3 && op >= 0x14 && op <= 0x17;
    bool insert = word ? op == 0xc4 : map == 3 && op >= 0x20 && op <= 0x22;
    if (!extract && !insert) {
        return false;
    }
    bool wide = p1 & 0x80, insertps = !word && op == 0x21;
    if (insertps && wide) {
        return false;
    }
    unsigned lane = word || op == 0x15 ? 2 : op == 0x14 || op == 0x20         ? 1
                                         : wide && (op == 0x16 || op == 0x22) ? 8
                                                                              : 4;
    X86Feature feature = lane < 4 ? X86_FEAT_AVX512BW : op == 0x16 || op == 0x22 ? X86_FEAT_AVX512DQ
                                                                                 : X86_FEAT_AVX512F;
    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    if (!x86_has(a, feature) || (extract && src)) {
        return false;
    }
    unsigned modrm = x86_fetch(ctx, 1);
    if (word && extract && modrm < 0xc0) {
        x86_undefined_instruction(ctx->cpu);
    }
    Operand rm = evex_modrm(ctx, evex->p0, modrm, lane);
    unsigned imm = x86_fetch(ctx, 1);
    unsigned reg = reg_field(ctx, rm), index = imm & (16 / lane - 1);
    avx512_check(ctx->cpu);

    if (extract) {
        if (word) {
            x86_gpr_write(a, reg & 15, 4, 0, x86_vec(a, rm.reg)->w[index]);
        } else {
            rm.reg &= 15;
            x86_write_operand(ctx, rm, rm.mem ? lane : MAX(lane, 4),
                              vec_lane(x86_vec(a, reg), index, lane));
        }
    } else {
        X86Vector result = *x86_vec(a, src);
        if (insertps) {
            uint32_t value = rm.mem ? x86_read_operand(ctx, rm, 4) : x86_vec(a, rm.reg)->l[imm >> 6];
            x86_insert_ps(&result, value, imm);
        } else {
            rm.reg &= 15;
            vec_put(&result, index, lane, x86_read_operand(ctx, rm, lane));
        }
        x86_simd_write(a, reg, false, &result, 16);
    }
    return true;
}

static bool execute_evex_comi(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, op = evex->opcode, map = evex->p0 & 15;
    bool wide = p1 & 0x80, sae = p2 & 0x10;
    unsigned prefix = p1 & 3;
    if ((map != 1 && map != 5) || (op != 0x2e && op != 0x2f) ||
        (p1 & 0x7c) != 0x7c || (p2 & 0x8f) != 8) {
        return false;
    }
    bool fp16 = map == 5;
    bool enhanced = prefix == X86_PREFIX_F2 || prefix == X86_PREFIX_F3;
    bool bf16 = fp16 && prefix == X86_PREFIX_66 && op == 0x2f;
    unsigned expected_prefix = bf16 ? X86_PREFIX_66 : enhanced ? (wide ? X86_PREFIX_F2 : X86_PREFIX_F3)
                                                               : (wide ? X86_PREFIX_66 : X86_PREFIX_NONE);
    if (prefix != expected_prefix || (fp16 && wide) ||
        (enhanced && (!x86_has(a, X86_FEAT_AVX10_2) || (p2 & 0x60))) ||
        (bf16 && (!x86_has(a, X86_FEAT_AVX10_2) || sae)) ||
        (fp16 && !enhanced && !bf16 && !x86_has(a, X86_FEAT_AVX512FP16))) {
        return false;
    }
    unsigned modrm = x86_fetch(ctx, 1);
    if (sae && modrm < 0xc0) {
        x86_undefined_instruction(ctx->cpu);
    }
    unsigned lane = fp16 ? 2 : wide ? 8
                                    : 4;
    Operand rm = evex_modrm(ctx, evex->p0, modrm, lane);
    avx512_check(ctx->cpu);
    X86Vector right = evex_load(ctx, rm, lane, lane, 1, 0, false);
    x86_sse_compare_flags(ctx->cpu, x86_vec(a, reg_field(ctx, rm))->q[0], right.q[0],
                          lane, op == 0x2e, sae, enhanced, bf16);
    return true;
}

typedef enum X86ConvertType {
    CVT_F16 = 1,
    CVT_F32,
    CVT_F64,
    CVT_I16,
    CVT_I32,
    CVT_I64,
    CVT_U16,
    CVT_U32,
    CVT_U64,
} X86ConvertType;

static const uint8_t convert_size[] = {
    [CVT_F16] = 2,
    [CVT_F32] = 4,
    [CVT_F64] = 8,
    [CVT_I32] = 4,
    [CVT_I64] = 8,
    [CVT_U32] = 4,
    [CVT_U64] = 8,
    [CVT_I16] = 2,
    [CVT_U16] = 2,
};

typedef struct X86VectorConversion {
    uint8_t input, output;
    bool truncate;
} X86VectorConversion;

/* Indexed by opcode and EVEX.W:pp. A zero input marks unassigned encodings. */
static const X86VectorConversion vector_conversions[0xe7][8] = {
    [0x5a] = {[X86_PREFIX_NONE] = {CVT_F32, CVT_F64},
              [4 + X86_PREFIX_66] = {CVT_F64, CVT_F32}},
    [0x5b] = {[X86_PREFIX_NONE] = {CVT_I32, CVT_F32},
              [4 + X86_PREFIX_NONE] = {CVT_I64, CVT_F32},
              [X86_PREFIX_66] = {CVT_F32, CVT_I32},
              [X86_PREFIX_F3] = {CVT_F32, CVT_I32, true}},
    [0x78] = {[X86_PREFIX_NONE] = {CVT_F32, CVT_U32, true},
              [4 + X86_PREFIX_NONE] = {CVT_F64, CVT_U32, true},
              [X86_PREFIX_66] = {CVT_F32, CVT_U64, true},
              [4 + X86_PREFIX_66] = {CVT_F64, CVT_U64, true}},
    [0x79] = {[X86_PREFIX_NONE] = {CVT_F32, CVT_U32},
              [4 + X86_PREFIX_NONE] = {CVT_F64, CVT_U32},
              [X86_PREFIX_66] = {CVT_F32, CVT_U64},
              [4 + X86_PREFIX_66] = {CVT_F64, CVT_U64}},
    [0x7a] = {[X86_PREFIX_66] = {CVT_F32, CVT_I64, true},
              [4 + X86_PREFIX_66] = {CVT_F64, CVT_I64, true},
              [X86_PREFIX_F3] = {CVT_U32, CVT_F64},
              [4 + X86_PREFIX_F3] = {CVT_U64, CVT_F64},
              [X86_PREFIX_F2] = {CVT_U32, CVT_F32},
              [4 + X86_PREFIX_F2] = {CVT_U64, CVT_F32}},
    [0x7b] = {[X86_PREFIX_66] = {CVT_F32, CVT_I64},
              [4 + X86_PREFIX_66] = {CVT_F64, CVT_I64}},
    [0xe6] = {[4 + X86_PREFIX_66] = {CVT_F64, CVT_I32, true},
              [X86_PREFIX_F3] = {CVT_I32, CVT_F64},
              [4 + X86_PREFIX_F3] = {CVT_I64, CVT_F64},
              [4 + X86_PREFIX_F2] = {CVT_F64, CVT_I32}},
};

static const X86VectorConversion fp16_conversions[0x7e][8] = {
    [0x1d] = {[X86_PREFIX_66] = {CVT_F32, CVT_F16}},
    [0x5a] = {[X86_PREFIX_NONE] = {CVT_F16, CVT_F64},
              [4 + X86_PREFIX_66] = {CVT_F64, CVT_F16}},
    [0x5b] = {[X86_PREFIX_NONE] = {CVT_I32, CVT_F16},
              [4 + X86_PREFIX_NONE] = {CVT_I64, CVT_F16},
              [X86_PREFIX_66] = {CVT_F16, CVT_I32},
              [X86_PREFIX_F3] = {CVT_F16, CVT_I32, true}},
    [0x78] = {[X86_PREFIX_NONE] = {CVT_F16, CVT_U32, true},
              [X86_PREFIX_66] = {CVT_F16, CVT_U64, true}},
    [0x79] = {[X86_PREFIX_NONE] = {CVT_F16, CVT_U32},
              [X86_PREFIX_66] = {CVT_F16, CVT_U64}},
    [0x7a] = {[X86_PREFIX_66] = {CVT_F16, CVT_I64, true},
              [X86_PREFIX_F2] = {CVT_U32, CVT_F16},
              [4 + X86_PREFIX_F2] = {CVT_U64, CVT_F16}},
    [0x7b] = {[X86_PREFIX_66] = {CVT_F16, CVT_I64}},
    [0x7c] = {[X86_PREFIX_NONE] = {CVT_F16, CVT_U16, true},
              [X86_PREFIX_66] = {CVT_F16, CVT_I16, true}},
    [0x7d] = {[X86_PREFIX_NONE] = {CVT_F16, CVT_U16},
              [X86_PREFIX_66] = {CVT_F16, CVT_I16},
              [X86_PREFIX_F3] = {CVT_I16, CVT_F16},
              [X86_PREFIX_F2] = {CVT_U16, CVT_F16}},
};

static uint64_t evex_fp16_to_int(uint16_t value, X86ConvertType output,
                                 bool truncate, float_status* status) {
    unsigned old = get_float_exception_flags(status);
    set_float_exception_flags(0, status);
    if (truncate) {
        set_float_rounding_mode(float_round_to_zero, status);
    }
    uint64_t result;
    switch (output) {
    case CVT_I16:
        result = float16_to_int16(value, status);
        break;
    case CVT_I32:
        result = float16_to_int32(value, status);
        break;
    case CVT_I64:
        result = float16_to_int64(value, status);
        break;
    case CVT_U16:
        result = float16_to_uint16(value, status);
        break;
    case CVT_U32:
        result = float16_to_uint32(value, status);
        break;
    case CVT_U64:
        result = float16_to_uint64(value, status);
        break;
    default:
        g_assert_not_reached();
    }
    if (get_float_exception_flags(status) & float_flag_invalid) {
        unsigned size = convert_size[output];
        result = output >= CVT_U16 ? mask(size) : UINT64_C(1) << (8 * size - 1);
    }
    float_raise(old, status);
    return result;
}

static uint64_t evex_convert_lane(uint64_t value, X86ConvertType input, X86ConvertType output,
                                  bool truncate, float_status* status) {
    if (output >= CVT_I16) {
        if (input == CVT_F16) {
            return evex_fp16_to_int(value, output, truncate, status);
        }
        return x86_sse_to_int(value, input == CVT_F64, convert_size[output] == 8,
                              truncate, output >= CVT_U16, status);
    }
    if (input >= CVT_I16) {
        if (input >= CVT_U16) {
            uint64_t x = value & mask(convert_size[input]);
            return output == CVT_F16 ? uint64_to_float16(x, status) : output == CVT_F32 ? uint64_to_float32(x, status)
                                                                                        : uint64_to_float64(x, status);
        }
        int64_t x = sext(value, convert_size[input]);
        return output == CVT_F16 ? int64_to_float16(x, status) : output == CVT_F32 ? int64_to_float32(x, status)
                                                                                   : int64_to_float64(x, status);
    }
    if (output == CVT_F16) {
        return input == CVT_F64 ? float64_to_float16(value, true, status) : float32_to_float16(value, true, status);
    }
    if (input == CVT_F16) {
        return output == CVT_F64 ? float16_to_float64(value, true, status) : float16_to_float32(value, true, status);
    }
    return input == CVT_F32 ? float32_to_float64(value, status) : float64_to_float32(value, status);
}

static bool execute_evex_convert_vector(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, op = evex->opcode, map = evex->p0 & 15;
    unsigned k = p2 & 7;
    bool zero = p2 & 0x80, b = p2 & 0x10;
    if ((p1 & 0x7c) != 0x7c || !(p2 & 8) || (zero && !k)) {
        return false;
    }

    unsigned key = (p1 & 3) | ((p1 & 0x80) >> 5);
    bool fp16 = map == 5 || map == 6;
    X86VectorConversion conversion = {0};
    if (map == 1 && op < ARRAY_SIZE(vector_conversions)) {
        conversion = vector_conversions[op][key];
    } else if (fp16 && x86_has(a, X86_FEAT_AVX512FP16)) {
        if (map == 5 && op < ARRAY_SIZE(fp16_conversions)) {
            conversion = fp16_conversions[op][key];
        } else if (map == 6 && op == 0x13 && key == X86_PREFIX_66) {
            conversion = (X86VectorConversion){CVT_F16, CVT_F32};
        }
    } else if ((p1 & 0x83) == X86_PREFIX_66) {
        if (map == 2 && op == 0x13) {
            conversion = (X86VectorConversion){CVT_F16, CVT_F32};
        } else if (map == 3 && op == 0x1d) {
            conversion = (X86VectorConversion){CVT_F32, CVT_F16};
        }
    }
    X86ConvertType in = conversion.input, out = conversion.output;
    if (!in || ((in == CVT_I64 || in == CVT_U64 || out == CVT_I64 || out == CVT_U64) &&
                !x86_has(a, X86_FEAT_AVX512DQ))) {
        return false;
    }
    unsigned modrm = x86_fetch(ctx, 1);
    bool memory = modrm < 0xc0, sae = b && !memory, broadcast = b && memory;
    unsigned bytes = sae ? 64 : evex_vector_bytes(a, p2);
    bool store_half = !fp16 && out == CVT_F16;
    if (!bytes || (broadcast && (store_half || (in == CVT_F16 && !fp16))) ||
        (store_half && memory && zero)) {
        x86_undefined_instruction(ctx->cpu);
    }
    unsigned in_size = convert_size[in], out_size = convert_size[out];
    unsigned count = bytes / MAX(in_size, out_size);
    unsigned input_bytes = count * in_size, output_bytes = count * out_size;
    unsigned disp8_scale = broadcast ? in_size : store_half ? output_bytes
                                                            : input_bytes;
    Operand rm = evex_modrm(ctx, evex->p0, modrm, disp8_scale);
    unsigned imm = store_half ? x86_fetch(ctx, 1) : 0;
    avx512_check(ctx->cpu);

    unsigned reg = reg_field(ctx, rm);
    uint64_t full_mask = evex_full_mask(input_bytes, in_size);
    uint64_t active = k ? x86_kreg(a, k) & full_mask : full_mask;
    X86Vector source = store_half ? *x86_vec(a, reg) : evex_load(ctx, rm, input_bytes, in_size, active, 0, broadcast);
    uint32_t mxcsr = a->mxcsr;
    if (store_half) {
        if (!(imm & 4)) {
            mxcsr = (mxcsr & ~(3U << 13)) | ((imm & 3) << 13);
        }
    } else if (sae && !conversion.truncate) {
        mxcsr = (mxcsr & ~(3U << 13)) | (((p2 >> 5) & 3) << 13);
    }
    float_status status = x86_sse_status(mxcsr);
    if (out == CVT_F16) {
        set_flush_to_zero(false, &status);
    }
    if (in == CVT_F16) {
        set_flush_inputs_to_zero(false, &status);
    }
    X86Vector result = {0};
    for (uint64_t pending = active; pending; pending &= pending - 1) {
        unsigned i = ctz64(pending);
        uint64_t value = evex_convert_lane(vec_lane(&source, i, in_size), in, out,
                                           conversion.truncate, &status);
        vec_put(&result, i, out_size, value);
    }
    if (in == CVT_F16 && !fp16) {
        set_float_exception_flags(get_float_exception_flags(&status) &
                                      ~float_flag_input_denormal_used,
                                  &status);
    }
    if (!sae) {
        x86_sse_exceptions(ctx->cpu, &status);
    }
    if (store_half && memory) {
        evex_store(ctx, rm, &result, output_bytes, out_size, active, 0, false);
    } else {
        evex_write(a, store_half ? rm.reg : reg, &result, output_bytes, out_size, active, zero);
    }
    return true;
}

static bool execute_evex_convert_scalar(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, op = evex->opcode, prefix = p1 & 3;
    bool wide = p1 & 0x80, zero = p2 & 0x80, sae = p2 & 0x10;
    unsigned k = p2 & 7;
    unsigned map = evex->p0 & 15;
    bool fp16 = map == 5 || map == 6;
    if (!(p1 & 4) || (zero && !k) ||
        (fp16 ? !x86_has(a, X86_FEAT_AVX512FP16) : map != 1 || prefix < X86_PREFIX_F3)) {
        return false;
    }
    bool to_gpr = op == 0x2c || op == 0x2d || op == 0x78 || op == 0x79;
    bool from_gpr = op == 0x2a || op == 0x7b;
    if (to_gpr || from_gpr) {
        wide &= a->long_mode;
    }
    X86ConvertType fp = fp16 ? CVT_F16 : prefix == X86_PREFIX_F2 ? CVT_F64
                                                                 : CVT_F32;
    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    if ((to_gpr && src) || ((to_gpr || from_gpr) && (k || zero))) {
        return false;
    }
    bool unsign = op == 0x78 || op == 0x79 || op == 0x7b;
    bool truncate = op == 0x2c || op == 0x78;
    X86ConvertType integer = unsign ? (wide ? CVT_U64 : CVT_U32) : (wide ? CVT_I64 : CVT_I32);
    X86ConvertType in = from_gpr ? integer : fp;
    X86ConvertType out = to_gpr ? integer : from_gpr    ? fp
                                        : fp == CVT_F64 ? CVT_F32
                                                        : CVT_F64;
    if (fp16) {
        if (to_gpr || from_gpr) {
            if (map != 5 || prefix != X86_PREFIX_F3) {
                return false;
            }
        } else if (map == 5 && op == 0x1d && prefix == X86_PREFIX_NONE && !wide) {
            in = CVT_F32;
            out = CVT_F16;
        } else if (map == 5 && op == 0x5a && prefix == X86_PREFIX_F2 && wide) {
            in = CVT_F64;
            out = CVT_F16;
        } else if (map == 5 && op == 0x5a && prefix == X86_PREFIX_F3 && !wide) {
            out = CVT_F64;
        } else if (map == 6 && op == 0x13 && prefix == X86_PREFIX_NONE && !wide) {
            out = CVT_F32;
        } else {
            return false;
        }
    } else if (!to_gpr && !from_gpr && (op != 0x5a || wide != (fp == CVT_F64))) {
        return false;
    }
    unsigned modrm = x86_fetch(ctx, 1);
    if (sae && modrm < 0xc0) {
        x86_undefined_instruction(ctx->cpu);
    }
    unsigned in_size = convert_size[in], out_size = convert_size[out];
    Operand rm = evex_modrm(ctx, evex->p0, modrm, in_size);
    avx512_check(ctx->cpu);

    uint32_t mxcsr = a->mxcsr;
    if (sae && !truncate) {
        mxcsr = (mxcsr & ~(3U << 13)) | (((p2 >> 5) & 3) << 13);
    }
    float_status status = x86_sse_status(mxcsr);
    if (in == CVT_F16) {
        set_flush_inputs_to_zero(false, &status);
    }
    if (out == CVT_F16) {
        set_flush_to_zero(false, &status);
    }
    unsigned dst = reg_field(ctx, rm);
    uint64_t value;
    if (!k || (x86_kreg(a, k) & 1)) {
        if (from_gpr) {
            rm.reg &= 15;
        }
        uint64_t input = rm.mem || from_gpr ? x86_read_operand(ctx, rm, in_size) : vec_lane(x86_vec(a, rm.reg), 0, in_size);
        value = evex_convert_lane(input, in, out, truncate, &status);
    } else {
        value = zero ? 0 : vec_lane(x86_vec(a, dst), 0, out_size);
    }
    if (!sae) {
        x86_sse_exceptions(ctx->cpu, &status);
    }
    if (to_gpr) {
        x86_gpr_write(a, dst & 15, out_size, 0, value);
    } else {
        X86Vector result = *x86_vec(a, src);
        vec_put(&result, 0, out_size, value);
        x86_simd_write(a, dst, false, &result, 16);
    }
    return true;
}

static uint64_t evex_cvt_sat_int(uint64_t value, unsigned input, unsigned output,
                                 bool unsign, bool bf16, float_status* status) {
    if (bf16) {
        value = (uint32_t)value << 16;
        input = 4;
    }
    bool nan = input == 2 ? float16_is_any_nan(value) : input == 4 ? float32_is_any_nan(value)
                                                                   : float64_is_any_nan(value);
    if (nan) {
        float_raise(float_flag_invalid, status);
        return 0;
    }
    if (output == 1) {
        if (input == 2) {
            return unsign ? float16_to_uint8(value, status) : (uint8_t)float16_to_int8(value, status);
        }
        /* Narrow after rounding. An invalid conversion suppresses only the
         * inexact exception from this lane, preserving earlier lanes' flags. */
        FloatExceptionFlags old = get_float_exception_flags(status);
        int32_t n = unsign ? (int32_t)float32_to_uint16(value, status)
                           : (int32_t)float32_to_int16(value, status);
        int lo = unsign ? 0 : INT8_MIN;
        int hi = unsign ? UINT8_MAX : INT8_MAX;
        if (n < lo || n > hi) {
            set_float_exception_flags(old | (get_float_exception_flags(status) & ~float_flag_inexact) | float_flag_invalid | float_flag_invalid_cvti, status);
            n = MIN(MAX(n, lo), hi);
        }
        return (uint8_t)n;
    }
    if (input == 4) {
        if (output == 4) {
            return unsign ? float32_to_uint32(value, status) : (uint32_t)float32_to_int32(value, status);
        }
        return unsign ? float32_to_uint64(value, status) : (uint64_t)float32_to_int64(value, status);
    }
    if (output == 4) {
        return unsign ? float64_to_uint32(value, status) : (uint32_t)float64_to_int32(value, status);
    }
    return unsign ? float64_to_uint64(value, status) : (uint64_t)float64_to_int64(value, status);
}

static bool execute_evex_convert_saturating(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, op = evex->opcode;
    unsigned prefix = p1 & 3, k = p2 & 7;
    bool wide = p1 & 0x80, zero = p2 & 0x80, b = p2 & 0x10;
    if ((evex->p0 & 15) != 5 || op < 0x68 || op > 0x6d ||
        (p1 & 0x7c) != 0x7c || !(p2 & 8) || (zero && !k)) {
        return false;
    }
    bool to_byte = op <= 0x6b;
    bool scalar = !to_byte && prefix >= X86_PREFIX_F3;
    bool bf16 = to_byte && prefix == X86_PREFIX_F2;
    if ((to_byte && (wide || prefix == X86_PREFIX_F3)) ||
        (scalar && (k || !(evex->p0 & 0x10)))) {
        return false;
    }

    unsigned modrm = x86_fetch(ctx, 1);
    bool memory = modrm < 0xc0, sae = b && !memory, broadcast = b && memory;
    unsigned bytes = scalar ? 0 : sae ? 64
                                      : evex_vector_bytes(a, p2);
    if ((scalar ? broadcast : !bytes) || (bf16 && sae)) {
        x86_undefined_instruction(ctx->cpu);
    }

    unsigned input, output;
    if (to_byte) {
        input = output = prefix == X86_PREFIX_66 ? 4 : 2;
    } else if (scalar) {
        input = prefix == X86_PREFIX_F2 ? 8 : 4;
        output = wide && a->long_mode ? 8 : 4;
    } else {
        input = wide ? 8 : 4;
        output = prefix == X86_PREFIX_66 ? 8 : 4;
    }
    unsigned count = scalar ? 1 : bytes / MAX(input, output);
    unsigned input_bytes = count * input;
    Operand rm = evex_modrm(ctx, evex->p0, modrm, broadcast ? input : input_bytes);
    avx512_check(ctx->cpu);
    uint64_t active = evex_full_mask(input_bytes, input);
    if (k) {
        active &= x86_kreg(a, k);
    }
    X86Vector source = evex_load(ctx, rm, input_bytes, input, active, 0, broadcast);
    bool truncate = !to_byte || !(op & 1);
    bool unsign = to_byte ? op >= 0x6a : op == 0x6c;
    /* BF16 uses fixed RNE with DAZ and ignores MXCSR. FP16 ignores DAZ. */
    uint32_t mxcsr = bf16 ? 0x40 : a->mxcsr;
    if (sae && !truncate) {
        mxcsr = (mxcsr & ~(3U << 13)) | (((p2 >> 5) & 3) << 13);
    }
    float_status status = input == 2 && !bf16 ? x86_fp16_status(mxcsr) : x86_sse_status(mxcsr);
    if (truncate) {
        set_float_rounding_mode(float_round_to_zero, &status);
    }
    X86Vector result = {0};
    for (uint64_t pending = active; pending; pending &= pending - 1) {
        unsigned i = ctz64(pending);
        uint64_t value = evex_cvt_sat_int(vec_lane(&source, i, input), input,
                                          to_byte ? 1 : output, unsign, bf16, &status);
        vec_put(&result, i, output, value);
    }
    if (!bf16 && !sae) {
        set_float_exception_flags(get_float_exception_flags(&status) &
                                      (float_flag_invalid | float_flag_inexact),
                                  &status);
        x86_sse_exceptions(ctx->cpu, &status);
    }
    unsigned dst = reg_field(ctx, rm);
    if (scalar) {
        x86_gpr_write(a, dst, output, 0, vec_lane(&result, 0, output));
    } else {
        evex_write(a, dst, &result, count * output, output, active, zero);
    }
    return true;
}

typedef enum X86SpecialFP {
    FP_CLASS,
    FP_GETEXP,
    FP_GETMANT,
    FP_SCALEF,
    FP_FIXUP,
    FP_ROUND,
    FP_REDUCE,
    FP_RANGE,
    FP_MINMAX,
    FP_RCP14,
    FP_RSQRT14,
} X86SpecialFP;

static bool execute_evex_fp_special(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, op = evex->opcode, map = evex->p0 & 15;
    unsigned k = p2 & 7;
    bool wide = p1 & 0x80, zero = p2 & 0x80, b = p2 & 0x10;
    bool minmax = map == 3 && (op == 0x52 || op == 0x53);
    bool bf16 = (map == 6 && (p1 & 3) == X86_PREFIX_NONE &&
                 (op == 0x2c || op == 0x42 || op == 0x4c || op == 0x4e)) ||
                (map == 3 && (p1 & 3) == X86_PREFIX_F2 &&
                 (op == 0x08 || op == 0x26 || op == 0x52 || op == 0x56 || op == 0x66));
    bool fp16 = (map == 6 && !bf16) || (map == 3 && (p1 & 3) == X86_PREFIX_NONE);
    unsigned prefix = bf16 ? (map == 6 ? X86_PREFIX_NONE : X86_PREFIX_F2) : fp16 && map == 3 ? X86_PREFIX_NONE
                                                                                             : X86_PREFIX_66;
    if ((p1 & 7) != (4 | prefix) || (zero && !k) || ((fp16 || bf16) && wide) ||
        (bf16 && !x86_has(a, X86_FEAT_AVX10_2)) ||
        (fp16 && !minmax && !x86_has(a, X86_FEAT_AVX512FP16))) {
        return false;
    }
    X86SpecialFP operation;
    switch (((map == 6 ? 2 : map) << 8) | (op & ~1U)) {
    case 0x242:
        operation = FP_GETEXP;
        break;
    case 0x22c:
        operation = FP_SCALEF;
        break;
    case 0x24c:
        operation = FP_RCP14;
        break;
    case 0x24e:
        operation = FP_RSQRT14;
        break;
    case 0x326:
        operation = FP_GETMANT;
        break;
    case 0x350:
        if (fp16) {
            return false;
        }
        operation = FP_RANGE;
        break;
    case 0x352:
        if (!x86_has(a, X86_FEAT_AVX10_2)) {
            return false;
        }
        operation = FP_MINMAX;
        break;
    case 0x354:
        if (fp16) {
            return false;
        }
        operation = FP_FIXUP;
        break;
    case 0x356:
        operation = FP_REDUCE;
        break;
    case 0x366:
        operation = FP_CLASS;
        break;
    case 0x308:
    case 0x30a:
        if (fp16 ? op & 1 : wide != (bool)(op & 1)) {
            return false;
        }
        operation = FP_ROUND;
        break;
    default:
        return false;
    }
    bool classify = operation == FP_CLASS;
    bool reduce = operation == FP_REDUCE;
    bool requires_dq = !fp16 && !bf16 && (classify || reduce || operation == FP_RANGE);
    if ((requires_dq && !x86_has(a, X86_FEAT_AVX512DQ)) || (classify && zero)) {
        return false;
    }
    bool scalar = operation == FP_ROUND ? op >= 0x0a : op & 1;
    bool binary = operation == FP_SCALEF || operation == FP_FIXUP || operation == FP_RANGE || minmax;
    bool estimate = operation == FP_RCP14 || operation == FP_RSQRT14;
    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    if ((classify || (!scalar && !binary)) && src) {
        return false;
    }
    unsigned modrm = x86_fetch(ctx, 1);
    bool memory = modrm < 0xc0, sae = b && !memory, broadcast = b && memory;
    unsigned bytes = scalar ? 16 : sae ? 64
                                       : evex_vector_bytes(a, p2);
    if (!bytes || (broadcast && scalar) || ((classify || estimate || bf16) && sae)) {
        x86_undefined_instruction(ctx->cpu);
    }
    unsigned lane = fp16 || bf16 ? 2 : wide ? 8
                                            : 4;
    unsigned input_bytes = scalar ? lane : bytes;
    Operand rm = evex_modrm(ctx, evex->p0, modrm, broadcast ? lane : input_bytes);
    unsigned imm = map == 3 ? x86_fetch(ctx, 1) : 0;
    avx512_check(ctx->cpu);

    unsigned dst = reg_field(ctx, rm);
    uint64_t full_mask = evex_full_mask(input_bytes, lane);
    uint64_t active = k ? x86_kreg(a, k) & full_mask : full_mask;
    X86Vector value = evex_load(ctx, rm, input_bytes, lane, active, 0, broadcast);
    if (classify) {
        uint64_t mask = 0;
        bool daz = bf16 || (!fp16 && (a->mxcsr & 0x40));
        for (uint64_t pending = active; pending; pending &= pending - 1) {
            unsigned i = ctz64(pending);
            uint64_t input = vec_lane(&value, i, lane);
            unsigned category = bf16 ? x86_fpclass(input << 16, 4, daz) : x86_fpclass(input, lane, daz);
            if (category & imm) {
                mask |= UINT64_C(1) << i;
            }
        }
        x86_set_kreg(a, rm.group, mask);
        return true;
    }

    uint32_t mxcsr = a->mxcsr;
    bool immediate_round = operation == FP_ROUND || reduce;
    if (immediate_round && !(imm & 4)) {
        mxcsr = (mxcsr & ~(3U << 13)) | ((imm & 3) << 13);
    } else if (sae && operation == FP_SCALEF) {
        mxcsr = (mxcsr & ~(3U << 13)) | (((p2 >> 5) & 3) << 13);
    }
    float_status status = bf16 ? x86_bf16_status() : fp16 ? x86_fp16_status(mxcsr)
                                                          : x86_sse_status(mxcsr);
    X86Vector result = scalar ? *x86_vec(a, src) : (X86Vector){0};
    for (uint64_t pending = active; pending; pending &= pending - 1) {
        unsigned i = ctz64(pending);
        uint64_t input = vec_lane(&value, i, lane);
        unsigned fp_lane = bf16 ? 4 : lane;
        uint64_t fp_input = bf16 ? input << 16 : input;
        uint64_t output;
        switch (operation) {
        case FP_ROUND:
            output = x86_round_scaled(fp_input, fp_lane, imm >> 4, &status);
            break;
        case FP_GETEXP:
            output = x86_getexp(fp_input, fp_lane, &status);
            break;
        case FP_GETMANT:
            output = x86_getmant(fp_input, fp_lane, imm, &status);
            break;
        case FP_SCALEF: {
            uint64_t left = vec_lane(x86_vec(a, src), i, lane);
            output = bf16 ? x86_scalef_bf16(left, input, &status) : x86_scalef(left, input, lane, &status);
            break;
        }
        case FP_FIXUP:
            output = x86_fixupimm(vec_lane(x86_vec(a, dst), i, lane),
                                  vec_lane(x86_vec(a, src), i, lane), input, wide, imm, &status);
            break;
        case FP_REDUCE:
            output = x86_reduce(fp_input, fp_lane, imm >> 4, &status);
            break;
        case FP_RANGE:
            output = x86_range(vec_lane(x86_vec(a, src), i, lane), input, wide, imm, &status);
            break;
        case FP_MINMAX:
            output = x86_minmax(vec_lane(x86_vec(a, src), i, lane), input, lane, bf16, imm, &status);
            break;
        case FP_RCP14:
        case FP_RSQRT14:
            output = bf16 ? x86_estimate_bf16(input, operation == FP_RSQRT14, &status) : x86_estimate14(input, lane, operation == FP_RSQRT14, status);
            break;
        default:
            g_assert_not_reached();
        }
        if (bf16 && (operation == FP_ROUND || operation == FP_REDUCE ||
                     operation == FP_GETEXP || operation == FP_GETMANT)) {
            output = float32_to_bfloat16(output, &status);
        }
        vec_put(&result, i, lane, output);
    }
    if (!sae && !bf16) {
        unsigned flags = get_float_exception_flags(&status);
        if (reduce) {
            if (flags & float_flag_output_denormal_flushed) {
                flags |= float_flag_inexact;
            }
            flags &= ~(float_flag_input_denormal_used | float_flag_underflow |
                       float_flag_overflow | float_flag_output_denormal_flushed);
        }
        if (immediate_round && (imm & 8)) {
            flags &= ~float_flag_inexact;
        }
        set_float_exception_flags(flags, &status);
        x86_sse_exceptions(ctx->cpu, &status);
    }
    if (scalar && !active) {
        vec_put(&result, 0, lane, zero ? 0 : vec_lane(x86_vec(a, dst), 0, lane));
    }
    evex_write(a, dst, &result, bytes, lane, scalar ? evex_full_mask(bytes, lane) : active, zero);
    return true;
}

static uint64_t evex_fp_lane(unsigned op, unsigned lane, uint64_t left, uint64_t right,
                             unsigned imm, float_status* status) {
    return lane == 2 ? x86_sse_f16(op, left, right, imm, status) : lane == 8 ? x86_sse_f64(op, left, right, imm, status)
                                                                             : x86_sse_f32(op, left, right, imm, status);
}

static bool execute_evex_fp(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p0 = evex->p0, p1 = evex->p1, p2 = evex->p2;
    unsigned op = evex->opcode, prefix = p1 & 3;
    unsigned map = p0 & 15;
    bool fma = (map == 2 || map == 6) && x86_is_fma(op);
    bool bf16 = (map == 5 && prefix == X86_PREFIX_66) ||
                (map == 6 && fma && prefix == X86_PREFIX_NONE);
    bool fp16 = !bf16 && (map == 5 || map == 6);
    bool scalar = fma ? (op & 15) >= 8 && (op & 1) : prefix >= X86_PREFIX_F3;
    bool wide = p1 & 0x80, move = false, logical = false;
    if (!(p1 & 4) || (fp16 && (wide || !x86_has(a, X86_FEAT_AVX512FP16))) ||
        (bf16 && (wide || !x86_has(a, X86_FEAT_AVX10_2)))) {
        return false;
    }
    if (fma) {
        if (bf16 ? ((op & 15) < 8 || (op & 1)) : prefix != X86_PREFIX_66) {
            return false;
        }
    } else {
        if (!bf16 && (fp16 ? map != 5 || (prefix != X86_PREFIX_NONE && prefix != X86_PREFIX_F3) : map != 1 || wide != (prefix == X86_PREFIX_66 || prefix == X86_PREFIX_F2))) {
            return false;
        }
        switch (op) {
        case 0x10:
        case 0x11:
        case 0x28:
        case 0x29:
            if (fp16 || bf16) {
                return false;
            }
            move = true;
            break;
        case 0x54:
        case 0x55:
        case 0x56:
        case 0x57:
            if (fp16 || bf16 || !x86_has(a, X86_FEAT_AVX512DQ)) {
                return false;
            }
            logical = true;
            break;
        case 0x51:
        case 0x58:
        case 0x59:
        case 0x5c:
        case 0x5d:
        case 0x5e:
        case 0x5f:
            break;
        default:
            return false;
        }
    }

    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    unsigned lane = fp16 || bf16 ? 2 : wide ? 8
                                            : 4,
             k = p2 & 7;
    bool b = p2 & 0x10, zero = p2 & 0x80;
    if ((zero && !k) || ((move || logical) && scalar) || (move && (src || b)) ||
        (op == 0x51 && !scalar && src)) {
        return false;
    }

    unsigned modrm = x86_fetch(ctx, 1);
    bool memory = modrm < 0xc0, store = move && (op & 1);
    bool sae = b && !memory;
    unsigned bytes = scalar ? 16 : sae ? 64
                                       : evex_vector_bytes(a, p2);
    if (!bytes || (bf16 && sae) || (b && ((scalar && memory) || (logical && !memory))) ||
        (zero && store && memory)) {
        x86_undefined_instruction(ctx->cpu);
    }
    Operand rm = evex_modrm(ctx, p0, modrm, scalar || b ? lane : bytes);
    avx512_check(ctx->cpu);
    unsigned dst = reg_field(ctx, rm);
    uint64_t full_mask = scalar ? 1 : evex_full_mask(bytes, lane);
    uint64_t active = k ? x86_kreg(a, k) & full_mask : full_mask;
    if (move) {
        evex_move(ctx, rm, dst, bytes, lane, active, zero, store, op >= 0x28 ? bytes : 0);
        return true;
    }

    if (logical) {
        static const uint8_t packed_op[] = {0xdb, 0xdf, 0xeb, 0xef};
        X86Vector right = evex_load(ctx, rm, bytes, lane, active, 0, b);
        X86Vector result;
        x86_sse_packed_int(packed_op[op - 0x54], bytes, &result, x86_vec(a, src), &right);
        evex_write(a, dst, &result, bytes, lane, active, zero);
        return true;
    }

    uint32_t mxcsr = a->mxcsr;
    if (sae && op != 0x5d && op != 0x5f) {
        mxcsr = (mxcsr & ~(3U << 13)) | (((p2 >> 5) & 3) << 13);
    }
    float_status status = bf16 ? x86_bf16_status() : fp16 ? x86_fp16_status(mxcsr)
                                                          : x86_sse_status(mxcsr);
    if (scalar) {
        X86Vector result = *x86_vec(a, fma ? dst : src);
        uint64_t low = 0;
        if (active) {
            uint64_t right = rm.mem ? x86_read_operand(ctx, rm, lane) : vec_lane(x86_vec(a, rm.reg), 0, lane);
            uint64_t left = vec_lane(x86_vec(a, src), 0, lane);
            if (fma) {
                low = x86_fma_lane(op, lane, 0, false, vec_lane(&result, 0, lane), left, right, &status);
            } else {
                low = evex_fp_lane(op, lane, left, right, 0, &status);
            }
        } else if (!zero) {
            low = vec_lane(x86_vec(a, dst), 0, lane);
        }
        if (!sae) {
            x86_sse_exceptions(ctx->cpu, &status);
        }
        vec_put(&result, 0, lane, low);
        x86_simd_write(a, dst, false, &result, bytes);
        return true;
    }

    X86Vector right = evex_load(ctx, rm, bytes, lane, active, 0, b && memory);
    X86Vector result;
    for (unsigned i = 0; i < bytes / lane; i++) {
        if (active & (UINT64_C(1) << i)) {
            uint64_t left = vec_lane(x86_vec(a, src), i, lane), other = vec_lane(&right, i, lane);
            uint64_t value;
            if (fma) {
                value = x86_fma_lane(op, lane, i, bf16, vec_lane(x86_vec(a, dst), i, lane),
                                     left, other, &status);
            } else if (bf16) {
                value = x86_sse_bf16(op, left, other, &status);
            } else {
                value = evex_fp_lane(op, lane, left, other, 0, &status);
            }
            vec_put(&result, i, lane, value);
        }
    }
    if (!sae && !bf16) {
        x86_sse_exceptions(ctx->cpu, &status);
    }
    evex_write(a, dst, &result, bytes, lane, active, zero);
    return true;
}

static bool execute_evex_cd(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p0 = evex->p0, p1 = evex->p1, p2 = evex->p2;
    unsigned op = evex->opcode, prefix = p1 & 3;
    unsigned bytes = evex_vector_bytes(a, p2), lane = (p1 & 0x80) ? 8 : 4;
    bool from_mask = op == 0x2a || op == 0x3a;
    bool broadcast = p2 & 0x10, zero = p2 & 0x80;
    unsigned k = p2 & 7;
    if ((p0 & 15) != 2 || !x86_has(a, X86_FEAT_AVX512CD) || !bytes ||
        (p1 & 0x7c) != 0x7c || !(p2 & 8) || (zero && !k)) {
        return false;
    }
    if (from_mask) {
        if (prefix != X86_PREFIX_F3 || (op == 0x2a) != (lane == 8) || k || zero || broadcast) {
            return false;
        }
    } else if (prefix != X86_PREFIX_66 || (op != 0x44 && op != 0xc4)) {
        return false;
    }

    unsigned modrm = x86_fetch(ctx, 1);
    if ((broadcast && modrm >= 0xc0) || (from_mask && modrm < 0xc0)) {
        x86_undefined_instruction(ctx->cpu);
    }
    Operand rm = evex_modrm(ctx, p0, modrm, broadcast ? lane : bytes);
    if (from_mask && rm.reg >= ARRAY_SIZE(a->opmask)) {
        x86_undefined_instruction(ctx->cpu);
    }
    avx512_check(ctx->cpu);

    uint64_t full_mask = evex_full_mask(bytes, lane);
    uint64_t active = k ? x86_kreg(a, k) & full_mask : full_mask;
    unsigned dst = reg_field(ctx, rm);
    X86Vector result;
    if (from_mask) {
        uint64_t value = x86_kreg(a, rm.reg) & mask(lane == 8 ? 1 : 2);
        for (unsigned i = 0; i < bytes / lane; i++) {
            vec_put(&result, i, lane, value);
        }
    } else {
        /* Conflict detection compares with every earlier input element. */
        X86Vector value = evex_load(ctx, rm, bytes, lane, op == 0xc4 ? full_mask : active, 0, broadcast);
        for (unsigned i = 0; i < bytes / lane; i++) {
            uint64_t item = vec_lane(&value, i, lane), out = 0;
            if (op == 0x44) {
                out = lane == 8 ? clz64(item) : clz32(item);
            } else {
                for (unsigned j = 0; j < i; j++) {
                    out |= (uint64_t)(vec_lane(&value, j, lane) == item) << j;
                }
            }
            vec_put(&result, i, lane, out);
        }
    }
    evex_write(a, dst, &result, bytes, lane, active, zero);
    return true;
}

static bool execute_evex_shift(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p0 = evex->p0, p1 = evex->p1, p2 = evex->p2, op = evex->opcode;
    unsigned map = p0 & 15, bytes = evex_vector_bytes(a, p2);
    bool wide = p1 & 0x80, broadcast = p2 & 0x10, zero = p2 & 0x80;
    unsigned k = p2 & 7, lane, direction = 0;
    bool immediate = map == 1 && op >= 0x71 && op <= 0x73;
    bool uniform = false, byte_shift = false, rotate = false, left_rotate = false;

    if (!bytes || (p1 & 7) != (4 | X86_PREFIX_66) || (zero && !k)) {
        return false;
    }
    if (map == 2 && (op == 0x14 || op == 0x15)) {
        lane = wide ? 8 : 4;
        rotate = true;
        left_rotate = op == 0x15;
    } else if (map == 2 && op >= 0x45 && op <= 0x47) {
        lane = wide ? 8 : 4;
        direction = 2 * (op - 0x44);
    } else if (map == 2 && wide && op >= 0x10 && op <= 0x12) {
        lane = 2;
        direction = 2 * (op - 0x0f);
    } else if (immediate) {
        lane = op == 0x71 ? 2 : wide ? 8
                                     : 4;
    } else if (map == 1 && ((op >= 0xd1 && op <= 0xd3) || (op >= 0xe1 && op <= 0xe2) ||
                            (op >= 0xf1 && op <= 0xf3))) {
        uniform = true;
        unsigned size = op & 15;
        if (broadcast || (size == 3 && !wide) || (size == 2 && wide && op != 0xe2)) {
            return false;
        }
        lane = size == 1 ? 2 : wide ? 8
                                    : 4;
        direction = 2 * ((op >> 4) - 12);
    } else {
        return false;
    }

    unsigned modrm = x86_fetch(ctx, 1);
    if (immediate) {
        direction = (modrm >> 3) & 7;
        byte_shift = op == 0x73 && (direction == 3 || direction == 7);
        if (op == 0x72 && direction < 2) {
            rotate = true;
            left_rotate = direction == 1;
        } else if (byte_shift) {
            if (k) {
                x86_undefined_instruction(ctx->cpu);
            }
            lane = 1;
        } else if ((direction != 2 && direction != 4 && direction != 6) ||
                   (op == 0x73 && (!wide || direction == 4)) ||
                   (op == 0x72 && wide && direction != 4)) {
            x86_undefined_instruction(ctx->cpu);
        }
    }
    if ((lane < 4 && !x86_has(a, X86_FEAT_AVX512BW)) ||
        (broadcast && (modrm >= 0xc0 || lane < 4))) {
        x86_undefined_instruction(ctx->cpu);
    }
    Operand rm = evex_modrm(ctx, p0, modrm, uniform ? 16 : broadcast ? lane
                                                                     : bytes);
    unsigned count = immediate ? x86_fetch(ctx, 1) : 0;
    avx512_check(ctx->cpu);

    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    unsigned dst = immediate ? src : reg_field(ctx, rm);
    uint64_t full_mask = evex_full_mask(bytes, lane);
    uint64_t active = k ? x86_kreg(a, k) & full_mask : full_mask;
    X86Vector input = uniform ? evex_load(ctx, rm, 16, 8, 3, 0, false) : evex_load(ctx, rm, bytes, lane, active, 0, broadcast);
    X86Vector result;
    if (byte_shift) {
        for (unsigned i = 0; i < bytes; i++) {
            int index = (i & 15) + (direction == 3 ? (int)count : -(int)count);
            result.b[i] = (unsigned)index < 16 ? input.b[(i & ~15U) + index] : 0;
        }
    } else {
        for (unsigned i = 0; i < bytes / lane; i++) {
            uint64_t value = immediate ? vec_lane(&input, i, lane) : vec_lane(x86_vec(a, src), i, lane);
            uint64_t n = immediate ? count : uniform ? input.q[0]
                                                     : vec_lane(&input, i, lane);
            uint64_t shifted;
            if (rotate) {
                unsigned right = left_rotate ? -(unsigned)n : (unsigned)n;
                shifted = wide ? ror64(value, right) : ror32(value, right);
            } else {
                shifted = x86_packed_shift_lane(value, lane, n, direction);
            }
            vec_put(&result, i, lane, shifted);
        }
    }
    evex_write(a, dst, &result, bytes, lane, active, zero);
    return true;
}

static bool evex_int_predicate(unsigned predicate, uint64_t left, uint64_t right) {
    switch (predicate & 7) {
    case 0:
        return left == right;
    case 1:
        return left < right;
    case 2:
        return left <= right;
    case 3:
        return false;
    case 4:
        return left != right;
    case 5:
        return left >= right;
    case 6:
        return left > right;
    default:
        return true;
    }
}

static bool execute_evex_compare(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p0 = evex->p0, p1 = evex->p1, p2 = evex->p2;
    unsigned op = evex->opcode, map = p0 & 15, prefix = p1 & 3;
    unsigned lane = p1 & 0x80 ? 8 : 4, predicate = 0;
    bool bf16 = map == 3 && op == 0xc2 && prefix == X86_PREFIX_F2;
    bool fp16 = map == 3 && op == 0xc2 && !bf16;
    bool is_float = (map == 1 || map == 3) && op == 0xc2, is_signed = false;
    bool immediate = is_float, test = false, scalar = false;
    if (!(p1 & 4) || (p2 & 0x80) || (p0 & 0x90) != 0x90) {
        return false;
    }

    if (is_float) {
        scalar = !bf16 && prefix >= X86_PREFIX_F3;
        if (bf16) {
            if (!x86_has(a, X86_FEAT_AVX10_2) || (p1 & 0x80)) {
                return false;
            }
            lane = 2;
        } else if (fp16) {
            if (!x86_has(a, X86_FEAT_AVX512FP16) || (p1 & 0x80) ||
                (prefix != X86_PREFIX_NONE && prefix != X86_PREFIX_F3)) {
                return false;
            }
            lane = 2;
        } else if ((lane == 8) != (prefix == X86_PREFIX_66 || prefix == X86_PREFIX_F2)) {
            return false;
        }
    } else if (map == 2 && (op == 0x26 || op == 0x27)) {
        if (prefix != X86_PREFIX_F3 && prefix != X86_PREFIX_66) {
            return false;
        }
        test = true;
        if (op == 0x26) {
            lane /= 4;
        }
    } else if (prefix != X86_PREFIX_66) {
        return false;
    } else if (map == 3 && (op == 0x1e || op == 0x1f || op == 0x3e || op == 0x3f)) {
        immediate = true;
        is_signed = op & 1;
        if (op >= 0x3e) {
            lane /= 4;
        }
    } else if (map == 1 && ((op >= 0x64 && op <= 0x66) || (op >= 0x74 && op <= 0x76))) {
        lane = 1U << (op & 3);
        if (lane == 4 && (p1 & 0x80)) {
            return false;
        }
        predicate = op < 0x70 ? 6 : 0;
        is_signed = true;
    } else if (map == 2 && (op == 0x29 || op == 0x37) && lane == 8) {
        predicate = op == 0x37 ? 6 : 0;
        is_signed = true;
    } else {
        return false;
    }

    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    unsigned k = p2 & 7;
    bool b = p2 & 0x10;
    if (!is_float && lane < 4 && (!x86_has(a, X86_FEAT_AVX512BW) || b)) {
        return false;
    }
    unsigned modrm = x86_fetch(ctx, 1);
    bool memory = modrm < 0xc0, sae = b && !memory;
    unsigned bytes = scalar ? lane : sae ? 64
                                         : evex_vector_bytes(a, p2);
    if (!bytes || (sae && (!is_float || bf16)) || (scalar && memory && b)) {
        x86_undefined_instruction(ctx->cpu);
    }
    Operand rm = evex_modrm(ctx, p0, modrm, scalar || b ? lane : bytes);
    if (immediate) {
        predicate = x86_fetch(ctx, 1);
    }
    avx512_check(ctx->cpu);

    uint64_t active = evex_full_mask(bytes, lane);
    if (k) {
        active &= x86_kreg(a, k);
    }
    uint64_t result = 0;
    X86Vector right = evex_load(ctx, rm, bytes, lane, active, 0, b && memory);
    float_status status = bf16 ? x86_bf16_status() : fp16 ? x86_fp16_status(a->mxcsr)
                                                          : x86_sse_status(a->mxcsr);
    for (uint64_t pending = active; pending; pending &= pending - 1) {
        unsigned i = ctz64(pending);
        uint64_t left = vec_lane(x86_vec(a, src), i, lane), other = vec_lane(&right, i, lane);
        bool matches;
        if (bf16) {
            matches = x86_sse_f32(op, left << 16, other << 16, predicate & 15, &status) != 0;
        } else if (is_float) {
            matches = evex_fp_lane(op, lane, left, other, predicate, &status) != 0;
        } else if (test) {
            matches = !!(left & other) == (prefix == X86_PREFIX_66);
        } else {
            if (is_signed) {
                uint64_t sign = UINT64_C(1) << (8 * lane - 1);
                left ^= sign;
                other ^= sign;
            }
            matches = evex_int_predicate(predicate, left, other);
        }
        result |= (uint64_t)matches << i;
    }
    if (is_float && !sae && !bf16) {
        x86_sse_exceptions(ctx->cpu, &status);
    }
    x86_set_kreg(a, rm.group, result);
    return true;
}

static bool execute_evex_integer_extension(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned op = evex->opcode, map = evex->p0 & 15;
    unsigned p1 = evex->p1, p2 = evex->p2, k = p2 & 7;
    unsigned prefix = p1 & 3;
    unsigned bytes = evex_vector_bytes(a, p2);
    bool wide = p1 & 0x80, zero = p2 & 0x80, broadcast = p2 & 0x10;
    unsigned dot_lane = map == 2 && !wide ? x86_simd_int_dot_lane(op, prefix) : 0;
    if (!bytes || (zero && !k) || (map != 2 && map != 3) ||
        !(p1 & 4) || (!dot_lane && prefix != X86_PREFIX_66)) {
        return false;
    }

    unsigned lane;
    X86Feature feature;
    bool funnel = op >= 0x70 && op <= 0x73;
    bool popcount = op == 0x54 || op == 0x55;
    if (funnel) {
        bool word = !(op & 1);
        if (word && !wide) {
            return false;
        }
        lane = word ? 2 : wide ? 8
                               : 4;
        feature = X86_FEAT_AVX512VBMI2;
    } else if (map != 2) {
        return false;
    } else if (popcount) {
        lane = (op == 0x54 ? 1 : 4) << wide;
        feature = op == 0x54 ? X86_FEAT_AVX512BITALG : X86_FEAT_AVX512VPOPCNTDQ;
        if ((p1 & 0x78) != 0x78 || !(p2 & 8)) {
            return false;
        }
    } else if (dot_lane) {
        lane = 4;
        feature = op < 0x54 && prefix == X86_PREFIX_66 ? X86_FEAT_AVX512VNNI : X86_FEAT_AVX10_2;
    } else if ((op == 0xb4 || op == 0xb5) && wide) {
        lane = 8;
        feature = X86_FEAT_AVX512IFMA;
    } else {
        return false;
    }
    if (!x86_has(a, feature) || (broadcast && lane < 4)) {
        return false;
    }

    unsigned modrm = x86_fetch(ctx, 1);
    if (broadcast && modrm >= 0xc0) {
        x86_undefined_instruction(ctx->cpu);
    }
    Operand rm = evex_modrm(ctx, evex->p0, modrm, broadcast ? lane : bytes);
    unsigned imm = map == 3 ? x86_fetch(ctx, 1) : 0;
    avx512_check(ctx->cpu);
    unsigned dst = reg_field(ctx, rm);
    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    uint64_t active = evex_full_mask(bytes, lane);
    if (k) {
        active &= x86_kreg(a, k);
    }
    X86Vector right = evex_load(ctx, rm, bytes, lane, active, 0, broadcast);
    X86Vector result = {0};
    for (uint64_t pending = active; pending; pending &= pending - 1) {
        unsigned i = ctz64(pending);
        uint64_t rhs = vec_lane(&right, i, lane);
        uint64_t lhs = vec_lane(x86_vec(a, src), i, lane);
        uint64_t acc = vec_lane(x86_vec(a, dst), i, lane);
        uint64_t value;
        if (funnel) {
            unsigned bits = lane * 8;
            unsigned count = (map == 3 ? imm : rhs) & (bits - 1);
            uint64_t first = map == 3 ? lhs : acc;
            uint64_t second = map == 3 ? rhs : lhs;
            value = first;
            if (count) {
                value = op & 2 ? (first >> count) | (second << (bits - count))
                               : (first << count) | (second >> (bits - count));
            }
        } else if (popcount) {
            value = ctpop64(rhs);
        } else if (dot_lane) {
            value = x86_simd_int_dot(acc, lhs, rhs, op, prefix, dot_lane);
        } else {
            value = x86_simd_madd52(acc, lhs, rhs, op & 1);
        }
        vec_put(&result, i, lane, value);
    }
    evex_write(a, dst, &result, bytes, lane, active, zero);
    return true;
}

static bool execute_evex_mpsadbw(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, k = p2 & 7;
    bool zero = p2 & 0x80;
    unsigned bytes = evex_vector_bytes(a, p2);
    if ((evex->p0 & 15) != 3 || evex->opcode != 0x42 ||
        (p1 & 0x87) != (4 | X86_PREFIX_F3) || (p2 & 0x10) || !bytes || (zero && !k)) {
        return false;
    }

    unsigned modrm = x86_fetch(ctx, 1);
    Operand rm = evex_modrm(ctx, evex->p0, modrm, bytes);
    unsigned immediate = x86_fetch(ctx, 1);
    avx512_check(ctx->cpu);
    unsigned dst = reg_field(ctx, rm);
    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    uint64_t full = evex_full_mask(bytes, 2);
    uint64_t active = k ? x86_kreg(a, k) & full : full;
    /* Word masks control the destination only. The memory input is read in full. */
    X86Vector right = evex_load(ctx, rm, bytes, 2, full, 0, false);
    X86Vector result;
    x86_simd_mpsadbw(&result, x86_vec(a, src), &right, bytes, immediate);
    evex_write(a, dst, &result, bytes, 2, active, zero);
    return true;
}

static bool execute_evex_bit_select(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, k = p2 & 7;
    unsigned bytes = evex_vector_bytes(a, p2);
    bool select = evex->opcode == 0x8f;
    bool zero = p2 & 0x80, broadcast = p2 & 0x10;
    if ((evex->p0 & 15) != 2 || !bytes || (p1 & 7) != (4 | X86_PREFIX_66)) {
        return false;
    }
    if (select) {
        if (!x86_has(a, X86_FEAT_AVX512BITALG) || (p1 & 0x80) || zero || broadcast) {
            return false;
        }
    } else if (evex->opcode != 0x83 || !x86_has(a, X86_FEAT_AVX512VBMI) ||
               !(p1 & 0x80) || (zero && !k)) {
        return false;
    }

    unsigned modrm = x86_fetch(ctx, 1);
    Operand rm = evex_modrm(ctx, evex->p0, modrm, broadcast ? 8 : bytes);
    unsigned dst = reg_field(ctx, rm);
    if ((select && dst >= 8) || (broadcast && !rm.mem)) {
        x86_undefined_instruction(ctx->cpu);
    }
    avx512_check(ctx->cpu);
    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    uint64_t active = evex_full_mask(bytes, 1);
    if (k) {
        active &= x86_kreg(a, k);
    }
    if (select) {
        X86Vector controls = evex_load(ctx, rm, bytes, 1, active, 0, false);
        uint64_t result = 0;
        for (uint64_t pending = active; pending; pending &= pending - 1) {
            unsigned i = ctz64(pending);
            unsigned shift = vec_lane(&controls, i, 1) & 63;
            result |= ((x86_vec(a, src)->q[i / 8] >> shift) & 1) << i;
        }
        x86_set_kreg(a, dst, result);
    } else {
        X86Vector data = evex_load(ctx, rm, bytes, 8, evex_full_mask(bytes, 8), 0, broadcast);
        X86Vector result = {0};
        for (uint64_t pending = active; pending; pending &= pending - 1) {
            unsigned i = ctz64(pending);
            unsigned shift = vec_lane(x86_vec(a, src), i, 1) & 63;
            vec_put(&result, i, 1, ror64(data.q[i / 8], shift));
        }
        evex_write(a, dst, &result, bytes, 1, active, zero);
    }
    return true;
}

static bool execute_evex_intersect(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2;
    unsigned bytes = evex_vector_bytes(a, p2);
    if (!x86_has(a, X86_FEAT_AVX512VP2INTERSECT) || !bytes ||
        (evex->p0 & 15) != 2 || evex->opcode != 0x68 ||
        (p1 & 7) != (4 | X86_PREFIX_F2) || (p2 & 0x87)) {
        return false;
    }
    bool broadcast = p2 & 0x10;
    unsigned lane = (p1 & 0x80) ? 8 : 4;
    unsigned modrm = x86_fetch(ctx, 1);
    Operand rm = evex_modrm(ctx, evex->p0, modrm, broadcast ? lane : bytes);
    unsigned dst = reg_field(ctx, rm);
    if (dst >= 8 || (broadcast && !rm.mem)) {
        x86_undefined_instruction(ctx->cpu);
    }
    avx512_check(ctx->cpu);
    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    X86Vector right = evex_load(ctx, rm, bytes, lane, evex_full_mask(bytes, lane), 0, broadcast);
    uint64_t left_matches = 0, right_matches = 0;
    for (unsigned i = 0; i < bytes / lane; i++) {
        uint64_t value = vec_lane(x86_vec(a, src), i, lane);
        for (unsigned j = 0; j < bytes / lane; j++) {
            if (value == vec_lane(&right, j, lane)) {
                left_matches |= UINT64_C(1) << i;
                right_matches |= UINT64_C(1) << j;
            }
        }
    }
    x86_set_kreg(a, dst & ~1U, left_matches);
    x86_set_kreg(a, dst | 1U, right_matches);
    return true;
}

static bool execute_evex_crypto(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned map = evex->p0 & 15, op = evex->opcode;
    unsigned p1 = evex->p1, p2 = evex->p2, k = p2 & 7;
    unsigned bytes = evex_vector_bytes(a, p2);
    bool zero = p2 & 0x80, broadcast = p2 & 0x10;
    if (!bytes || (p1 & 7) != (4 | X86_PREFIX_66)) {
        return false;
    }

    bool affine = map == 3 && (op == 0xce || op == 0xcf);
    bool gfni = affine || (map == 2 && op == 0xcf);
    bool clmul = map == 3 && op == 0x44;
    if (gfni) {
        if (!x86_has(a, X86_FEAT_GFNI) || ((p1 >> 7) != affine) ||
            (zero && !k) || (broadcast && !affine)) {
            return false;
        }
    } else if (zero || k || broadcast ||
               (clmul ? !x86_has(a, X86_FEAT_VPCLMULQDQ) : !x86_has(a, X86_FEAT_VAES) || map != 2 || op < 0xdc || op > 0xdf)) {
        return false;
    }

    unsigned modrm = x86_fetch(ctx, 1);
    if (broadcast && modrm >= 0xc0) {
        x86_undefined_instruction(ctx->cpu);
    }
    Operand rm = evex_modrm(ctx, evex->p0, modrm, broadcast ? 8 : bytes);
    unsigned imm = map == 3 ? x86_fetch(ctx, 1) : 0;
    avx512_check(ctx->cpu);
    unsigned dst = reg_field(ctx, rm);
    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    uint64_t active = evex_full_mask(bytes, 1);
    if (k) {
        active &= x86_kreg(a, k);
    }
    unsigned memory_lane = affine ? 8 : 1;
    uint64_t read_mask = gfni && !affine ? active : evex_full_mask(bytes, memory_lane);
    X86Vector right = evex_load(ctx, rm, bytes, memory_lane, read_mask, 0, broadcast);
    X86Vector result;
    if (gfni) {
        x86_simd_gfni(&result, x86_vec(a, src), &right, bytes, map, op, imm);
        evex_write(a, dst, &result, bytes, 1, active, zero);
    } else {
        if (clmul) {
            x86_simd_clmul(&result, x86_vec(a, src), &right, bytes, imm);
        } else {
            x86_simd_aes_round(&result, x86_vec(a, src), &right, bytes, op);
        }
        x86_simd_write(a, dst, false, &result, bytes);
    }
    return true;
}

static bool execute_evex_sm4(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, prefix = p1 & 3;
    unsigned bytes = evex_vector_bytes(a, p2);
    if ((evex->p0 & 15) != 2 || evex->opcode != 0xda || (p1 & 0x84) != 4 ||
        (prefix != X86_PREFIX_F3 && prefix != X86_PREFIX_F2) || (p2 & 0x97) || !bytes) {
        return false;
    }
    unsigned modrm = x86_fetch(ctx, 1);
    Operand rm = evex_modrm(ctx, evex->p0, modrm, bytes);
    avx512_check(ctx->cpu);
    unsigned dst = reg_field(ctx, rm);
    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    X86Vector right = evex_load(ctx, rm, bytes, 4, evex_full_mask(bytes, 4), 0, false);
    X86Vector result;
    x86_simd_sm4_rounds(&result, x86_vec(a, src), &right, bytes, prefix == X86_PREFIX_F3);
    x86_simd_write(a, dst, false, &result, bytes);
    return true;
}

static bool execute_evex_paired_float(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, k = p2 & 7;
    unsigned op = evex->opcode, prefix = p1 & 3;
    bool dot = op == 0x52, narrow = op == 0x72 && prefix == X86_PREFIX_F3;
    bool fp16 = (dot && prefix == X86_PREFIX_NONE) || (op == 0x67 && prefix == X86_PREFIX_66);
    bool zero = p2 & 0x80, b = p2 & 0x10;
    bool bf16 = (dot && prefix == X86_PREFIX_F3) ||
                (op == 0x72 && (prefix == X86_PREFIX_F3 || prefix == X86_PREFIX_F2));
    if ((evex->p0 & 15) != 2 || (p1 & 0x84) != 4 || (zero && !k) ||
        (fp16 ? !x86_has(a, X86_FEAT_AVX10_2) : !bf16 || !x86_has(a, X86_FEAT_AVX512BF16))) {
        return false;
    }
    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    if (narrow && src) {
        return false;
    }

    unsigned modrm = x86_fetch(ctx, 1);
    bool er = b && modrm >= 0xc0;
    bool broadcast = b && !er;
    unsigned bytes = er ? 64 : evex_vector_bytes(a, p2);
    if (!bytes || (er && (!fp16 || dot))) {
        x86_undefined_instruction(ctx->cpu);
    }
    Operand rm = evex_modrm(ctx, evex->p0, modrm, broadcast ? 4 : bytes);
    avx512_check(ctx->cpu);
    unsigned dst = reg_field(ctx, rm);
    unsigned count = bytes / 4;
    unsigned output = narrow ? bytes / 2 : bytes;
    unsigned lane = dot ? 4 : 2;
    uint64_t active = evex_full_mask(output, lane);
    if (k) {
        active &= x86_kreg(a, k);
    }
    uint64_t input_mask = evex_full_mask(bytes, 4);
    if (!fp16 || dot) {
        input_mask &= active;
    }
    X86Vector right = evex_load(ctx, rm, bytes, 4, input_mask, 0, broadcast);
    X86Vector result = {0};
    if (dot) {
        /* Float32 arithmetic always uses DAZ, FTZ and round-to-nearest. */
        float_status status = x86_sse_status(0x9fc0);
        float_status half_status = x86_fp16_status(0x1f80);
        for (uint64_t pending = active; pending; pending &= pending - 1) {
            unsigned i = ctz64(pending);
            uint32_t lhs = x86_vec(a, src)->l[i], rhs = right.l[i];
            uint32_t lhs_hi = fp16 ? float16_to_float32(lhs >> 16, true, &half_status) : lhs & 0xffff0000U;
            uint32_t rhs_hi = fp16 ? float16_to_float32(rhs >> 16, true, &half_status) : rhs & 0xffff0000U;
            uint32_t lhs_lo = fp16 ? float16_to_float32(lhs, true, &half_status) : lhs << 16;
            uint32_t rhs_lo = fp16 ? float16_to_float32(rhs, true, &half_status) : rhs << 16;
            uint32_t acc = float32_muladd(lhs_hi, rhs_hi, x86_vec(a, dst)->l[i], 0, &status);
            result.l[i] = float32_muladd(lhs_lo, rhs_lo, acc, 0, &status);
        }
    } else if (fp16) {
        uint32_t mxcsr = a->mxcsr & ~0x8000U;
        if (er) {
            mxcsr = (mxcsr & ~(3U << 13)) | (((p2 >> 5) & 3) << 13);
        }
        float_status status = x86_sse_status(mxcsr);
        for (uint64_t pending = active; pending; pending &= pending - 1) {
            unsigned i = ctz64(pending);
            uint32_t input = i < count ? right.l[i] : x86_vec(a, src)->l[i - count];
            result.w[i] = float32_to_float16(input, true, &status);
        }
        if (!er) {
            a->mxcsr |= x86_sse_raised(&status);
        }
    } else {
        for (unsigned i = 0; i < count; i++) {
            result.w[i] = x86_bf16_from_f32(right.l[i]);
            if (!narrow) {
                result.w[i + count] = x86_bf16_from_f32(x86_vec(a, src)->l[i]);
            }
        }
    }
    evex_write(a, dst, &result, output, lane, active, zero);
    return true;
}

static uint8_t fp16_to_bf8(uint16_t value, unsigned bias, bool saturate) {
    unsigned sign = (value >> 8) & 0x80, magnitude = value & 0x7fff;
    if (magnitude > 0x7c00) {
        return (value >> 8) | 2;
    }
    unsigned rounded = magnitude >= 0x7c00 ? 0x7c : (magnitude + bias) >> 8;
    return sign | (saturate && rounded == 0x7c ? 0x7b : rounded);
}

static uint8_t fp16_to_hf8_with_bias(uint16_t value, unsigned bias, bool saturate) {
    unsigned sign = (value >> 8) & 0x80, magnitude = value & 0x7fff;
    unsigned exponent = magnitude >> 10, fraction = magnitude & 0x3ff;
    unsigned overflow = saturate ? 0x7e : 0x7f;
    if (magnitude >= 0x7c00) {
        return sign | (fraction ? 0x7f : overflow);
    }
    if (!exponent) {
        /* Align the full eight-bit bias to the HF8 subnormal quantum. */
        return sign | ((fraction + (bias << 7)) >> 15);
    }
    unsigned biased = magnitude + (bias >> 1);
    if (biased >= 0x5f80) {
        return sign | overflow;
    }
    if (biased < 0x2400) {
        unsigned mantissa = (fraction | 0x400) + (bias << (8 - exponent));
        return sign | (mantissa >> (16 - exponent));
    }
    return sign | ((biased >> 7) - (8 << 3));
}

static bool execute_evex_fp8_convert(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned map = evex->p0 & 15, op = evex->opcode;
    unsigned p1 = evex->p1, p2 = evex->p2, prefix = p1 & 3, k = p2 & 7;
    unsigned bytes = evex_vector_bytes(a, p2);
    bool zero = p2 & 0x80, broadcast = p2 & 0x10;
    bool widen = map == 5 && op == 0x1e;
    bool hf8 = map == 5 && (op == 0x18 || op == 0x1b);
    bool bf8 = (map == 2 || map == 5) && op == 0x74;
    if ((p1 & 0x84) != 4 || !bytes || (zero && !k) ||
        (widen ? prefix != X86_PREFIX_F2 || broadcast : (!hf8 && !bf8) || prefix == X86_PREFIX_66)) {
        return false;
    }

    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    if (src && (widen || prefix == X86_PREFIX_F3)) {
        return false;
    }
    unsigned modrm = x86_fetch(ctx, 1);
    if (broadcast && modrm >= 0xc0) {
        x86_undefined_instruction(ctx->cpu);
    }
    unsigned input_bytes = widen ? bytes / 2 : bytes;
    unsigned input_lane = widen ? 1 : 2, output_lane = widen ? 2 : 1;
    unsigned output_bytes = widen || prefix == X86_PREFIX_F2 ? bytes : bytes / 2;
    Operand rm = evex_modrm(ctx, evex->p0, modrm, broadcast ? input_lane : input_bytes);
    avx512_check(ctx->cpu);

    unsigned dst = reg_field(ctx, rm);
    uint64_t active = evex_full_mask(output_bytes, output_lane);
    if (k) {
        active &= x86_kreg(a, k);
    }
    /* The narrowing instructions have E4NF exceptions. Widening uses E4. */
    uint64_t read_mask = widen ? active : evex_full_mask(input_bytes, input_lane);
    X86Vector right = evex_load(ctx, rm, input_bytes, input_lane, read_mask, 0, broadcast);
    X86Vector result = {0};
    float_status status = x86_fp16_status(0);
    unsigned count = bytes / 2;
    bool saturate = (bf8 && map == 5) || op == 0x1b;
    bool biased = prefix == X86_PREFIX_NONE;
    for (uint64_t pending = active; pending; pending &= pending - 1) {
        unsigned i = ctz64(pending);
        if (widen) {
            result.w[i] = float8_to_float16(right.b[i], FLOAT8_E4M3, 0, &status);
        } else {
            uint16_t value = i < count ? right.w[i] : x86_vec(a, src)->w[i - count];
            if (bf8) {
                unsigned bias = biased ? x86_vec(a, src)->b[2 * i] : 0x7f + ((value >> 8) & 1);
                result.b[i] = fp16_to_bf8(value, bias, saturate);
            } else if (biased) {
                result.b[i] = fp16_to_hf8_with_bias(value, x86_vec(a, src)->b[2 * i], saturate);
            } else {
                result.b[i] = float16_to_float8(value, FLOAT8_E4M3, 0, saturate, &status);
            }
        }
    }
    evex_write(a, dst, &result, output_bytes, output_lane, active, zero);
    return true;
}

static uint8_t fp32_to_fp8_bias(uint32_t value, uint32_t bias, unsigned format,
                                bool saturate, float_status* status) {
    unsigned sign = (value >> 24) & 0x80;
    uint32_t magnitude = value & 0x7fffffff;
    unsigned input_exponent = magnitude >> 23;
    if (!input_exponent || input_exponent == 255) {
        return float32_to_float8(value, format, 0, saturate, status);
    }
    bool bf8 = format == FLOAT8_E5M2;
    unsigned fraction_bits = bf8 ? 2 : 3;
    unsigned shift = 23 - fraction_bits;
    magnitude += bias & ((1U << shift) - 1);
    int exponent = (int)(magnitude >> 23) - 127 + (bf8 ? 15 : 7);
    uint32_t fraction = magnitude & 0x7fffff;
    if (exponent > (bf8 ? 30 : 15)) {
        return sign | (bf8 ? (saturate ? 0x7b : 0x7c) : (saturate ? 0x7e : 0x7f));
    }
    if (exponent <= 0) {
        /* Intel SDE and Bochs shift and truncate subnormals in both formats. */
        shift += 1 - exponent;
        return sign | (shift < 24 ? (fraction | 0x800000) >> shift : 0);
    }
    return sign | (exponent << fraction_bits) | (fraction >> shift);
}

static bool execute_evex_fp32_to_fp8(DisasContext* ctx, const X86Evex* evex) {
    unsigned opcode = evex->opcode, p1 = evex->p1, p2 = evex->p2;
    unsigned prefix = p1 & 3;
    bool bf8 = opcode & 1;
    if ((evex->p0 & 7) != 5 || opcode < 0x38 || opcode > 0x3b ||
        prefix == X86_PREFIX_F2 || (bf8 && prefix == X86_PREFIX_66) || (p1 & 0x80)) {
        return false;
    }
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bytes = evex_vector_bytes(a, p2), k = p2 & 7;
    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    bool zero = p2 & 0x80, broadcast = p2 & 0x10;
    bool biased = prefix == X86_PREFIX_NONE;
    unsigned modrm = x86_fetch(ctx, 1);
    if (!bytes || (!biased && src) || (zero && !k) || (broadcast && modrm >= 0xc0)) {
        x86_undefined_instruction(ctx->cpu);
    }
    Operand rm = evex_apx_memory_modrm(ctx, evex, modrm, broadcast ? 4 : bytes);
    avx512_check(ctx->cpu);
    uint64_t full = evex_full_mask(bytes, 4);
    uint64_t active = k ? x86_kreg(a, k) & full : full;
    X86Vector data = evex_load(ctx, rm, bytes, 4, active, 0, broadcast);
    X86Vector result = {0};
    float_status status = x86_sse_status(0x1fc0); /* DAZ, no FTZ or MXCSR updates. */
    if (prefix == X86_PREFIX_66) {
        set_float_rounding_mode(float_round_to_odd_inf, &status);
    }
    bool saturate = opcode & 2;
    unsigned format = bf8 ? FLOAT8_E5M2 : FLOAT8_E4M3;
    for (uint64_t pending = active; pending; pending &= pending - 1) {
        unsigned i = ctz64(pending);
        result.b[i] = biased ? fp32_to_fp8_bias(data.l[i], x86_vec(a, src)->l[i], format, saturate, &status) : float32_to_float8(data.l[i], format, 0, saturate, &status);
    }
    evex_write(a, reg_field(ctx, rm), &result, bytes / 4, 1, active, zero);
    return true;
}

static unsigned fp8_to_packed_float(uint8_t value, bool bf8, unsigned bits) {
    unsigned src_fraction_bits = bf8 ? 2 : 3;
    unsigned fraction_bits = bits == 4 ? 1 : src_fraction_bits;
    int src_exponent = (value & 0x7f) >> src_fraction_bits;
    int exponent = src_exponent - (bf8 ? 15 : 7) + (bits == 6 && bf8 ? 3 : 1);
    unsigned sign = (value >> 7) << (bits - 1);
    unsigned largest = (1U << (bits - 1)) - 1;
    int max_exponent = largest >> fraction_bits;
    if (!src_exponent) {
        return sign;
    }
    if (exponent > max_exponent) {
        return sign | largest;
    }

    unsigned hidden = 1U << src_fraction_bits;
    unsigned mantissa = (value & (hidden - 1)) | hidden;
    unsigned shift = src_fraction_bits - fraction_bits;
    unsigned encoding = 0;
    if (exponent > 0) {
        encoding = (exponent - 1) << fraction_bits;
    } else {
        shift += 1 - exponent;
    }
    if (shift > src_fraction_bits + 1) {
        return sign;
    }
    if (shift) {
        unsigned halfway = 1U << (shift - 1);
        mantissa += halfway - 1 + ((mantissa >> shift) & 1);
    }
    return sign | MIN(encoding + (mantissa >> shift), largest);
}

static unsigned packed_float_to_hf8(unsigned value, unsigned bits, bool bf6) {
    unsigned fraction_bits = bits == 4 ? 1 : bf6 ? 2
                                                 : 3;
    int exponent_bias = bf6 ? 3 : 1;
    unsigned sign = (value >> (bits - 1)) << 7;
    unsigned magnitude = value & ((1U << (bits - 1)) - 1);
    unsigned exponent = magnitude >> fraction_bits;
    unsigned fraction = magnitude & ((1U << fraction_bits) - 1);
    if (exponent) {
        return sign | ((exponent + 7 - exponent_bias) << 3) | (fraction << (3 - fraction_bits));
    }
    if (!fraction) {
        return sign;
    }
    unsigned leading = 31 - clz32(fraction);
    int normalized_exponent = 8 - exponent_bias - (int)fraction_bits + (int)leading;
    return sign | (normalized_exponent << 3) | ((fraction << (3 - leading)) & 7);
}

static bool execute_evex_packed_float_convert(DisasContext* ctx, const X86Evex* evex) {
    if ((evex->p0 & 7) != 5) {
        return false;
    }
    unsigned op = evex->opcode, p1 = evex->p1, p2 = evex->p2, prefix = p1 & 3;
    bool bf8 = p1 & 0x80;
    bool to_fp32 = op == 0x36 && prefix == X86_PREFIX_NONE;
    bool from_fp4 = op == 0x37 && prefix == X86_PREFIX_NONE && !bf8;
    bool from_fp6 = op == 0x37 && prefix == X86_PREFIX_66;
    bool to_fp4 = op == 0x3d && prefix == X86_PREFIX_F3;
    bool to_fp6 = prefix == X86_PREFIX_F3 && op == (bf8 ? 0x3e : 0x3c);
    bool narrow = to_fp4 || to_fp6;
    if (!to_fp32 && !from_fp4 && !from_fp6 && !narrow) {
        return false;
    }

    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned bytes = evex_vector_bytes(a, p2), k = p2 & 7;
    bool zero = p2 & 0x80;
    unsigned modrm = x86_fetch(ctx, 1);
    if (!bytes || (p1 & 0x78) != 0x78 || (p2 & 0x18) != 8 ||
        (zero && !k) || (narrow && k) || ((from_fp6 || to_fp6) && modrm < 0xc0)) {
        x86_undefined_instruction(ctx->cpu);
    }
    unsigned tuple_bytes = to_fp32 ? bytes / 4 : (from_fp4 || to_fp4) ? bytes / 2
                                                                      : bytes;
    Operand rm = evex_apx_memory_modrm(ctx, evex, modrm, tuple_bytes);
    avx512_check(ctx->cpu);
    unsigned reg = reg_field(ctx, rm);
    X86Vector result = {0};
    if (narrow) {
        unsigned bits = to_fp4 ? 4 : 6;
        for (unsigned i = 0, bit = 0; i < bytes; i++, bit += bits) {
            unsigned value = fp8_to_packed_float(x86_vec(a, reg)->b[i], bf8, bits);
            unsigned shift = bit % 8;
            result.b[bit / 8] |= value << shift;
            if (shift + bits > 8) {
                result.b[bit / 8 + 1] |= value >> (8 - shift);
            }
        }
        unsigned written = bytes * bits / 8;
        if (rm.mem) {
            evex_store(ctx, rm, &result, written, 1, evex_full_mask(written, 1), 0, false);
        } else {
            x86_simd_write(a, rm.reg, false, &result, written);
        }
        return true;
    }

    unsigned lane = to_fp32 ? 4 : 1;
    uint64_t full = evex_full_mask(bytes, lane);
    uint64_t active = k ? x86_kreg(a, k) & full : full;
    /* FP4 widening uses exception class E4NF and always loads the whole operand. */
    uint64_t read_mask = from_fp4 ? evex_full_mask(tuple_bytes, 1) : active;
    X86Vector source = evex_load(ctx, rm, tuple_bytes, 1, read_mask, 0, false);
    float_status status = x86_sse_status(0x1f80);
    for (uint64_t pending = active; pending; pending &= pending - 1) {
        unsigned i = ctz64(pending);
        if (to_fp32) {
            unsigned format = bf8 ? FLOAT8_E5M2 : FLOAT8_E4M3;
            result.l[i] = float8_to_float32(source.b[i], format, &status);
        } else {
            unsigned bits = from_fp4 ? 4 : 6;
            unsigned element = evex_packed_get(&source, i * bits, bits);
            result.b[i] = packed_float_to_hf8(element, bits, bf8);
        }
    }
    evex_write(a, reg, &result, bytes, lane, active, zero);
    return true;
}

static bool execute_evex_complex_fp16(DisasContext* ctx, const X86Evex* evex) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned p1 = evex->p1, p2 = evex->p2, op = evex->opcode, k = p2 & 7;
    unsigned prefix = p1 & 3;
    bool zero = p2 & 0x80, b = p2 & 0x10;
    if ((evex->p0 & 15) != 6 || (p1 & 0x84) != 4 || (zero && !k) ||
        (prefix != X86_PREFIX_F3 && prefix != X86_PREFIX_F2) ||
        (op != 0x56 && op != 0x57 && op != 0xd6 && op != 0xd7)) {
        return false;
    }

    bool scalar = op & 1, add = op < 0x80, conjugate = prefix == X86_PREFIX_F2;
    unsigned modrm = x86_fetch(ctx, 1);
    bool memory = modrm < 0xc0, sae = b && !memory;
    unsigned bytes = scalar ? 4 : sae ? 64
                                      : evex_vector_bytes(a, p2);
    if (!bytes || (scalar && memory && b)) {
        x86_undefined_instruction(ctx->cpu);
    }
    Operand rm = evex_modrm(ctx, evex->p0, modrm, b && memory ? 4 : bytes);
    unsigned dst = reg_field(ctx, rm);
    unsigned src = ((~p1 >> 3) & 15) | ((~p2 & 8) << 1);
    if (dst == src || (!rm.mem && dst == rm.reg)) {
        x86_undefined_instruction(ctx->cpu);
    }
    avx512_check(ctx->cpu);
    uint64_t active = evex_full_mask(bytes, 4);
    if (k) {
        active &= x86_kreg(a, k);
    }
    X86Vector right = evex_load(ctx, rm, bytes, 4, active, 0, b && memory);
    X86Vector result = *x86_vec(a, scalar ? src : dst);
    uint32_t mxcsr = a->mxcsr;
    if (sae) {
        mxcsr = (mxcsr & ~(3U << 13)) | (((p2 >> 5) & 3) << 13);
    }
    float_status status = x86_fp16_status(mxcsr);
    for (uint64_t pending = active; pending; pending &= pending - 1) {
        unsigned i = 2 * ctz64(pending);
        uint16_t re = x86_vec(a, src)->w[i], im = x86_vec(a, src)->w[i + 1];
        uint16_t rhs_re = right.w[i], rhs_im = right.w[i + 1];
        uint16_t acc_re = add ? float16_muladd(re, rhs_re, x86_vec(a, dst)->w[i], 0, &status) : float16_mul(re, rhs_re, &status);
        uint16_t acc_im = add ? float16_muladd(im, rhs_re, x86_vec(a, dst)->w[i + 1], 0, &status) : float16_mul(im, rhs_re, &status);
        result.w[i] = float16_muladd(im, rhs_im, acc_re,
                                     conjugate ? 0 : float_muladd_negate_product, &status);
        result.w[i + 1] = float16_muladd(re, rhs_im, acc_im,
                                         conjugate ? float_muladd_negate_product : 0, &status);
    }
    if (!sae) {
        x86_sse_exceptions(ctx->cpu, &status);
    }
    if (scalar) {
        if (!active) {
            result.l[0] = zero ? 0 : x86_vec(a, dst)->l[0];
        }
        x86_simd_write(a, dst, false, &result, 16);
    } else {
        evex_write(a, dst, &result, bytes, 4, active, zero);
    }
    return true;
}

void x86_execute_evex(DisasContext* ctx, unsigned p0) {
    CPUArchState* a = cpu_env(ctx->cpu);
    bool apx = x86_apx_enabled(a);
    bool avx512 = x86_has(a, X86_FEAT_AVX512F);
    if ((!apx && !avx512) || ctx->rex || ctx->override_op || ctx->rep || ctx->lock ||
        !(a->cr[0] & 1) || (x86_flags(a) & (1U << 17))) {
        x86_undefined_instruction(ctx->cpu);
    }

    X86Evex evex;
    evex.p0 = p0;
    evex.p1 = x86_fetch(ctx, 1);
    evex.p2 = x86_fetch(ctx, 1);
    evex.opcode = x86_fetch(ctx, 1);
    if (!a->long_mode) {
        if (!(evex.p1 & 4) || !(evex.p1 & 0x40) || !(evex.p2 & 8) ||
            (p0 & 8) || (p0 & 7) == 4 || (p0 & 7) == 7) {
            x86_undefined_instruction(ctx->cpu);
        }
        /* Outside 64-bit mode, ModR/M and SIB name the low eight registers. */
        evex.p0 |= 0xf0;
    }
#ifdef TARGET_X86_64
    if ((x86_has_amx_row(a) && x86_execute_amx_row(ctx, &evex)) ||
        (x86_has(a, X86_FEAT_ACE) &&
         (execute_evex_bsr(ctx, &evex) || x86_execute_ace_outer_product(ctx, &evex)))) {
        return;
    }
#endif
    if (avx512 && ((x86_has(a, X86_FEAT_AVX10_BMM) && execute_evex_bmm(ctx, &evex)) ||
                   (x86_has(a, X86_FEAT_AVX10_V2_AUX) &&
                    (execute_evex_vunpackb(ctx, &evex) || execute_evex_fp32_to_fp8(ctx, &evex) ||
                     execute_evex_packed_float_convert(ctx, &evex))) ||
                   execute_evex_int(ctx, &evex) || execute_evex_fp(ctx, &evex) ||
                   execute_evex_cd(ctx, &evex) || execute_evex_compare(ctx, &evex) ||
                   execute_evex_shift(ctx, &evex) || execute_evex_pmov(ctx, &evex) ||
                   execute_evex_compress_expand(ctx, &evex) ||
                   execute_evex_int_0f38(ctx, &evex) || execute_evex_mask_move(ctx, &evex) ||
                   execute_evex_select(ctx, &evex) || execute_evex_broadcast(ctx, &evex) ||
                   execute_evex_gather_scatter(ctx, &evex) || execute_evex_insert_extract(ctx, &evex) ||
                   execute_evex_shuffle_0f(ctx, &evex) || execute_evex_permute_variable(ctx, &evex) ||
                   execute_evex_permute_immediate(ctx, &evex) || execute_evex_scalar_move(ctx, &evex) ||
                   execute_evex_nt_move(ctx, &evex) || execute_evex_single_element(ctx, &evex) ||
                   execute_evex_comi(ctx, &evex) || execute_evex_convert_vector(ctx, &evex) ||
                   execute_evex_convert_scalar(ctx, &evex) || execute_evex_fp_special(ctx, &evex) ||
                   (x86_has(a, X86_FEAT_AVX10_2) && execute_evex_convert_saturating(ctx, &evex)) ||
                   ((x86_has(a, X86_FEAT_GFNI) || x86_has(a, X86_FEAT_VAES) ||
                     x86_has(a, X86_FEAT_VPCLMULQDQ)) &&
                    execute_evex_crypto(ctx, &evex)) ||
                   ((x86_has(a, X86_FEAT_AVX512BF16) || x86_has(a, X86_FEAT_AVX10_2)) &&
                    execute_evex_paired_float(ctx, &evex)) ||
                   (x86_has(a, X86_FEAT_AVX10_2) && execute_evex_fp8_convert(ctx, &evex)) ||
                   (x86_has(a, X86_FEAT_AVX512FP16) && execute_evex_complex_fp16(ctx, &evex)) ||
                   (x86_has(a, X86_FEAT_AVX10_2) && execute_evex_mpsadbw(ctx, &evex)) ||
                   (x86_has(a, X86_FEAT_AVX10_2) && x86_has(a, X86_FEAT_MOVRS) &&
                    execute_evex_movrs(ctx, &evex)) ||
                   (x86_has(a, X86_FEAT_AVX10_2) && x86_has(a, X86_FEAT_SM4) &&
                    execute_evex_sm4(ctx, &evex)) ||
                   execute_evex_integer_extension(ctx, &evex) || execute_evex_bit_select(ctx, &evex) ||
                   execute_evex_intersect(ctx, &evex))) {
        return;
    }
#ifdef X86_HAVE_APX
    if (apx && x86_execute_apx(ctx, &evex)) {
        return;
    }
#endif
    x86_undefined_instruction(ctx->cpu);
}
