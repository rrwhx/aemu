#include "qemu/osdep.h"
#include "insns.h"
#include "exec/decode-cache.h"
#include "linux-user/interp.h"
#include "qemu/bswap.h"
#ifdef CONFIG_USER_ONLY
#include "linux-user/mmap.h"
#include <sys/mman.h>
#endif

#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>

static unsigned default_size(const CPUArchState* a) {
    return (a->long_mode || (a->seg[S_CS].attr & (1 << 14))) ? 4 : 2;
}

uint64_t x86_fetch_slow(DisasContext* ctx, unsigned size, uint64_t used) {
    CPUArchState* env = cpu_env(ctx->cpu);
    if (!env->long_mode) {
        used = (uint32_t)used;
    }
    if (used + size > X86_MAX_INSN_BYTES) {
        x86_fault(ctx->cpu, 13, 0);
    }
#ifdef CONFIG_STAT
    unsigned left = exec_page_remaining(x86_code_address(env, cpu_env(ctx->cpu)->pc));
    if (used <= left && used + size > left) {
        INTERP_COUNT(ctx->cpu, split_fetches);
    }
#endif
    uint64_t value = cpu_fetch(ctx->cpu, linear_address(env, S_CS, ctx->ip), size);
    interp_plugin_fetch(used, value, size);
    ctx->ip += size;
    if (!env->long_mode) {
        ctx->ip &= UINT32_MAX;
    }
    return value;
}

static uint64_t imm(DisasContext* d, unsigned size) {
    return size == 8 ? (uint64_t)sext(x86_fetch(d, 4), 4) : x86_fetch(d, size);
}

enum { X86_NO_REG = 32,
       X86_RIP_BASE,
       X86_MEM_OPERAND = X86_NO_REG };

#ifdef TARGET_X86_64
enum { X86_NATIVE_ADDR_SIZE = 8 };
#else
enum { X86_NATIVE_ADDR_SIZE = 4 };
#endif

static inline bool x86_has_sib(unsigned modrm, unsigned addr_size) {
    return modrm < 0xc0 && (modrm & 7) == 4 && addr_size != 2;
}

/* Both decoders use this plan. The interpreter fetches bytes on demand;
 * cache fill can only consume the supplied executable-page prefix. */
static X86Address x86_decode_address(const DisasContext* d, unsigned modrm, unsigned sib) {
    unsigned addr_size = d->addr_size, rex = d->rex;
    bool long_mode = cpu_env(d->cpu)->long_mode;
    bool override = d->segment >= 0 && (!long_mode || d->segment >= S_FS);
    unsigned base = modrm & 7;
    bool has_sib = x86_has_sib(modrm, addr_size);
    X86Address addr = {.base = X86_NO_REG, .index = X86_NO_REG, .segment = override ? d->segment : S_DS};

    if (addr_size == 2) {
        static const uint8_t bases[] = {R_BX, R_BX, R_BP, R_BP, R_SI, R_DI, R_BP, R_BX};
        static const uint8_t indices[] = {R_SI, R_DI, R_SI, R_DI};
        if (modrm >= 0x40 || base != 6) {
            addr.base = bases[base];
            addr.index = base < 4 ? indices[base] : X86_NO_REG;
            if (!override && addr.base == R_BP) {
                addr.segment = S_SS;
            }
        }
        return addr;
    }
    if (has_sib) {
        base = sib & 7;
        unsigned index = ((sib >> 3) & 7) | x86_rex_index(rex);
        if (index != R_SP) {
            addr.index = index;
            addr.scale = sib >> 6;
        }
    }
    if (modrm < 0x40 && base == 5) {
        if (long_mode && !has_sib) {
            addr.base = X86_RIP_BASE;
        }
    } else {
        addr.base = base | x86_rex_base(rex);
        if (!override && (base == R_SP || base == R_BP)) {
            addr.segment = S_SS;
        }
    }
    return addr;
}

static unsigned x86_displacement_size(unsigned modrm, unsigned sib, unsigned addr_size) {
    unsigned mode = modrm >> 6, base = modrm & 7;
    if (mode == 1) {
        return 1;
    }
    if (mode == 2) {
        return addr_size == 2 ? 2 : 4;
    }
    if (addr_size == 2) {
        return base == 6 ? 2 : 0;
    }
    return (base == 4 ? sib & 7 : base) == 5 ? 4 : 0;
}

static inline int32_t x86_displacement(unsigned modrm, uint64_t raw, unsigned size,
                                       unsigned disp8_scale) {
    if (size == 1) {
        return (int8_t)raw * (int)disp8_scale;
    }
    /* mod=00, r/m=110 in 16-bit addressing is an absolute disp16. */
    return size == 2 && modrm < 0x40 ? raw : sext(raw, size);
}

static inline uint64_t x86_address_offset(const CPUArchState* a, X86Address addr, uint64_t next) {
    uint64_t offset = (int64_t)addr.displacement;
    if (addr.base < X86_NO_REG) {
        offset += x86_gpr(a, addr.base);
    } else if (addr.base == X86_RIP_BASE) {
        offset += next;
    }
    if (addr.index != X86_NO_REG) {
        offset += x86_gpr(a, addr.index) << addr.scale;
    }
    return offset;
}

static Operand decode_modrm(DisasContext* d, unsigned byte,
                            unsigned* indexed_reg, unsigned* index_scale,
                            unsigned* base_reg, unsigned disp8_scale) {
    unsigned mode = byte >> 6, base = byte & 7;
    Operand rm = {.mem = mode != 3,
                  .group = (byte >> 3) & 7,
                  .encoding = byte,
                  .reg = base | x86_rex_base(d->rex),
                  .segment = S_DS};
    if (indexed_reg && !x86_has_sib(byte, d->addr_size)) {
        x86_undefined_instruction(d->cpu);
    }
    if (!rm.mem) {
        return rm;
    }
    unsigned sib = x86_has_sib(byte, d->addr_size) ? x86_fetch(d, 1) : 0;
    X86Address addr = x86_decode_address(d, byte, sib);
    unsigned ds = x86_displacement_size(byte, sib, d->addr_size);
    if (ds) {
        addr.displacement = x86_displacement(byte, x86_fetch(d, ds), ds, disp8_scale);
    }
    if (indexed_reg) {
        *indexed_reg = ((sib >> 3) & 7) | x86_rex_index(d->rex);
        *index_scale = sib >> 6;
        addr.index = X86_NO_REG;
    }
    if (base_reg) {
        *base_reg = addr.base;
    }
    rm.offset = x86_address_offset(cpu_env(d->cpu), addr, 0);
    rm.segment = addr.segment;
    rm.rip_relative = addr.base == X86_RIP_BASE;
    return rm;
}

Operand x86_decode_modrm(DisasContext* d) {
    return x86_decode_modrm_byte(d, x86_fetch(d, 1));
}

Operand x86_decode_modrm_byte(DisasContext* d, unsigned byte) {
    return x86_decode_modrm_scaled(d, byte, 1);
}

Operand x86_decode_modrm_scaled(DisasContext* d, unsigned byte, unsigned disp8_scale) {
    return decode_modrm(d, byte, NULL, NULL, NULL, disp8_scale);
}

Operand x86_decode_vsib(DisasContext* d, unsigned* index, unsigned* scale, unsigned disp8_scale) {
    return decode_modrm(d, x86_fetch(d, 1), index, scale, NULL, disp8_scale);
}

Operand x86_decode_mpx_operand(DisasContext* ctx, unsigned byte, bool mib,
                               uint64_t* base, uint64_t* pointer) {
    unsigned index = R_SP, scale, base_reg = X86_NO_REG;
    bool has_sib = byte < 0xc0 && (byte & 7) == 4;
    Operand rm = decode_modrm(ctx, byte, mib && has_sib ? &index : NULL, &scale, &base_reg, 1);
    *base = base_reg < X86_NO_REG ? reg_read(ctx, base_reg, ctx->addr_size) : 0;
    *pointer = index != R_SP ? reg_read(ctx, index, ctx->addr_size) : 0;
    return rm;
}

#ifdef TARGET_X86_64
Operand x86_decode_tile_sib(DisasContext* d, unsigned modrm, uint64_t* stride) {
    unsigned index, scale;
    Operand rm = decode_modrm(d, modrm, &index, &scale, NULL, 1);
    *stride = index == R_SP ? 0 : x86_gpr(cpu_env(d->cpu), index) << scale;
    return rm;
}
#endif

static uint64_t offset(DisasContext* d, Operand rm) {
    return (rm.offset + (rm.rip_relative ? d->ip : 0)) & mask(d->addr_size);
}

uint64_t x86_operand_address(DisasContext* d, Operand rm) {
    return linear_address(cpu_env(d->cpu), rm.segment, offset(d, rm));
}

#ifdef TARGET_X86_64
uint64_t x86_canonical_operand_address(DisasContext* ctx, Operand rm, unsigned size) {
    uint64_t first = x86_operand_address(ctx, rm), last = first + size - 1;
    if (last < first || x86_canonicalize(cpu_env(ctx->cpu), first) != first ||
        x86_canonicalize(cpu_env(ctx->cpu), last) != last) {
        x86_fault(ctx->cpu, rm.segment == S_SS ? 12 : 13, 0);
    }
    return first;
}
#endif

uint64_t x86_vsib_address(DisasContext* d, Operand rm, uint64_t index, unsigned scale) {
    rm.offset += index << scale;
    return x86_operand_address(d, rm);
}

uint64_t x86_read_operand(DisasContext* d, Operand rm, unsigned n) {
    return rm.mem ? cpu_ld(d->cpu, x86_operand_address(d, rm), n) : reg_read(d, rm.reg, n);
}

void x86_write_operand(DisasContext* d, Operand rm, unsigned n, uint64_t value) {
    if (rm.mem) {
        cpu_st(d->cpu, x86_operand_address(d, rm), n, value & mask(n));
    } else {
        reg_write(d, rm.reg, n, value);
    }
}

static inline void x86_store_with_flags(CPUState* cpu, uint64_t addr, unsigned n,
                                        uint64_t value, uint64_t old_flags) {
    uint64_t flags = x86_flags(cpu_env(cpu));

    /* A failed store leaves the incoming condition flags visible. */
    x86_set_flags(cpu_env(cpu), old_flags);
    cpu_st(cpu, addr, n, value & mask(n));
    x86_set_flags(cpu_env(cpu), flags);
}

void x86_write_operand_with_flags(DisasContext* d, Operand rm, unsigned n,
                                  uint64_t value, uint64_t old_flags) {
    if (rm.mem) {
        x86_store_with_flags(d->cpu, x86_operand_address(d, rm), n, value, old_flags);
    } else {
        reg_write(d, rm.reg, n, value);
    }
}

static inline uint64_t x86_result_flags(uint64_t value, uint64_t sign) {
    return (value == 0 ? ZF : 0) | ((value & sign) ? SF : 0) |
           (__builtin_parity((unsigned)value & 255) == 0 ? PF : 0);
}

uint64_t x86_szp_flags(uint64_t v, unsigned n) {
    return x86_result_flags(v & mask(n), 1ULL << (n * 8 - 1));
}

static inline unsigned x86_sub_overflow_aux(uint64_t x, uint64_t y, uint64_t result, uint64_t sign) {
    return (((x ^ y) & (x ^ result) & sign) ? OF : 0) | ((x ^ y ^ result) & AF);
}

static inline void x86_cmp_flags(CPUArchState* a, unsigned n, uint64_t x, uint64_t y) {
    uint64_t width = mask(n), sign = (width >> 1) + 1;
    x &= width;
    y &= width;
    uint64_t result = (x - y) & width;
    x86_set_cc(a, (x < y ? CF : 0) |
                      x86_sub_overflow_aux(x, y, result, sign) | x86_result_flags(result, sign));
}

static inline void x86_test_flags(CPUArchState* a, unsigned n, uint64_t x, uint64_t y) {
    x86_set_cc(a, x86_szp_flags(x & y, n));
}

static inline uint64_t x86_alu_result(CPUArchState* a, unsigned op, unsigned n, uint64_t x, uint64_t y) {
    uint64_t c = (op == ADC || op == SBB) ? x86_flags(a) & CF : 0;
    uint64_t result, flags = 0;
    uint64_t width = mask(n), sign = (width >> 1) + 1;
    x &= width;
    y &= width;
    switch (op) {
    case ADD:
    case ADC:
        result = (x + y + c) & width;
        flags = (result < x || (c && result == x)) ? CF : 0;
        flags |= (~(x ^ y) & (x ^ result) & sign) ? OF : 0;
        flags |= (x ^ y ^ result) & AF;
        break;
    case SUB:
    case SBB:
    case CMP:
        result = x - y - c;
        flags = (x < y || (c && x == y)) ? CF : 0;
        flags |= x86_sub_overflow_aux(x, y, result, sign);
        break;
    case AND:
        result = x & y;
        break;
    case XOR:
        result = x ^ y;
        break;
    default:
        result = x | y;
        break;
    }
    result &= width;
    x86_set_cc(a, flags | x86_result_flags(result, sign));
    return result;
}

uint64_t x86_alu(CPUArchState* a, unsigned op, unsigned n, uint64_t x, uint64_t y) {
    return x86_alu_result(a, op, n, x, y);
}

/* INC and DEC preserve the incoming carry, including for locked and APX forms. */
uint64_t x86_incdec(CPUArchState* a, unsigned size, uint64_t value, bool dec) {
    uint64_t carry = x86_flags(a) & CF;
    uint64_t result = x86_alu_result(a, dec ? SUB : ADD, size, value, 1);
    x86_update_flags(a, CF, carry);
    return result;
}

static inline bool x86_test_condition(unsigned f, unsigned cc) {
    bool v;
    switch ((cc >> 1) & 7) {
    case 0:
        v = f & OF;
        break;
    case 1:
        v = f & CF;
        break;
    case 2:
        v = f & ZF;
        break;
    case 3:
        v = f & (CF | ZF);
        break;
    case 4:
        v = f & SF;
        break;
    case 5:
        v = f & PF;
        break;
    case 6:
        v = !!(f & SF) != !!(f & OF);
        break;
    default:
        v = (f & ZF) || (!!(f & SF) != !!(f & OF));
        break;
    }
    return v ^ (cc & 1);
}

bool x86_condition(const CPUArchState* a, unsigned cc) {
    return x86_test_condition(x86_flags(a), cc);
}

unsigned x86_stack_operand_size(DisasContext* d) {
    return cpu_env(d->cpu)->long_mode && d->op_size == 4 ? 8 : d->op_size;
}

/* Intel near calls, jumps and returns use RIP in 64-bit mode even with 66h. */
static unsigned near_branch_size(const DisasContext* d) {
    return cpu_env(d->cpu)->long_mode ? 8 : d->op_size;
}

static unsigned stack_addr(const CPUArchState* a) {
    return a->long_mode ? 8 : (a->seg[S_SS].attr & 0x4000) ? 4
                                                           : 2;
}

uint64_t x86_stack_address(const CPUArchState* a, int64_t displacement) {
    return linear_address(a, S_SS, (x86_gpr(a, R_SP) + displacement) & mask(stack_addr(a)));
}

void x86_advance_stack(CPUArchState* a, int64_t displacement) {
    x86_gpr_write(a, R_SP, stack_addr(a), 0, x86_gpr(a, R_SP) + displacement);
}

void x86_push(CPUState* cpu, uint64_t v, unsigned n) {
    CPUArchState* a = cpu_env(cpu);
    unsigned s = stack_addr(a);
    uint64_t sp = (x86_gpr(a, R_SP) - n) & mask(s);
    cpu_st(cpu, linear_address(a, S_SS, sp), n, v & mask(n));
    x86_gpr_write(a, R_SP, s, 0, sp);
}

uint64_t x86_pop(CPUState* cpu, unsigned n) {
    CPUArchState* a = cpu_env(cpu);
    unsigned s = stack_addr(a);
    uint64_t sp = x86_gpr_read(a, R_SP, s, 0);
    uint64_t v = cpu_ld(cpu, linear_address(a, S_SS, sp), n);
    x86_gpr_write(a, R_SP, s, 0, sp + n);
    return v;
}

static inline void x86_near_call(CPUState* cpu, uint64_t ip, unsigned n, bool track_shadow) {
    CPUArchState* a = cpu_env(cpu);
    if (unlikely(x86_shadow_enabled(a)) && track_shadow) {
        unsigned width = a->long_mode ? 8 : 4;
        uint64_t ssp = a->ssp - width;
        uint64_t sp = (x86_gpr(a, R_SP) - n) & mask(stack_addr(a));
        x86_probe(cpu, linear_address(a, S_SS, sp), n, true);
        x86_shadow_store(cpu, ssp, width, x86_cpl(a), ip & mask(n));
        x86_push(cpu, ip, n);
        a->ssp = ssp;
    } else {
        x86_push(cpu, ip, n);
    }
}

static inline uint64_t x86_near_return(CPUState* cpu, unsigned n) {
    CPUArchState* a = cpu_env(cpu);
    if (unlikely(x86_shadow_enabled(a))) {
        unsigned s = stack_addr(a);
        uint64_t sp = x86_gpr_read(a, R_SP, s, 0);
        uint64_t ip = cpu_ld(cpu, linear_address(a, S_SS, sp), n);
        x86_shadow_pop_return(cpu, ip, 1); /* #CP(NEAR-RET) */
        x86_gpr_write(a, R_SP, s, 0, sp + n);
        return ip;
    }
    return x86_pop(cpu, n);
}

static inline void x86_rotate_flags(CPUArchState* a, bool right, unsigned bits, uint64_t value,
                                    uint64_t carry) {
    uint64_t msb = value >> (bits - 1);
    uint64_t overflow = msb ^ (right ? (value >> (bits - 2)) & 1 : carry);
    x86_update_flags(a, CF | OF, carry | (overflow ? OF : 0));
}

static inline uint64_t x86_rotate(CPUArchState* a, bool right, unsigned bits, uint64_t v,
                                  unsigned count) {
    v = insn_ror(v, right ? count : -count, bits);
    x86_rotate_flags(a, right, bits, v, right ? v >> (bits - 1) : v & 1);
    return v;
}

#ifndef X86_HAVE_APX
static
#endif
    uint64_t x86_shift(CPUArchState* a, unsigned op, unsigned n, uint64_t v, unsigned count) {
    unsigned bits = 8 * n;
    uint64_t old = v, carry;
    count &= n == 8 ? 63 : 31;
    if (!count) {
        return v;
    }
    if (op < 2) {
        return x86_rotate(a, op == 1, bits, v, count);
    }
    if (op < 4) {
        bool right = op == 3;
        /* RCL/RCR rotate the operand and CF as one (bits + 1)-bit
         * value. Only byte and word counts can wrap after masking.
         * Split the wraparound shift to avoid shifting by 64. */
        if (n < 4) {
            count %= bits + 1;
            if (!count) {
                return v;
            }
        }
        unsigned remaining = bits - count;
        uint64_t cf = x86_flags(a) & CF;
        if (right) {
            carry = (v >> (count - 1)) & 1;
            v = (v >> count) | (cf << remaining) | ((v << remaining) << 1);
        } else {
            carry = (v >> remaining) & 1;
            v = (v << count) | (cf << (count - 1)) | ((v >> remaining) >> 1);
        }
        v &= mask(n);
        x86_rotate_flags(a, right, bits, v, carry);
    } else {
        if (op == 4 || op == 6) {
            carry = count <= bits ? (v >> (bits - count)) & 1 : 0;
            v = (v << count) & mask(n);
        } else if (op == 5) {
            carry = (v >> (count - 1)) & 1;
            v >>= count;
        } else {
            carry = ((uint64_t)sext(v, n) >> (count - 1)) & 1;
            v = (sext(v, n) >> count) & mask(n);
        }
        x86_set_cc(a, carry | x86_szp_flags(v, n));
        if (count == 1 && (((old ^ v) >> (bits - 1)) & 1)) {
            x86_update_flags(a, OF, OF);
        }
    }
    return v;
}

uint64_t x86_imul(CPUArchState* a, uint64_t x, uint64_t y, unsigned n) {
    __int128 result = (__int128)sext(x, n) * sext(y, n);
    x86_update_flags(a, CF | OF, 0);
    if (result != sext(result, n)) {
        x86_update_flags(a, CF | OF, CF | OF);
    }
    return result & mask(n);
}

void x86_probe(CPUState* cpu, uint64_t addr, unsigned size, bool write) {
#ifdef CONFIG_USER_ONLY
    if (size) {
        linux_user_access(cpu, addr, size, write ? PROT_WRITE : PROT_READ);
    }
#else
    while (size) {
        interp_translate(cpu, addr, write ? MMU_DATA_STORE : MMU_DATA_LOAD);
        unsigned n = exec_page_remaining(addr);
        if (n >= size) {
            break;
        }
        size -= n;
        addr += n;
    }
#endif
}

_Noreturn void x86_fault(CPUState* cpu, unsigned vector, unsigned error) {
    cpu->exception_index = vector;
    cpu->exception_error = error;
    cpu_loop_exit(cpu);
}

void interp_cpu_deliver_exception(CPUState* cpu) {
    unsigned vector = cpu->exception_index;
    bool has_error = vector == 8 || (vector >= 10 && vector <= 14) || vector == 17 || vector == 21;
    x86_interrupt(cpu, vector, has_error, cpu->exception_error);
}

static void string_op(DisasContext* d, unsigned op) {
    CPUState* cpu = d->cpu;
    CPUArchState* a = cpu_env(cpu);
    unsigned n = op & 1 ? d->op_size : 1, as = d->addr_size;
    unsigned kind = op & ~1U;
    int step = x86_flags(a) & DF ? -(int)n : (int)n;
    uint64_t count = d->rep ? reg_read(d, R_CX, as) : 1;
    if (kind <= 0x6e) {
        x86_check_port_access(cpu, x86_gpr(a, R_DX) & 65535, n);
    }
    while (count) {
        uint64_t si = reg_read(d, R_SI, as), di = reg_read(d, R_DI, as);
        uint64_t src = linear_address(a, d->segment < 0 ? S_DS : d->segment, si);
        uint64_t dst = linear_address(a, S_ES, di);
        bool src_used = kind == 0x6e || kind == 0xa4 || kind == 0xa6 || kind == 0xac;
        bool dst_used = kind != 0x6e && kind != 0xac;
        uint64_t x = src_used ? cpu_ld(cpu, src, n) : reg_read(d, R_AX, n);
        switch (kind) {
        case 0x6c:
            cpu_st(cpu, dst, n, x86_in(cpu, x86_gpr(a, R_DX) & 65535, n));
            break;
        case 0x6e:
            x86_out(cpu, x86_gpr(a, R_DX) & 65535, n, x);
            break;
        case 0xa4:
        case 0xaa:
            cpu_st(cpu, dst, n, x);
            break;
        case 0xa6:
        case 0xae:
            x86_alu(a, CMP, n, x, cpu_ld(cpu, dst, n));
            break;
        case 0xac:
            reg_write(d, R_AX, n, x);
            break;
        }
        if (src_used) {
            reg_write(d, R_SI, as, si + step);
        }
        if (dst_used) {
            reg_write(d, R_DI, as, di + step);
        }
        count--;
        if (d->rep) {
            reg_write(d, R_CX, as, count);
            if ((kind == 0xa6 || kind == 0xae) && !!(x86_flags(a) & ZF) != (d->rep == 0xf3)) {
                break;
            }
            if (d->single_step && count) {
                d->ip = cpu_env(cpu)->pc;
                break;
            }
        }
    }
}

#ifndef X86_HAVE_APX
static
#endif
    void x86_muldiv(DisasContext* d, unsigned op, uint64_t v, unsigned n) {
    CPUArchState* a = cpu_env(d->cpu);
    unsigned bits = 8 * n;
    uint64_t ax = reg_read(d, R_AX, n), lo, hi;
    if (op < 6) {
        unsigned __int128 product = op == 4
                                        ? (unsigned __int128)v * ax
                                        : (unsigned __int128)((__int128)sext(v, n) * sext(ax, n));
        lo = product & mask(n);
        hi = (product >> bits) & mask(n);
        bool overflow = op == 4 ? hi != 0 : (__int128)product != sext(lo, n);
        x86_update_flags(a, CF | OF, overflow ? CF | OF : 0);
    } else {
        hi = n == 1 ? x86_gpr_read(a, R_AX, 1, 8) : reg_read(d, R_DX, n);
        unsigned __int128 dividend = ((unsigned __int128)hi << bits) | ax;
        bool neg = op == 7 && sext(hi, n) < 0;
        bool negdiv = op == 7 && sext(v, n) < 0;
        if (neg) {
            dividend = -dividend;
            if (bits < 64) {
                dividend &= ((unsigned __int128)1 << (2 * bits)) - 1;
            }
        }
        uint64_t divisor = negdiv ? -v & mask(n) : v;
        unsigned __int128 max_q = op == 6 ? mask(n) : (1ULL << (bits - 1)) - (neg == negdiv);
        if (!divisor || dividend / divisor > max_q) {
            x86_fault(d->cpu, 0, 0);
        }
        lo = dividend / divisor;
        hi = dividend % divisor;
        if (neg != negdiv) {
            lo = -lo;
        }
        if (neg) {
            hi = -hi;
        }
    }
    if (n == 1) {
        reg_write(d, R_AX, 2, (lo & 255) | ((hi & 255) << 8));
    } else {
        reg_write(d, R_AX, n, lo);
        reg_write(d, R_DX, n, hi);
    }
}

static void incdec(DisasContext* d, Operand rm, unsigned n, bool dec) {
    CPUArchState* a = cpu_env(d->cpu);
    uint64_t old_flags = x86_flags(a);
    uint64_t value = x86_incdec(a, n, x86_read_operand(d, rm, n), dec);
    x86_write_operand_with_flags(d, rm, n, value, old_flags);
}

static bool x86_consume_prefix(DisasContext* d, unsigned op, bool* ad) {
    switch (op) {
    case 0x26:
        d->segment = S_ES;
        break;
    case 0x2e:
        d->segment = S_CS;
        break;
    case 0x36:
        d->segment = S_SS;
        break;
    case 0x3e:
        d->segment = S_DS;
        break;
    case 0x64:
        d->segment = S_FS;
        break;
    case 0x65:
        d->segment = S_GS;
        break;
    case 0x66:
        d->override_op = true;
        break;
    case 0x67:
        *ad = true;
        break;
    case 0xf0:
        d->lock = true;
        break;
    case 0xf2:
    case 0xf3:
        d->rep = op;
        break;
    default:
        if (cpu_env(d->cpu)->long_mode && (op & 0xf0) == 0x40) {
            d->rex = op;
            return true;
        }
        return false;
    }
    d->rex = 0;
    return true;
}

static void x86_prefix_sizes(DisasContext* d, bool ad) {
    const CPUArchState* a = cpu_env(d->cpu);
    d->op_size = default_size(a);
    if (d->override_op) {
        d->op_size = 6 - d->op_size;
    }
    if (d->rex & 8) {
        d->op_size = 8;
    }
    d->addr_size =
        a->long_mode ? (ad ? 4 : 8) : (ad ? 6 - default_size(a) : default_size(a));
}

static unsigned prefixes(DisasContext* d) {
    bool ad = false;
    for (unsigned i = 0; i < X86_MAX_INSN_BYTES; i++) {
        unsigned op = x86_fetch(d, 1);
        if (x86_consume_prefix(d, op, &ad)) {
            continue;
        }
#ifdef X86_HAVE_APX
        if (op == 0xd5 && x86_apx_enabled(cpu_env(d->cpu))) {
            unsigned rex2 = x86_fetch(d, 1);
            if (d->rex) {
                x86_undefined_instruction(d->cpu);
            }
            d->rex = 0x40 | (rex2 & 15) | ((rex2 & 0x70) << 4);
            d->rex2 = true;
            op = x86_fetch(d, 1) | ((rex2 & 0x80) << 1);
        }
#endif
        x86_prefix_sizes(d, ad);
        return op;
    }
    x86_fault(d->cpu, 13, 0);
}

static bool x86_decode_cached_modrm(const uint8_t* code, unsigned available, const DisasContext* d,
                                    X86DecodedInsn* insn, unsigned* rm, unsigned* reg) {
    unsigned modrm = code[insn->length++];
    unsigned base = modrm & 7;
    *reg = ((modrm >> 3) & 7) | x86_rex_reg(d->rex);
    if (modrm >= 0xc0) {
        *rm = base | x86_rex_base(d->rex);
        return true;
    }

    unsigned sib = 0;
    if (x86_has_sib(modrm, d->addr_size)) {
        if (insn->length == available) {
            return false;
        }
        sib = code[insn->length++];
    }
    unsigned ds = x86_displacement_size(modrm, sib, d->addr_size);
    if (insn->length + ds > available) {
        return false;
    }
    insn->address = x86_decode_address(d, modrm, sib);
    insn->has_address = true;
    /* Specialize the native address size. Keep overrides and FS/GS generic. */
    insn->base_disp = d->addr_size == X86_NATIVE_ADDR_SIZE &&
                      insn->mode == 8 * X86_NATIVE_ADDR_SIZE && insn->address.segment < S_FS &&
                      insn->address.base < X86_NO_REG && insn->address.index == X86_NO_REG;
    if (ds) {
        uint64_t raw = ldn_le_p(code + insn->length, ds);
        insn->address.displacement = x86_displacement(modrm, raw, ds, 1);
        insn->length += ds;
    }
    *rm = X86_MEM_OPERAND;
    return true;
}

static inline uint64_t x86_read_cached_operand(CPUState* cpu, unsigned reg, unsigned size,
                                               unsigned shift, uint64_t addr) {
    return reg == X86_MEM_OPERAND ? cpu_ld(cpu, addr, size) : x86_gpr_read(cpu_env(cpu), reg, size, shift);
}

static inline void x86_write_cached_rmw(CPUState* cpu, unsigned reg, unsigned size,
                                        unsigned shift, uint64_t addr, uint64_t value,
                                        uint64_t old_flags) {
    if (reg == X86_MEM_OPERAND) {
        x86_store_with_flags(cpu, addr, size, value, old_flags);
    } else {
        x86_gpr_write(cpu_env(cpu), reg, size, shift, value);
    }
}

static inline uint64_t replay_offset(const CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    return x86_address_offset(cpu_env(cpu), insn->address, next) & mask(insn->addr_size);
}

uint64_t x86_replay_address(const CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    if (likely(insn->base_disp)) {
        uint64_t offset = x86_gpr(cpu_env(cpu), insn->address.base) +
                          (int64_t)insn->address.displacement;
        /* In 32-bit mode the segment base can change between cache hits. */
        return X86_NATIVE_ADDR_SIZE == 8 ? offset : (uint32_t)(cpu_env(cpu)->seg[insn->address.segment].base + offset);
    }
    uint64_t offset = x86_address_offset(cpu_env(cpu), insn->address, next);
    if (likely(insn->addr_size == 8 && insn->address.segment < S_FS)) {
        return offset;
    }
    return linear_address(cpu_env(cpu), insn->address.segment, offset & mask(insn->addr_size));
}

static uint64_t replay_nop(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    return next;
}

static uint64_t replay_endbranch(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    x86_ibt_endbranch(cpu_env(cpu));
    return next;
}

static inline bool x86_replay_allowed(const CPUArchState* a, const X86DecodedInsn* insn) {
    /* Other indirect branch targets need the legacy bitmap check or a #CP. */
    return !x86_ibt_waiting(a) || insn->execute == replay_endbranch;
}

/* Bind the condition at decode time, using the same predicates as SETcc and CMOVcc. */
#define DEFINE_JCC(name, cc)                                                 \
    static uint64_t replay_##name(CPUState* cpu, const X86DecodedInsn* insn, \
                                  uint64_t next) {                           \
        bool taken = x86_test_condition(x86_flags(cpu_env(cpu)), cc);        \
        x86_mpx_branch(cpu_env(cpu), 0);                                     \
        return taken ? next + insn->immediate : next;                        \
    }

DEFINE_JCC(jo, 0)
DEFINE_JCC(jno, 1)
DEFINE_JCC(jb, 2)
DEFINE_JCC(jae, 3)
DEFINE_JCC(je, 4)
DEFINE_JCC(jne, 5)
DEFINE_JCC(jbe, 6)
DEFINE_JCC(ja, 7)
DEFINE_JCC(js, 8)
DEFINE_JCC(jns, 9)
DEFINE_JCC(jp, 10)
DEFINE_JCC(jnp, 11)
DEFINE_JCC(jl, 12)
DEFINE_JCC(jge, 13)
DEFINE_JCC(jle, 14)
DEFINE_JCC(jg, 15)
#undef DEFINE_JCC

static uint64_t replay_jmp(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    if (insn->operation) {
        x86_mpx_branch(cpu_env(cpu), 0);
    }
    return next + insn->immediate;
}

static uint64_t replay_call(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    x86_near_call(cpu, next, insn->size, insn->immediate != 0);
    return replay_jmp(cpu, insn, next);
}

static uint64_t replay_ret(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    next = x86_near_return(cpu, insn->size);
    x86_mpx_branch(cpu_env(cpu), 0);
    return next;
}

static uint64_t replay_push(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    x86_push(cpu, x86_gpr(cpu_env(cpu), insn->dst), insn->size);
    return next;
}

static uint64_t replay_push_imm(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    x86_push(cpu, insn->immediate, insn->size);
    return next;
}

static void x86_leave(CPUState* cpu, unsigned size) {
    CPUArchState* a = cpu_env(cpu);
    x86_gpr_write(a, R_SP, stack_addr(a), 0, x86_gpr(a, R_BP));
    x86_gpr_write(a, R_BP, size, 0, x86_pop(cpu, size));
}

static uint64_t replay_leave(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    x86_leave(cpu, insn->size);
    return next;
}

static uint64_t replay_pop(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    x86_gpr_write(cpu_env(cpu), insn->dst, insn->size, 0, x86_pop(cpu, insn->size));
    return next;
}

static uint64_t replay_lea(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    uint64_t offset = replay_offset(cpu, insn, next);
    x86_gpr_write(cpu_env(cpu), insn->dst, insn->size, 0, offset);
    return next;
}

static uint64_t replay_mov_reg(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    uint64_t value = x86_gpr_read(cpu_env(cpu), insn->src, insn->size, insn->src_shift);
    x86_gpr_write(cpu_env(cpu), insn->dst, insn->size, insn->dst_shift, value);
    return next;
}

static uint64_t replay_mov_reg32(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    CPUArchState* a = cpu_env(cpu);
    x86_gpr_write(a, insn->dst, 4, 0, x86_gpr_read(a, insn->src, 4, 0));
    return next;
}

static uint64_t replay_mov_reg64(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    CPUArchState* a = cpu_env(cpu);
    x86_set_gpr(a, insn->dst, x86_gpr(a, insn->src));
    return next;
}

static uint64_t replay_mov_imm(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    x86_gpr_write(cpu_env(cpu), insn->dst, insn->size, insn->dst_shift, insn->immediate);
    return next;
}

static uint64_t replay_load(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    uint64_t value = cpu_ld(cpu, x86_replay_address(cpu, insn, next), insn->size);
    x86_gpr_write(cpu_env(cpu), insn->dst, insn->size, insn->dst_shift, value);
    return next;
}

static uint64_t replay_store(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    uint64_t value = x86_gpr_read(cpu_env(cpu), insn->src, insn->size, insn->src_shift);
    cpu_st(cpu, x86_replay_address(cpu, insn, next), insn->size, value);
    return next;
}

static uint64_t replay_load32(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    uint64_t value = cpu_ld(cpu, x86_replay_address(cpu, insn, next), 4);
    x86_gpr_write(cpu_env(cpu), insn->dst, 4, 0, value);
    return next;
}

static uint64_t replay_store32(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    cpu_st(cpu, x86_replay_address(cpu, insn, next), 4, x86_gpr_read(cpu_env(cpu), insn->src, 4, 0));
    return next;
}

static uint64_t replay_load64(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    x86_set_gpr(cpu_env(cpu), insn->dst, cpu_ld(cpu, x86_replay_address(cpu, insn, next), 8));
    return next;
}

static uint64_t replay_store64(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    cpu_st(cpu, x86_replay_address(cpu, insn, next), 8, x86_gpr(cpu_env(cpu), insn->src));
    return next;
}

static inline uint64_t replay_read(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next,
                                   unsigned reg, unsigned size, unsigned shift) {
    if (reg == X86_MEM_OPERAND) {
        return cpu_ld(cpu, x86_replay_address(cpu, insn, next), size);
    }
    return x86_gpr_read(cpu_env(cpu), reg, size, shift);
}

static inline uint64_t replay_extend(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next, bool sign) {
    unsigned width = insn->operation;
    uint64_t value = replay_read(cpu, insn, next, insn->src, width, insn->src_shift);
    x86_gpr_write(cpu_env(cpu), insn->dst, insn->size, 0, sign ? (uint64_t)sext(value, width) : value);
    return next;
}

static uint64_t replay_movzx(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    return replay_extend(cpu, insn, next, false);
}

static uint64_t replay_movsx(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    return replay_extend(cpu, insn, next, true);
}

static inline void replay_write(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next,
                                uint64_t value) {
    if (insn->dst == X86_MEM_OPERAND) {
        cpu_st(cpu, x86_replay_address(cpu, insn, next), insn->size, value & mask(insn->size));
    } else {
        x86_gpr_write(cpu_env(cpu), insn->dst, insn->size, insn->dst_shift, value);
    }
}

static uint64_t replay_setcc(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    replay_write(cpu, insn, next, x86_condition(cpu_env(cpu), insn->operation));
    return next;
}

static uint64_t replay_cmovcc(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    /* The source can fault even when the condition is false. */
    uint64_t value = replay_read(cpu, insn, next, insn->src, insn->size, 0);
    if (!x86_condition(cpu_env(cpu), insn->operation)) {
        value = x86_gpr(cpu_env(cpu), insn->dst);
    }
    x86_gpr_write(cpu_env(cpu), insn->dst, insn->size, 0, value);
    return next;
}

static uint64_t replay_store_imm(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    replay_write(cpu, insn, next, insn->immediate);
    return next;
}

static uint64_t replay_test_imm(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    uint64_t value = replay_read(cpu, insn, next, insn->dst, insn->size, insn->dst_shift);
    x86_test_flags(cpu_env(cpu), insn->size, value, insn->immediate);
    return next;
}

static uint64_t x86_near_indirect(CPUState* cpu, uint64_t target, uint64_t next,
                                  unsigned size, bool call, unsigned rep, bool notrack) {
    const CPUArchState* a = cpu_env(cpu);
    if (unlikely(a->long_mode ? x86_canonicalize(a, target) != target : target > a->seg[S_CS].limit)) {
        x86_fault(cpu, 13, 0);
    }
    if (call) {
        x86_near_call(cpu, next, size, true);
    }
    x86_mpx_branch(cpu_env(cpu), rep);
    x86_ibt_track(cpu_env(cpu), true, notrack);
    return target;
}

static uint64_t replay_indirect_branch(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    uint64_t target = replay_read(cpu, insn, next, insn->dst, insn->size, 0);
    return x86_near_indirect(cpu, target, next, insn->size, insn->operation == 2,
                             insn->rep, insn->notrack);
}

static uint64_t replay_push_rm(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    uint64_t value = replay_read(cpu, insn, next, insn->dst, insn->size, 0);
    x86_push(cpu, value, insn->size);
    return next;
}

static uint64_t replay_bit_scan(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    uint64_t value = replay_read(cpu, insn, next, insn->src, insn->size, 0);
    x86_bit_scan(cpu_env(cpu), insn->dst, insn->size, value, insn->operation == 0xbd,
                 insn->rep == 0xf3);
    return next;
}

static uint64_t replay_test(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    uint64_t x = replay_read(cpu, insn, next, insn->dst, insn->size, insn->dst_shift);
    uint64_t y = x86_gpr_read(cpu_env(cpu), insn->src, insn->size, insn->src_shift);
    x86_test_flags(cpu_env(cpu), insn->size, x, y);
    return next;
}

static uint64_t replay_test_self32(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    uint32_t value = x86_gpr(cpu_env(cpu), insn->dst);
    x86_test_flags(cpu_env(cpu), 4, value, value);
    return next;
}

static uint64_t replay_test_self64(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    uint64_t value = x86_gpr(cpu_env(cpu), insn->dst);
    x86_test_flags(cpu_env(cpu), 8, value, value);
    return next;
}

static inline uint64_t replay_alu_operand(CPUState* cpu, const X86DecodedInsn* insn,
                                          uint64_t next, bool immediate) {
    uint64_t addr = insn->has_address ? x86_replay_address(cpu, insn, next) : 0;
    uint64_t x = x86_read_cached_operand(cpu, insn->dst, insn->size, insn->dst_shift, addr);
    uint64_t y = immediate ? (uint64_t)insn->immediate : x86_read_cached_operand(cpu, insn->src, insn->size, insn->src_shift, addr);
    if (insn->operation == CMP) {
        x86_cmp_flags(cpu_env(cpu), insn->size, x, y);
    } else {
        uint64_t old_flags = x86_flags(cpu_env(cpu));
        uint64_t result = x86_alu(cpu_env(cpu), insn->operation, insn->size, x, y);
        x86_write_cached_rmw(cpu, insn->dst, insn->size, insn->dst_shift, addr, result, old_flags);
    }
    return next;
}

static uint64_t replay_alu(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    return replay_alu_operand(cpu, insn, next, false);
}

static uint64_t replay_alu_imm(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    return replay_alu_operand(cpu, insn, next, true);
}

/* The opcode, width and source form are all known before a register ALU
 * instruction enters the cache. Keep the flag semantics in the shared ALU. */
#define DEFINE_REG_ALU(name, op, bits, bytes, form, rhs)                               \
    static uint64_t replay_##name##bits##_##form(CPUState* cpu,                        \
                                                 const X86DecodedInsn* insn,           \
                                                 uint64_t next) {                      \
        CPUArchState* a = cpu_env(cpu);                                                \
        uint64_t x = x86_gpr_read(a, insn->dst, bytes, 0), y = (rhs);                  \
        if ((op) == CMP) {                                                             \
            x86_cmp_flags(a, bytes, x, y);                                             \
        } else {                                                                       \
            x86_gpr_write(a, insn->dst, bytes, 0, x86_alu_result(a, op, bytes, x, y)); \
        }                                                                              \
        return next;                                                                   \
    }

#define REG_ALU_FORMS(name, op)                                            \
    DEFINE_REG_ALU(name, op, 32, 4, reg, x86_gpr_read(a, insn->src, 4, 0)) \
    DEFINE_REG_ALU(name, op, 32, 4, imm, insn->immediate)                  \
    DEFINE_REG_ALU(name, op, 64, 8, reg, x86_gpr_read(a, insn->src, 8, 0)) \
    DEFINE_REG_ALU(name, op, 64, 8, imm, insn->immediate)

REG_ALU_FORMS(add, ADD)
REG_ALU_FORMS(or, OR)
REG_ALU_FORMS(adc, ADC)
REG_ALU_FORMS(sbb, SBB)
REG_ALU_FORMS(and, AND)
REG_ALU_FORMS(sub, SUB)
REG_ALU_FORMS(xor, XOR)
REG_ALU_FORMS(cmp, CMP)
#undef REG_ALU_FORMS
#undef DEFINE_REG_ALU

static X86Replay* mov_handler(const X86DecodedInsn* insn) {
    static X86Replay* const loads[] = {replay_load, replay_load, replay_load32, replay_load64};
    static X86Replay* const stores[] = {replay_store, replay_store, replay_store32, replay_store64};
    static X86Replay* const regs[] = {replay_mov_reg, replay_mov_reg, replay_mov_reg32, replay_mov_reg64};
    unsigned width = ctz32(insn->size);

    if (insn->src == X86_MEM_OPERAND) {
        return loads[width];
    }
    if (insn->dst == X86_MEM_OPERAND) {
        return stores[width];
    }
    return regs[width];
}

static X86Replay* reg_alu_handler(unsigned op, unsigned size, bool immediate) {
#define ALU_ENTRY(name, op) [op] = { {replay_##name##32_reg, replay_##name##32_imm}, \
                                     {replay_##name##64_reg, replay_##name##64_imm} }
    static X86Replay* const handlers[][2][2] = {
        ALU_ENTRY(add, ADD),
        ALU_ENTRY(or, OR),
        ALU_ENTRY(adc, ADC),
        ALU_ENTRY(sbb, SBB),
        ALU_ENTRY(and, AND),
        ALU_ENTRY(sub, SUB),
        ALU_ENTRY(xor, XOR),
        ALU_ENTRY(cmp, CMP),
    };
#undef ALU_ENTRY
    return handlers[op][size == 8][immediate];
}

static uint64_t replay_imul(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    uint64_t x = replay_read(cpu, insn, next, insn->src, insn->size, 0);
    uint64_t y = x86_gpr_read(cpu_env(cpu), insn->dst, insn->size, 0);
    x86_gpr_write(cpu_env(cpu), insn->dst, insn->size, 0, x86_imul(cpu_env(cpu), y, x, insn->size));
    return next;
}

static uint64_t replay_imul_imm(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    uint64_t value = replay_read(cpu, insn, next, insn->src, insn->size, 0);
    uint64_t result = x86_imul(cpu_env(cpu), value, insn->immediate, insn->size);
    x86_gpr_write(cpu_env(cpu), insn->dst, insn->size, 0, result);
    return next;
}

static uint64_t replay_rotate_imm(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    CPUArchState* a = cpu_env(cpu);
    unsigned n = insn->size;
    uint64_t v = x86_gpr_read(a, insn->dst, n, 0);
    v = x86_rotate(a, insn->operation == 1, 8 * n, v, insn->immediate);
    x86_gpr_write(a, insn->dst, n, 0, v);
    return next;
}

static uint64_t replay_unary(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    uint64_t addr = insn->has_address ? x86_replay_address(cpu, insn, next) : 0;
    uint64_t value = x86_read_cached_operand(cpu, insn->dst, insn->size, insn->dst_shift, addr);
    uint64_t old_flags = x86_flags(cpu_env(cpu));
    switch (insn->operation) {
    case 0:
    case 1: /* INC/DEC */
        value = x86_incdec(cpu_env(cpu), insn->size, value, insn->operation);
        break;
    case 2: /* NOT */
        value = ~value;
        break;
    case 3: /* NEG */
        value = x86_alu(cpu_env(cpu), SUB, insn->size, 0, value);
        break;
    default:
        g_assert_not_reached();
    }
    x86_write_cached_rmw(cpu, insn->dst, insn->size, insn->dst_shift, addr, value, old_flags);
    return next;
}

static uint64_t replay_shift(CPUState* cpu, const X86DecodedInsn* insn, uint64_t next) {
    uint64_t addr = insn->has_address ? x86_replay_address(cpu, insn, next) : 0;
    uint64_t x = x86_read_cached_operand(cpu, insn->dst, insn->size, insn->dst_shift, addr);
    unsigned count = insn->immediate < 0 ? x86_gpr(cpu_env(cpu), R_CX) : (unsigned)insn->immediate;
    uint64_t old_flags = x86_flags(cpu_env(cpu));
    uint64_t result = x86_shift(cpu_env(cpu), insn->operation, insn->size, x, count);
    x86_write_cached_rmw(cpu, insn->dst, insn->size, insn->dst_shift, addr, result, old_flags);
    return next;
}

static inline uint64_t x86_next_ip(uint64_t ip, bool long_mode) {
    return long_mode ? ip : (uint32_t)ip;
}

static inline uint64_t x86_replay_cached_insn(CPUState* cpu, const X86DecodedInsn* insn,
                                              const uint8_t* code) {
    interp_plugin_bytes(code, insn->length);
    uint64_t next = insn->execute(cpu, insn, cpu_env(cpu)->pc + insn->length);
    return x86_next_ip(next, insn->mode == 64);
}

static bool cache_simd(const uint8_t* code, unsigned available, DisasContext* d,
                       X86DecodedInsn* insn, unsigned op, bool escaped) {
    X86Vex vex;
    unsigned pp = x86_sse_prefix(d);
    if (!escaped) {
        unsigned pos = insn->length;
        unsigned length = op == 0xc4 ? 3 : 2;
        if (!x86_vex_prefix_allowed(d) || pos + length > available ||
            (insn->mode != 64 && code[pos] < 0xc0)) {
            return false; /* Includes legacy LES/LDS. */
        }
        insn->length += length;
        vex = x86_decode_vex(d, op, code[pos], code[insn->length - 2], code[insn->length - 1]);
        if (vex.map != 1) {
            return false;
        }
        op = vex.opcode;
        pp = vex.prefix;
    }
    /* Keep the ModR/M register and r/m fields in encoding order, even
     * for stores. VZEROUPPER and VZEROALL have no ModR/M byte. */
    if (op != 0x77) {
        unsigned rm, reg;
        if (insn->length == available ||
            !x86_decode_cached_modrm(code, available, d, insn, &rm, &reg)) {
            return false;
        }
        insn->dst = reg;
        insn->src = rm;
        insn->simd.gp_size = d->rex & 8 ? 8 : 4;
        if (op >= 0x71 && op <= 0x73) {
            if (insn->length == available) {
                return false;
            }
            insn->simd.control = code[insn->length++];
        }
    }
    return x86_prepare_simd(insn, op, pp, escaped ? NULL : &vex);
}

/* Only inspect bytes from the current executable page, up to the x86 length limit. */
static bool x86_decode_cached_insn(CPUState* cpu, const uint8_t* code, unsigned available,
                                   unsigned mode, X86DecodedInsn* insn) {
    DisasContext d = {.cpu = cpu, .segment = -1};
    unsigned length = 0, op;
    bool ad = false;
    do {
        if (length == available) {
            return false;
        }
        op = code[length++];
    } while (x86_consume_prefix(&d, op, &ad));
    if (d.lock) {
        return false;
    }
    x86_prefix_sizes(&d, ad);
    unsigned rex = d.rex, size = d.op_size;
    bool escaped = op == 0x0f;
    if (escaped) {
        if (length == available) {
            return false;
        }
        op = code[length++];
    }

    *insn = (X86DecodedInsn){.mode = mode, .length = length, .size = size, .addr_size = d.addr_size};
    if (escaped && op == 0x1e && d.rep == 0xf3 && length < available &&
        code[length] == (mode == 64 ? 0xfa : 0xfb)) {
        insn->execute = replay_endbranch;
        insn->length++;
        return true;
    }
    if (escaped ? x86_is_sse_opcode(op) : (op == 0xc4 || op == 0xc5)) {
        return cache_simd(code, available, &d, insn, op, escaped);
    }
    if (d.rep && !(d.rep == 0xf2 && !escaped && op == 0xff) &&
        !(d.rep == 0xf3 && escaped && (op == 0xbc || op == 0xbd))) {
        return false;
    }
    insn->rep = d.rep;
    unsigned imm_size = 0;
    if (!escaped && op == 0x90 && !(rex & 1)) {
        insn->execute = replay_nop;
        return true;
    } else if (!escaped && mode != 64 && (op & 0xf0) == 0x40) {
        /* Long mode consumes these bytes as REX prefixes. */
        insn->execute = replay_unary;
        insn->operation = (op >> 3) & 1;
        insn->dst = op & 7;
    } else if (!escaped && (op == 0xa8 || op == 0xa9)) {
        insn->execute = replay_test_imm;
        insn->size = op & 1 ? size : 1;
        imm_size = MIN(insn->size, 4);
    } else if ((!escaped && (op & 0xf0) == 0x70) || (escaped && (op & 0xf0) == 0x80)) {
        static X86Replay* const jumps[16] = {
            replay_jo,
            replay_jno,
            replay_jb,
            replay_jae,
            replay_je,
            replay_jne,
            replay_jbe,
            replay_ja,
            replay_js,
            replay_jns,
            replay_jp,
            replay_jnp,
            replay_jl,
            replay_jge,
            replay_jle,
            replay_jg,
        };
        insn->execute = jumps[op & 15];
        imm_size = escaped ? (mode != 64 && size == 2 ? 2 : 4) : 1;
    } else if (!escaped && (op == 0xe8 || op == 0xe9 || op == 0xeb)) {
        insn->execute = op == 0xe8 ? replay_call : replay_jmp;
        insn->operation = op != 0xeb;
        imm_size = op == 0xeb ? 1 : (mode != 64 && size == 2 ? 2 : 4);
        insn->size = near_branch_size(&d);
    } else if (!escaped && ((op & 0xf0) == 0x50 || op == 0xc3)) {
        insn->execute = op == 0xc3 ? replay_ret : op & 8 ? replay_pop
                                                         : replay_push;
        insn->dst = (op & 7) | ((rex & 1) << 3);
        insn->size = op == 0xc3 ? near_branch_size(&d) : x86_stack_operand_size(&d);
    } else if (!escaped && op == 0xc9) {
        insn->execute = replay_leave;
        insn->size = x86_stack_operand_size(&d);
    } else if (!escaped && (op == 0x68 || op == 0x6a)) {
        insn->execute = replay_push_imm;
        insn->size = x86_stack_operand_size(&d);
        imm_size = op == 0x6a ? 1 : MIN(insn->size, 4);
    } else if (!escaped && (op & 0xf0) == 0xb0) {
        insn->execute = replay_mov_imm;
        insn->dst = (op & 7) | ((rex & 1) << 3);
        insn->size = op & 8 ? size : 1;
        imm_size = insn->size;
    } else if (!escaped && op < 0x40 && (op & 7) >= 4 && (op & 7) <= 5) {
        insn->execute = replay_alu_imm;
        insn->operation = op >> 3;
        insn->size = op & 1 ? size : 1;
        imm_size = MIN(insn->size, 4);
    } else {
        if (length == available) {
            return false;
        }
        unsigned modrm = code[length];
        unsigned rm, reg;
        if (escaped) {
            switch (op) {
            case 0x40 ... 0x4f:
                insn->execute = replay_cmovcc;
                insn->operation = op & 15;
                break;
            case 0x90 ... 0x9f:
                insn->execute = replay_setcc;
                insn->size = 1;
                insn->operation = op & 15;
                break;
            case 0x1f:
                if (modrm & 0x38) {
                    return false;
                }
                insn->execute = replay_nop;
                break;
            case 0xb6:
            case 0xb7:
            case 0xbe:
            case 0xbf:
                insn->execute = op & 8 ? replay_movsx : replay_movzx;
                insn->operation = 1 + (op & 1);
                break;
            case 0xbc:
            case 0xbd:
                insn->execute = replay_bit_scan;
                insn->operation = op;
                break;
            case 0xaf:
                insn->execute = replay_imul;
                break;
            default:
                return false;
            }
        } else if ((op & 0xfc) == 0x88) {
            insn->execute = replay_mov_reg;
            insn->size = op & 1 ? size : 1;
        } else if (op < 0x40 && (op & 7) < 4) {
            insn->execute = replay_alu;
            insn->operation = op >> 3;
            insn->size = op & 1 ? size : 1;
        } else {
            switch (op) {
            case 0x63:
                if (mode != 64) {
                    return false;
                }
                insn->execute = replay_movsx;
                insn->operation = MIN(size, 4);
                break;
            case 0x69:
            case 0x6b:
                insn->execute = replay_imul_imm;
                imm_size = op == 0x69 ? MIN(size, 4) : 1;
                break;
            case 0xc6:
            case 0xc7:
            case 0xf6:
            case 0xf7:
                if (op >= 0xf6 && (modrm & 0x30) == 0x10) {
                    insn->execute = replay_unary;
                    insn->operation = (modrm >> 3) & 7;
                    insn->size = op & 1 ? size : 1;
                    break;
                }
                if (modrm & 0x38) {
                    return false;
                }
                insn->execute = op < 0xf0 ? replay_store_imm : replay_test_imm;
                insn->size = op & 1 ? size : 1;
                imm_size = MIN(insn->size, 4);
                break;
            case 0xfe:
            case 0xff: {
                unsigned group = (modrm >> 3) & 7;
                if (group <= 1 && !d.rep) {
                    insn->execute = replay_unary;
                    insn->operation = group;
                    insn->size = op == 0xfe ? 1 : size;
                    break;
                }
                if (op == 0xff && group == 6 && !d.rep) {
                    insn->execute = replay_push_rm;
                    insn->size = x86_stack_operand_size(&d);
                    break;
                }
                if (op != 0xff || (group != 2 && group != 4)) {
                    return false;
                }
                insn->execute = replay_indirect_branch;
                insn->size = near_branch_size(&d);
                insn->operation = group;
                insn->notrack = d.segment == S_DS;
                break;
            }
            case 0x80:
            case 0x81:
            case 0x83:
                insn->execute = replay_alu_imm;
                insn->operation = (modrm >> 3) & 7;
                insn->size = op == 0x80 ? 1 : size;
                imm_size = op == 0x83 ? 1 : MIN(insn->size, 4);
                break;
            case 0x84:
            case 0x85:
                insn->execute = replay_test;
                insn->size = op & 1 ? size : 1;
                break;
            case 0x8d:
                if (modrm >= 0xc0) {
                    return false;
                }
                insn->execute = replay_lea;
                break;
            case 0xc0:
            case 0xc1:
            case 0xd0:
            case 0xd1:
            case 0xd2:
            case 0xd3:
                insn->execute = replay_shift;
                insn->size = op & 1 ? size : 1;
                insn->operation = (modrm >> 3) & 7;
                if (op < 0xd0) {
                    imm_size = 1;
                } else {
                    /* -1 selects CL. Immediate counts use an unsigned byte. */
                    insn->immediate = op & 2 ? -1 : 1;
                }
                break;
            default:
                return false;
            }
        }
        if (!x86_decode_cached_modrm(code, available, &d, insn, &rm, &reg)) {
            return false;
        }
        bool reg_dst = (escaped && insn->execute != replay_setcc) || op == 0x63 || op == 0x8d ||
                       insn->execute == replay_imul_imm ||
                       ((insn->execute == replay_mov_reg || insn->execute == replay_alu) && (op & 2));
        insn->dst = reg_dst ? reg : rm;
        insn->src = reg_dst ? rm : reg;
    }

    length = insn->length;
    if (length + imm_size > available) {
        return false;
    }
    if (imm_size) {
        uint64_t raw = ldn_le_p(code + length, imm_size);
        insn->immediate = insn->execute == replay_shift ? (uint8_t)raw : sext(raw, imm_size);
        insn->length += imm_size;
    }

    unsigned src_size = insn->execute == replay_movsx || insn->execute == replay_movzx ? insn->operation : insn->size;
    if (x86_high_byte_reg(insn->src, src_size, rex)) {
        insn->src -= 4;
        insn->src_shift = 8;
    }
    if (x86_high_byte_reg(insn->dst, insn->size, rex)) {
        insn->dst -= 4;
        insn->dst_shift = 8;
    }
    if (insn->execute == replay_mov_reg) {
        insn->execute = mov_handler(insn);
    } else if (insn->execute == replay_shift && insn->operation < 2 && !insn->has_address &&
               insn->size >= 4 && insn->immediate > 0 && (insn->immediate & (8 * insn->size - 1))) {
        /* A masked count of zero must leave all flags unchanged. */
        insn->execute = replay_rotate_imm;
    } else if (!insn->has_address && insn->size >= 4 &&
               (insn->execute == replay_alu || insn->execute == replay_alu_imm)) {
        insn->execute = reg_alu_handler(insn->operation, insn->size, insn->execute == replay_alu_imm);
    } else if (insn->execute == replay_test && insn->size >= 4 && insn->dst == insn->src) {
        insn->execute = insn->size == 4 ? replay_test_self32 : replay_test_self64;
    }
    return true;
}

#ifdef X86_HAVE_APX
static bool x86_rex2_primary(unsigned op) {
    if (op < 0x40) {
        return (op & 7) <= 5;
    }
    switch (op) {
    case 0x50 ... 0x5f:
    case 0x63:
    case 0x68 ... 0x6f:
    case 0x80:
    case 0x81:
    case 0x83 ... 0x99:
    case 0x9b ... 0x9f:
    case 0xa1:
    case 0xb0 ... 0xbf:
    case 0xc0 ... 0xc3:
    case 0xc6 ... 0xcd:
    case 0xcf:
    case 0xd0 ... 0xd3:
    case 0xd7 ... 0xdf:
    case 0xf4 ... 0xff:
        return true;
    default:
        return false;
    }
}
#endif

static uint64_t __attribute__((noinline))
x86_interpret(CPUState* cpu, const uint8_t* code, unsigned length) {
    CPUArchState* a = cpu_env(cpu);
    DisasContext decode = {
        .cpu = cpu,
        .ip = cpu_env(cpu)->pc,
        .code = code,
        .code_len = code ? length : 0,
        .segment = -1,
        .single_step = (x86_flags(a) & TF) != 0,
    };
    DisasContext* ctx = &decode;
    unsigned op = prefixes(ctx), n = ctx->op_size, reg;
    unsigned opreg = (op & 7) | x86_rex_base(ctx->rex);
    uint64_t x, y, z, old_flags;
    Operand rm;

    if (unlikely(x86_ibt_waiting(a))) {
        x86_ibt_precheck(ctx, op);
    }

#ifdef X86_HAVE_APX
    if (ctx->rex2) {
        if (op >= 0x100) {
            x86_execute_0f(ctx, op & 0xff);
            goto complete;
        }
        if (!x86_rex2_primary(op)) {
            x86_undefined_instruction(cpu);
        }
        if (op == 0xa1) { /* JMPABS */
            if (ctx->lock || ctx->rep || ctx->override_op || ctx->addr_size != 8 || n == 8) {
                x86_undefined_instruction(cpu);
            }
            ctx->ip = x86_fetch(ctx, 8);
            goto complete;
        }
    }
#endif

    if (unlikely(ctx->lock) && op != 0x0f && op != 0x86 && op != 0x87) {
        x86_execute_locked_primary(ctx, op);
    } else if (op < 0x40 && (op & 7) <= 5) {
        unsigned fn = op >> 3;
        n = (op & 1) ? n : 1;
        if (op & 4) {
            x = reg_read(ctx, R_AX, n);
            y = imm(ctx, n);
            z = x86_alu(a, fn, n, x, y);
            if (fn != CMP) {
                reg_write(ctx, R_AX, n, z);
            }
        } else {
            rm = x86_decode_modrm(ctx);
            reg = reg_field(ctx, rm);
            x = x86_read_operand(ctx, rm, n);
            y = reg_read(ctx, reg, n);
            old_flags = x86_flags(a);
            z = op & 2 ? x86_alu(a, fn, n, y, x) : x86_alu(a, fn, n, x, y);
            if (fn != CMP) {
                if (op & 2) {
                    reg_write(ctx, reg, n, z);
                } else {
                    x86_write_operand_with_flags(ctx, rm, n, z, old_flags);
                }
            }
        }
    } else if (op >= 0x40 && op <= 0x4f) {
        incdec(ctx, (Operand){.reg = opreg}, n, op & 8);
    } else if (op >= 0x50 && op <= 0x57) {
        x86_push(cpu, x86_gpr(a, opreg), x86_stack_operand_size(ctx));
    } else if (op >= 0x58 && op <= 0x5f) {
        reg_write(ctx, opreg, x86_stack_operand_size(ctx), x86_pop(cpu, x86_stack_operand_size(ctx)));
    } else if (op >= 0x70 && op <= 0x7f) {
        int64_t delta = sext(x86_fetch(ctx, 1), 1);
        if (x86_condition(a, op)) {
            ctx->ip += delta;
        }
        x86_mpx_branch(a, ctx->rep);
    } else if (op >= 0x90 && op <= 0x97) {
        if (opreg != R_AX) {
            x = reg_read(ctx, opreg, n);
            reg_write(ctx, opreg, n, x86_gpr(a, R_AX));
            reg_write(ctx, R_AX, n, x);
        }
    } else if (op >= 0xb0 && op <= 0xbf) {
        n = op & 8 ? n : 1;
        reg_write(ctx, opreg, n, x86_fetch(ctx, n));
    } else {
        switch (op) {
        case 0x06:
        case 0x0e:
        case 0x16:
        case 0x1e:
            x86_push(cpu, a->seg[op >> 3].selector, n);
            break;
        case 0x07:
        case 0x17:
        case 0x1f:
            x86_load_data_segment(ctx, op >> 3, x86_pop(cpu, n));
            break;
        case 0x0f:
            x86_execute_0f(ctx, x86_fetch(ctx, 1));
            break;
        case 0x27:
        case 0x2f:
        case 0x37:
        case 0x3f: /* Decimal adjustment */
        case 0xd4:
        case 0xd5:
            x86_decimal_adjust(ctx, op);
            break;
        case 0xd6: /* SALC */
            if (a->long_mode || ctx->lock) {
                x86_undefined_instruction(cpu);
            }
            reg_write(ctx, R_AX, 1, -(uint64_t)!!(x86_flags(a) & CF));
            break;
        case 0xc4:
        case 0xc5:
            x86_execute_vex(ctx, op);
            break;
        case 0x60:
            x = x86_gpr(a, R_SP);
            for (unsigned i = 0; i < 8; i++) {
                x86_push(cpu, i == R_SP ? x : x86_gpr(a, i), n);
            }
            break;
        case 0x61:
            for (int i = 7; i >= 0; i--) {
                x = x86_pop(cpu, n);
                if (i != R_SP) {
                    reg_write(ctx, i, n, x);
                }
            }
            break;
        case 0x62: { /* BOUND or EVEX */
            unsigned next = x86_fetch(ctx, 1);
            if (a->long_mode || next >= 0xc0) {
                x86_execute_evex(ctx, next);
                break;
            }
            if (ctx->lock) {
                x86_undefined_instruction(cpu);
            }
            rm = x86_decode_modrm_byte(ctx, next);
            uint64_t ea = x86_operand_address(ctx, rm);
            int64_t lower = sext(cpu_ld(cpu, ea, n), n);
            int64_t upper = sext(cpu_ld(cpu, ea + n, n), n);
            int64_t value = sext(reg_read(ctx, reg_field(ctx, rm), n), n);
            if (value < lower || value > upper) {
                if (x86_mpx_config(a) & 1) {
                    a->bndstatus = 0;
                }
                x86_fault(cpu, 5, 0);
            }
            break;
        }
        case 0x63:
            rm = x86_decode_modrm(ctx);
            if (a->long_mode) {
                unsigned src_size = n == 8 ? 4 : n;
                reg_write(ctx, reg_field(ctx, rm), n, sext(x86_read_operand(ctx, rm, src_size), src_size));
            } else {
                x = x86_read_operand(ctx, rm, 2);
                y = reg_read(ctx, reg_field(ctx, rm), 2) & 3;
                x86_update_flags(a, ZF, 0);
                if ((x & 3) < y) {
                    x86_write_operand(ctx, rm, 2, (x & ~3U) | y);
                    x86_update_flags(a, ZF, ZF);
                }
            }
            break;
        case 0x68:
        case 0x6a:
            x = op == 0x6a ? (uint64_t)sext(x86_fetch(ctx, 1), 1) : imm(ctx, x86_stack_operand_size(ctx));
            x86_push(cpu, x, x86_stack_operand_size(ctx));
            break;
        case 0x69:
        case 0x6b:
            rm = x86_decode_modrm(ctx);
            x = op == 0x6b ? (uint64_t)sext(x86_fetch(ctx, 1), 1) : imm(ctx, n);
            reg_write(ctx, reg_field(ctx, rm), n, x86_imul(a, x86_read_operand(ctx, rm, n), x, n));
            break;
        case 0x6c:
        case 0x6d:
        case 0x6e:
        case 0x6f:
        case 0xa4:
        case 0xa5:
        case 0xa6:
        case 0xa7:
        case 0xaa:
        case 0xab:
        case 0xac:
        case 0xad:
        case 0xae:
        case 0xaf:
            string_op(ctx, op);
            break;
        case 0x80:
        case 0x81:
        case 0x82:
        case 0x83:
            if (op == 0x82 && a->long_mode) {
                x86_undefined_instruction(cpu);
            }
            rm = x86_decode_modrm(ctx);
            n = op & 1 ? n : 1;
            x = op == 0x83 ? (uint64_t)sext(x86_fetch(ctx, 1), 1) : imm(ctx, n);
            old_flags = x86_flags(a);
            z = x86_alu(a, rm.group, n, x86_read_operand(ctx, rm, n), x);
            if (rm.group != CMP) {
                x86_write_operand_with_flags(ctx, rm, n, z, old_flags);
            }
            break;
        case 0x84:
        case 0x85:
            rm = x86_decode_modrm(ctx);
            n = op & 1 ? n : 1;
            x86_test_flags(a, n, x86_read_operand(ctx, rm, n), reg_read(ctx, reg_field(ctx, rm), n));
            break;
        case 0x86:
        case 0x87:
            rm = x86_decode_modrm(ctx);
            n = op & 1 ? n : 1;
            reg = reg_field(ctx, rm);
            y = reg_read(ctx, reg, n);
            if (rm.mem) {
                x = x86_memory_rmw(ctx, rm, n, (X86Rmw){.op = X86_RMW_XCHG, .source = y});
            } else {
                if (ctx->lock) {
                    x86_undefined_instruction(cpu);
                }
                x = reg_read(ctx, rm.reg, n);
                reg_write(ctx, rm.reg, n, y);
            }
            reg_write(ctx, reg, n, x);
            break;
        case 0x88:
        case 0x89:
        case 0x8a:
        case 0x8b:
            rm = x86_decode_modrm(ctx);
            n = op & 1 ? n : 1;
            reg = reg_field(ctx, rm);
            if (op & 2) {
                reg_write(ctx, reg, n, x86_read_operand(ctx, rm, n));
            } else {
                x86_write_operand(ctx, rm, n, reg_read(ctx, reg, n));
            }
            break;
        case 0x8c:
        case 0x8e:
            rm = x86_decode_modrm(ctx);
            if (rm.group >= 6) {
                cpu_fault(cpu, "bad segment %u", rm.group);
            }
            if (op == 0x8c) {
                x86_write_operand(ctx, rm, rm.mem ? 2 : n, a->seg[rm.group].selector);
            } else {
                x86_load_data_segment(ctx, rm.group, x86_read_operand(ctx, rm, 2));
            }
            break;
        case 0x8d:
            rm = x86_decode_modrm(ctx);
            reg_write(ctx, reg_field(ctx, rm), n, offset(ctx, rm));
            break;
        case 0x8f:
            /* POP computes its effective address after advancing SP. */
            x = x86_pop(cpu, x86_stack_operand_size(ctx));
            rm = x86_decode_modrm(ctx);
            x86_write_operand(ctx, rm, x86_stack_operand_size(ctx), x);
            break;
        case 0x98:
            reg_write(ctx, R_AX, n, sext(x86_gpr(a, R_AX), n / 2));
            break;
        case 0x99:
            reg_write(ctx, R_DX, n, sext(x86_gpr(a, R_AX), n) < 0 ? UINT64_MAX : 0);
            break;
        case 0x9a:
            if (a->long_mode) {
                x86_undefined_instruction(cpu);
            }
            x = x86_fetch(ctx, n);
            y = x86_fetch(ctx, 2);
            x86_far_call(ctx, y, x, n);
            break;
        case 0x9b:
            if ((a->cr[0] & 10) == 10) {
                x86_fault(cpu, 7, 0);
            }
            if (a->fsw & 0x80) {
                x86_fault(cpu, 16, 0);
            }
            break;
        case 0x9c:
            if ((x86_flags(a) & X86_EFLAGS_VM) && (x86_flags(a) & 0x3000) != 0x3000) {
                x86_fault(cpu, 13, 0);
            }
            x86_push(cpu, x86_flags(a) & ~(X86_EFLAGS_VM | (1U << 16)), x86_stack_operand_size(ctx));
            break;
        case 0x9d: {
            if ((x86_flags(a) & X86_EFLAGS_VM) && (x86_flags(a) & 0x3000) != 0x3000) {
                x86_fault(cpu, 13, 0);
            }
            unsigned cpl = INTERP_USER_ONLY ? 3 : x86_cpl(a);
            uint64_t change = (CC_MASK | TF | IF | DF | 0x3000 | 0x4000 | (1U << 18) | (1U << 21)) &
                              mask(x86_stack_operand_size(ctx));
            if (cpl) {
                change &= ~0x3000U;
                if (cpl > ((x86_flags(a) >> 12) & 3)) {
                    change &= ~IF;
                }
            }
            x86_set_flags(a, (x86_flags(a) & ~change) | (x86_pop(cpu, x86_stack_operand_size(ctx)) & change) | 2);
            break;
        }
        case 0x9e:
            if (a->long_mode && !x86_has(a, X86_FEAT_LAHF_LM)) {
                x86_undefined_instruction(cpu);
            }
            x86_update_flags(a, 0xd5ULL, x86_gpr_read(a, R_AX, 1, 8));
            break;
        case 0x9f:
            if (a->long_mode && !x86_has(a, X86_FEAT_LAHF_LM)) {
                x86_undefined_instruction(cpu);
            }
            x86_gpr_write(a, R_AX, 1, 8, x86_flags(a));
            break;
        case 0xa0:
        case 0xa1:
        case 0xa2:
        case 0xa3:
            x = linear_address(a, ctx->segment < 0 ? S_DS : ctx->segment,
                               x86_fetch(ctx, ctx->addr_size));
            n = op & 1 ? n : 1;
            if (op & 2) {
                cpu_st(cpu, x, n, reg_read(ctx, R_AX, n));
            } else {
                reg_write(ctx, R_AX, n, cpu_ld(cpu, x, n));
            }
            break;
        case 0xa8:
        case 0xa9:
            n = op & 1 ? n : 1;
            x86_test_flags(a, n, x86_gpr(a, R_AX), imm(ctx, n));
            break;
        case 0xc0:
        case 0xc1:
        case 0xd0:
        case 0xd1:
        case 0xd2:
        case 0xd3:
            rm = x86_decode_modrm(ctx);
            n = op & 1 ? n : 1;
            x = op < 0xd0 ? x86_fetch(ctx, 1) : op & 2 ? x86_gpr(a, R_CX)
                                                       : 1;
            old_flags = x86_flags(a);
            z = x86_shift(a, rm.group, n, x86_read_operand(ctx, rm, n), x);
            x86_write_operand_with_flags(ctx, rm, n, z, old_flags);
            break;
        case 0xc2:
        case 0xc3:
        case 0xca:
        case 0xcb: {
            unsigned adj = (op & 1) ? 0 : x86_fetch(ctx, 2);
            if (op & 8) {
                x86_far_return(ctx, n, adj);
            } else {
                ctx->ip = x86_near_return(cpu, near_branch_size(ctx));
                x86_mpx_branch(a, ctx->rep);
                x86_advance_stack(a, adj);
            }
            break;
        }
        case 0xc6:
        case 0xc7:
            rm = x86_decode_modrm(ctx);
            n = op & 1 ? n : 1;
            x = imm(ctx, n);
            x86_write_operand(ctx, rm, n, x);
            break;
        case 0xc8: { /* ENTER: copy lexical ancestors to the new stack frame. */
            unsigned allocation = x86_fetch(ctx, 2), level = x86_fetch(ctx, 1) & 31;
            unsigned width = x86_stack_operand_size(ctx), as = stack_addr(a);
            uint64_t bp = reg_read(ctx, R_BP, as);
            x86_push(cpu, bp, width);
            uint64_t frame = reg_read(ctx, R_SP, as);
            for (unsigned i = 1; i < level; i++) {
                bp = (bp - width) & mask(as);
                x86_push(cpu, cpu_ld(cpu, linear_address(a, S_SS, bp), width), width);
            }
            if (level) {
                x86_push(cpu, frame, width);
            }
            reg_write(ctx, R_BP, width, frame);
            reg_write(ctx, R_SP, as, reg_read(ctx, R_SP, as) - allocation);
            break;
        }
        case 0xd7: { /* XLAT */
            uint64_t off = (x86_gpr(a, R_BX) + (uint8_t)x86_gpr(a, R_AX)) & mask(ctx->addr_size);
            reg_write(
                ctx, R_AX, 1,
                cpu_ld(cpu, linear_address(a, ctx->segment < 0 ? S_DS : ctx->segment, off), 1));
            break;
        }
        case 0xc9:
            x86_leave(cpu, x86_stack_operand_size(ctx));
            break;
        case 0xf1:
        case 0xcc:
        case 0xcd:
        case 0xce:
            if (op == 0xce) {
                if (a->long_mode) {
                    x86_undefined_instruction(cpu);
                }
                if (!(x86_flags(a) & OF)) {
                    break;
                }
            }
            x = op == 0xf1 ? 1 : op == 0xcc ? 3
                             : op == 0xce   ? 4
                                            : x86_fetch(ctx, 1);
            ctx->single_step = false;
            if ((x86_flags(a) & X86_EFLAGS_VM) && op == 0xcd && (x86_flags(a) & 0x3000) != 0x3000) {
                x86_fault(cpu, 13, 0);
            }
#ifdef CONFIG_USER_ONLY
            if (x == 0x80) {
                ctx->ip = linux_user_syscall(cpu, LINUX_SYSCALL_I386, ctx->ip);
                break;
            }
            if (op == 0xcd && x != 3 && x != 4) {
                x86_fault(cpu, 13, (x << 3) | 2);
            }
#endif
            if (op != 0xf1 && !INTERP_USER_ONLY && x86_cpl(a)) {
                unsigned width = (a->efer & (1 << 10)) ? 16 : 8;
                unsigned off = x * width;
                a->supervisor_access = X86_SUPERVISOR_IMPLICIT;
                unsigned dpl = (off + width - 1 <= a->idt_limit)
                                   ? (cpu_ld(cpu, a->idt_base + off + 5, 1) >> 5) & 3
                                   : 0;
                a->supervisor_access = X86_SUPERVISOR_DEFAULT;
                if (dpl < x86_cpl(a)) {
                    x86_fault(cpu, 13, (x << 3) | 2);
                }
            }
            if (op == 0xf1) {
                a->dr[6] &= ~X86_DR6_SINGLE_STEP;
            }
            ctx->ip = x86_software_interrupt(cpu, x, ctx->ip);
            break;
        case 0xcf:
            x86_iret(ctx);
            break;
        case 0xd8:
        case 0xd9:
        case 0xda:
        case 0xdb:
        case 0xdc:
        case 0xdd:
        case 0xde:
        case 0xdf:
            x86_execute_x87(ctx, op);
            break;
        case 0xe0:
        case 0xe1:
        case 0xe2:
        case 0xe3: {
            int64_t delta = sext(x86_fetch(ctx, 1), 1);
            x = reg_read(ctx, R_CX, ctx->addr_size);
            bool take = !x;
            if (op != 0xe3) {
                x = (x - 1) & mask(ctx->addr_size);
                reg_write(ctx, R_CX, ctx->addr_size, x);
                take = x && (op == 0xe2 || !!(x86_flags(a) & ZF) == (op & 1));
            }
            if (take) {
                ctx->ip += delta;
            }
            break;
        }
        case 0xe4:
        case 0xe5:
        case 0xe6:
        case 0xe7:
        case 0xec:
        case 0xed:
        case 0xee:
        case 0xef:
            x = (op & 8) ? x86_gpr(a, R_DX) & 65535 : x86_fetch(ctx, 1);
            n = op & 1 ? (n == 8 ? 4 : n) : 1;
            x86_check_port_access(cpu, x, n);
            if (op & 2) {
                x86_out(cpu, x, n, reg_read(ctx, R_AX, n));
            } else {
                reg_write(ctx, R_AX, n, x86_in(cpu, x, n));
            }
            break;
        case 0xe8:
        case 0xe9:
        case 0xeb: {
            unsigned ds = op == 0xeb ? 1 : (a->long_mode || n != 2) ? 4
                                                                    : 2;
            int64_t delta = sext(x86_fetch(ctx, ds), ds);
            if (op == 0xe8) {
                x86_near_call(cpu, ctx->ip, near_branch_size(ctx), delta != 0);
            }
            ctx->ip += delta;
            if (op != 0xeb) {
                x86_mpx_branch(a, ctx->rep);
            }
            break;
        }
        case 0xea:
            if (a->long_mode) {
                x86_undefined_instruction(cpu);
            }
            x = x86_fetch(ctx, n);
            x86_far_jump(ctx, x86_fetch(ctx, 2), x);
            break;
        case 0xf4:
            x86_require_cpl0(cpu);
            cpu->runtime.halted = true;
            break;
        case 0xf5:
            x86_update_flags(a, CF, ~x86_flags(a));
            break;
        case 0xf6:
        case 0xf7:
            rm = x86_decode_modrm(ctx);
            n = op & 1 ? n : 1;
            if (rm.group < 2) {
                x = imm(ctx, n);
                x86_test_flags(a, n, x86_read_operand(ctx, rm, n), x);
            } else {
                x = x86_read_operand(ctx, rm, n);
                if (rm.group == 2) {
                    x86_write_operand(ctx, rm, n, ~x);
                } else if (rm.group == 3) {
                    old_flags = x86_flags(a);
                    z = x86_alu(a, SUB, n, 0, x);
                    x86_write_operand_with_flags(ctx, rm, n, z, old_flags);
                } else {
                    x86_muldiv(ctx, rm.group, x, n);
                }
            }
            break;
        case 0xf8:
            x86_update_flags(a, CF, 0);
            break;
        case 0xf9:
            x86_update_flags(a, CF, CF);
            break;
        case 0xfa:
        case 0xfb:
            if (INTERP_USER_ONLY || x86_cpl(a) > ((x86_flags(a) >> 12) & 3)) {
                x86_fault(cpu, 13, 0);
            }
            if (op == 0xfa) {
                x86_update_flags(a, IF, 0);
            } else if (!(x86_flags(a) & IF)) {
                a->irq_unmask_at = exec_icount_after(cpu->runtime.icount, 2);
                x86_update_flags(a, IF, IF);
            }
            break;
        case 0xfc:
            x86_update_flags(a, DF, 0);
            break;
        case 0xfd:
            x86_update_flags(a, DF, DF);
            break;
        case 0xfe:
        case 0xff:
            rm = x86_decode_modrm(ctx);
            if (rm.group <= 1) {
                incdec(ctx, rm, op & 1 ? n : 1, rm.group == 1);
            } else if (op == 0xff && (rm.group == 2 || rm.group == 4 || rm.group == 6)) {
                if (rm.group == 6) {
                    unsigned width = x86_stack_operand_size(ctx);
                    x86_push(cpu, x86_read_operand(ctx, rm, width), width);
                } else {
                    unsigned width = near_branch_size(ctx);
                    x = x86_read_operand(ctx, rm, width);
                    ctx->ip = x86_near_indirect(cpu, x, ctx->ip, width, rm.group == 2,
                                                ctx->rep, ctx->segment == S_DS);
                }
            } else if (op == 0xff && rm.mem && (rm.group == 3 || rm.group == 5)) {
                x = x86_read_operand(ctx, rm, n);
                y = cpu_ld(cpu, x86_operand_address(ctx, rm) + n, 2);
                if (rm.group == 3) {
                    x86_far_call(ctx, y, x, n);
                } else {
                    x86_far_jump(ctx, y, x);
                }
            } else {
                cpu_fault(cpu, "unsupported x86 opcode %02x/%u", op, rm.group);
            }
            break;
        default:
            x86_undefined_instruction(cpu);
        }
    }
#ifdef X86_HAVE_APX
complete:
#endif
    ctx->ip = x86_next_ip(ctx->ip, a->long_mode);
    if (unlikely(ctx->single_step)) {
        /* #DB is a post-instruction trap with the successor as its saved IP. */
        interp_commit_pc(cpu, ctx->ip);
        a->dr[6] |= X86_DR6_SINGLE_STEP;
        x86_fault(cpu, 1, 0);
    }
    decode_stats_slow(&cpu->runtime.decode_stats, false);
    return ctx->ip;
}

static uint64_t __attribute__((noinline))
x86_decode_miss(CPUState* cpu, X86DecodeSlot* slot, const uint8_t* code, unsigned available,
                uint64_t bytes, unsigned mode) {
    X86DecodedInsn insn;
    if (!x86_decode_cached_insn(cpu, code, available, mode, &insn) ||
        !x86_replay_allowed(cpu_env(cpu), &insn)) {
        return x86_interpret(cpu, code, available);
    }
    /* A store can overwrite its own encoding. Capture the tail before execution. */
    unsigned first = MIN(insn.length, sizeof(bytes));
    uint64_t tail = insn.length > first ? ldq_le_p(code + insn.length - sizeof(bytes)) : 0;
    uint64_t next_pc = x86_replay_cached_insn(cpu, &insn, code);
    slot->tail = tail;
    slot->code_mask = mask(first);
    slot->code = bytes & slot->code_mask;
    slot->insn = insn;
    decode_stats_slow(&cpu->runtime.decode_stats, true);
    return next_pc;
}

uint64_t interp_step(CPUState* cpu) {
    const CPUArchState* a = cpu_env(cpu);
    uint64_t pc = cpu_env(cpu)->pc;
    bool long_mode = a->long_mode;
    uint64_t code_addr = x86_code_address(a, pc);
    unsigned left = exec_page_remaining(code_addr);
    unsigned length = MIN(left, X86_MAX_INSN_BYTES);
    if (!long_mode && pc > UINT32_MAX - (X86_MAX_INSN_BYTES - 1)) {
        length = MIN(length, UINT32_MAX - (uint32_t)pc + 1U);
    }
    const uint8_t* code = interp_fetch_page(cpu, code_addr);
    if (code && !(x86_flags(a) & TF)) {
        unsigned mode = long_mode ? 64 : (a->seg[S_CS].attr & 0x4000) ? 32
                                                                      : 16;
        uint64_t bytes;
        if (likely(length >= sizeof(bytes))) {
            bytes = ldq_le_p(code);
        } else {
            bytes = 0;
            memcpy(&bytes, code, length);
            bytes = le64_to_cpu(bytes);
        }
        unsigned index = decoded_insn_index(code_addr);
        X86DecodeSlot* slot = &X86_CPU(cpu)->decode_cache[index];
        if (slot->insn.mode == mode && (bytes & slot->code_mask) == slot->code &&
            slot->insn.length <= length &&
            (slot->insn.length <= sizeof(bytes) ||
             ldq_le_p(code + slot->insn.length - sizeof(bytes)) == slot->tail)) {
            if (x86_replay_allowed(a, &slot->insn)) {
                uint64_t next_pc = x86_replay_cached_insn(cpu, &slot->insn, code);
                decode_stats_hit(&cpu->runtime.decode_stats);
                return next_pc;
            }
        } else {
            return x86_decode_miss(cpu, slot, code, length, bytes, mode);
        }
    }
    return x86_interpret(cpu, code, length);
}
