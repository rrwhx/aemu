#ifndef AEMU_I386_INTERP_INSNS_H
#define AEMU_I386_INTERP_INSNS_H

#include "exec/interp-memory.h"
#include "qemu/bswap.h"

#include "operands.h"

enum { X86_REX_B4 = 0x100,
       X86_REX_X4 = 0x200,
       X86_REX_R4 = 0x400 };
enum { X86_DR6_SINGLE_STEP = 1U << 14 };

typedef struct DisasContext {
    CPUState* cpu;
    uint64_t ip;
    const uint8_t* code;
    unsigned code_len;
    unsigned rex, op_size, addr_size, rep;
    int segment;
    bool override_op, lock, single_step;
#ifdef X86_HAVE_APX
    bool rex2;
#endif
} DisasContext;

typedef struct {
    bool mem, rip_relative;
    unsigned reg, group;
    uint8_t encoding;
    int segment;
    uint64_t offset;
} Operand;

enum {
    X86_PREFIX_NONE,
    X86_PREFIX_66,
    X86_PREFIX_F3,
    X86_PREFIX_F2,
};

typedef struct X86Vex {
    unsigned map, opcode, prefix, vvvv;
    bool vector256, wide;
} X86Vex;

typedef struct X86Evex {
    unsigned p0, p1, p2, opcode;
} X86Evex;

enum { ADD,
       OR,
       ADC,
       SBB,
       AND,
       SUB,
       XOR,
       CMP };

enum {
    X86_RMW_INC = CMP + 1,
    X86_RMW_DEC,
    X86_RMW_NOT,
    X86_RMW_NEG,
    X86_RMW_BTS,
    X86_RMW_BTR,
    X86_RMW_BTC,
    X86_RMW_XCHG,
    X86_RMW_CMPXCHG,
    X86_RMW_CMPCCXADD,
};

typedef struct X86Rmw {
    unsigned op;
    unsigned condition;
    uint64_t source, compare;
    bool remote_atomic;
} X86Rmw;

static inline uint64_t linear_address(const CPUArchState* a, int seg, uint64_t offset) {
    uint64_t base = a->long_mode ? 0 : a->seg[seg].base;
    if (seg == S_FS) {
        base = a->fs_base;
    } else if (seg == S_GS) {
        base = a->gs_base;
    }
    return a->long_mode ? base + offset : (uint32_t)(base + offset);
}

static inline bool x86_high_byte_reg(unsigned reg, unsigned n, unsigned rex) {
    return n == 1 && reg >= 4 && reg < 8 && !rex;
}

static inline uint64_t reg_read(DisasContext* d, unsigned reg, unsigned n) {
    bool high = x86_high_byte_reg(reg, n, d->rex);
    return x86_gpr_read(cpu_env(d->cpu), high ? reg - 4 : reg, n, high ? 8 : 0);
}

static inline void reg_write(DisasContext* d, unsigned reg, unsigned n, uint64_t value) {
    bool high = x86_high_byte_reg(reg, n, d->rex);
    x86_gpr_write(cpu_env(d->cpu), high ? reg - 4 : reg, n, high ? 8 : 0, value);
}

static inline unsigned x86_rex_reg(unsigned rex) {
    return ((rex & 4) << 1) | ((rex & X86_REX_R4) >> 6);
}

static inline unsigned reg_field(const DisasContext* d, Operand rm) {
    return rm.group | x86_rex_reg(d->rex);
}

static inline unsigned x86_rex_base(unsigned rex) {
    return ((rex & 1) << 3) | ((rex & X86_REX_B4) >> 4);
}

static inline unsigned x86_rex_index(unsigned rex) {
    return ((rex & 2) << 2) | ((rex & X86_REX_X4) >> 5);
}

static inline unsigned x86_evex_rex(unsigned p0, unsigned modrm) {
    unsigned rex = 0x40 | ((~p0 >> 5) & 7) | ((p0 & 0x10) ? 0 : X86_REX_R4);
    if (modrm >= 0xc0 && !(p0 & 0x40)) {
        rex |= X86_REX_B4;
    }
    return rex;
}

#pragma GCC visibility push(hidden)

uint64_t x86_fetch_slow(DisasContext* ctx, unsigned size, uint64_t used);

static inline QEMU_ALWAYS_INLINE uint64_t x86_fetch(DisasContext* ctx, unsigned size) {
    uint64_t used = ctx->ip - cpu_env(ctx->cpu)->pc;
    if (used < ctx->code_len && size <= ctx->code_len - used) {
        uint64_t value = ldn_le_p(ctx->code + used, size);
        interp_plugin_fetch(used, value, size);
        ctx->ip += size;
        if (!cpu_env(ctx->cpu)->long_mode) {
            ctx->ip = (uint32_t)ctx->ip;
        }
        return value;
    }
    return x86_fetch_slow(ctx, size, used);
}

Operand x86_decode_modrm(DisasContext* d);
Operand x86_decode_mpx_operand(DisasContext* ctx, unsigned byte, bool mib,
                               uint64_t* base, uint64_t* pointer);
Operand x86_decode_modrm_byte(DisasContext* d, unsigned byte);
Operand x86_decode_modrm_scaled(DisasContext* d, unsigned byte, unsigned disp8_scale);
Operand x86_decode_vsib(DisasContext* d, unsigned* index, unsigned* scale, unsigned disp8_scale);
#ifdef TARGET_X86_64
Operand x86_decode_tile_sib(DisasContext* d, unsigned modrm, uint64_t* stride);
bool x86_execute_amx(DisasContext* ctx, const X86Vex* vex, bool evex_memory);
bool x86_execute_amx_row(DisasContext* ctx, const X86Evex* evex);
bool x86_execute_ace_outer_product(DisasContext* ctx, const X86Evex* evex);
void x86_ace_check(CPUState* cpu, bool vector);
bool x86_amx_load_config(CPUArchState* a, const uint8_t config[X86_AMX_CFG_BYTES], bool check_xcr0);
void x86_amx_reset(CPUArchState* a);
void x86_check_xfd(CPUState* cpu, uint64_t components);
#endif
uint64_t x86_operand_address(DisasContext* d, Operand rm);
#ifdef TARGET_X86_64
uint64_t x86_canonical_operand_address(DisasContext* ctx, Operand rm, unsigned size);
#endif
uint64_t x86_vsib_address(DisasContext* d, Operand rm, uint64_t index, unsigned scale);
uint64_t x86_read_operand(DisasContext* d, Operand rm, unsigned n);
void x86_write_operand(DisasContext* d, Operand rm, unsigned n, uint64_t value);
void x86_write_operand_with_flags(DisasContext* d, Operand rm, unsigned n,
                                  uint64_t value, uint64_t old_flags);
uint64_t x86_memory_rmw(DisasContext* ctx, Operand rm, unsigned size, X86Rmw update);
void x86_execute_locked_primary(DisasContext* ctx, unsigned op);
uint64_t x86_szp_flags(uint64_t v, unsigned n);
uint64_t x86_alu(CPUArchState* a, unsigned op, unsigned n, uint64_t x, uint64_t y);
uint64_t x86_incdec(CPUArchState* a, unsigned size, uint64_t value, bool dec);
void x86_bit_scan(CPUArchState* a, unsigned dst, unsigned size, uint64_t value, bool reverse, bool f3);
uint64_t x86_double_shift(CPUArchState* a, unsigned n, uint64_t x, uint64_t y,
                          unsigned count, bool right);
bool x86_condition(const CPUArchState* a, unsigned cc);
unsigned x86_stack_operand_size(DisasContext* d);
uint64_t x86_stack_address(const CPUArchState* a, int64_t displacement);
void x86_advance_stack(CPUArchState* a, int64_t displacement);
void x86_push(CPUState* cpu, uint64_t v, unsigned n);
uint64_t x86_pop(CPUState* cpu, unsigned n);
uint64_t x86_imul(CPUArchState* a, uint64_t x, uint64_t y, unsigned n);

X86Segment x86_query_segment(CPUState* cpu, uint16_t sel);
void x86_require_cpl0(CPUState* cpu);
_Noreturn void x86_undefined_instruction(CPUState* cpu);
void x86_check_port_access(CPUState* cpu, unsigned port, unsigned size);
void x86_set_segment(CPUState* cpu, unsigned nr, uint16_t selector);
void x86_load_data_segment(DisasContext* d, unsigned nr, uint16_t sel);
void x86_load_far_pointer(DisasContext* d, Operand rm, unsigned segment);
void x86_far_jump(DisasContext* d, uint16_t selector, uint64_t ip);
void x86_far_call(DisasContext* d, uint16_t selector, uint64_t ip, unsigned width);
void x86_far_return(DisasContext* d, unsigned width, unsigned adjustment);
void x86_iret(DisasContext* d);
void x86_read_tsc(CPUState* cpu);
void x86_execute_sysenter(DisasContext* ctx, bool exiting);
uint32_t x86_tsc_aux(const CPUArchState* a);
void x86_decimal_adjust(DisasContext* ctx, unsigned opcode);
uint64_t x86_read_msr(CPUState* cpu, uint32_t index, bool require_supported);
void x86_write_msr(CPUState* cpu, uint32_t index, uint64_t value);
void x86_execute_mpx(DisasContext* ctx, unsigned opcode);
enum {
    X86_CET_SHSTK = 1U << 0,
    X86_CET_WRSS = 1U << 1,
    X86_CET_ENDBR = 1U << 2,
    X86_CET_LEGACY_BITMAP = 1U << 3,
    X86_CET_NO_TRACK = 1U << 4,
    X86_CET_SUPPRESS_DISABLE = 1U << 5,
    X86_CET_SUPPRESS = 1U << 10,
    X86_CET_WAIT = 1U << 11,
};

static inline unsigned x86_cet_class(const CPUArchState* a) {
    return x86_cpl(a) == 3;
}

static inline bool x86_cet_enabled(const CPUArchState* a) {
    return (a->cr[4] & X86_CR4_CET) && (a->cr[0] & 1) && !(x86_flags(a) & (1U << 17));
}

static inline bool x86_ibt_waiting(const CPUArchState* a) {
    unsigned required = X86_CET_ENDBR | X86_CET_WAIT;
    return x86_cet_enabled(a) && (a->cet_control[x86_cet_class(a)] & required) == required;
}

static inline bool x86_shadow_enabled_for(const CPUArchState* a, unsigned cpl) {
    return x86_cet_enabled(a) && (a->cet_control[cpl == 3] & X86_CET_SHSTK);
}

static inline bool x86_shadow_enabled(const CPUArchState* a) {
    return x86_shadow_enabled_for(a, x86_cpl(a));
}

bool x86_cet_control_valid(const CPUArchState* a, uint64_t value);
void x86_ibt_precheck(DisasContext* ctx, unsigned opcode);
void x86_ibt_endbranch(CPUArchState* a);
void x86_ibt_track(CPUArchState* a, bool near, bool has_no_track_prefix);
uint64_t x86_shadow_load(CPUState* cpu, uint64_t addr, unsigned size, unsigned cpl);
void x86_shadow_store(CPUState* cpu, uint64_t addr, unsigned size, unsigned cpl, uint64_t value);
void x86_shadow_push_return(CPUState* cpu, uint64_t ip);
void x86_shadow_pop_return(CPUState* cpu, uint64_t ip, unsigned error);
void x86_shadow_enter(CPUState* cpu, unsigned cpl, bool long64, unsigned ist, uint64_t return_ip);
void x86_shadow_leave(CPUState* cpu, X86Segment cs, uint64_t ip, bool iret);
void x86_shadow_switch_syscall(CPUArchState* a);
bool x86_shadow_stack_insn(DisasContext* ctx, unsigned opcode, Operand rm);
bool x86_shadow_explicit_write(DisasContext* ctx, unsigned opcode);
#ifndef CONFIG_USER_ONLY
void* x86_shadow_ptr(CPUState* cpu, uint64_t addr, unsigned size, bool user, bool write);
#endif
uint64_t x86_mpx_config(const CPUArchState* a);
void x86_mpx_branch_update(CPUArchState* a);

static inline void x86_mpx_branch(CPUArchState* a, unsigned prefix) {
    if ((a->xcr0 & X86_XSTATE_BNDREGS) && prefix != 0xf2) {
        x86_mpx_branch_update(a);
    }
}
#ifdef TARGET_X86_64
void x86_execute_user_msr(DisasContext* ctx, unsigned prefix, bool immediate);
void x86_execute_uintr(DisasContext* ctx, unsigned encoding);
void x86_send_uipi(DisasContext* ctx, Operand rm);
void x86_uintr_xstate(CPUState* cpu, uint64_t addr, bool restore, bool present);
uint64_t* x86_uintr_msr(X86UserInterrupts* u, unsigned index);
bool x86_uintr_msr_valid(const CPUArchState* a, unsigned index, uint64_t value);
#ifndef CONFIG_USER_ONLY
int x86_acknowledge_local_ipi(CPUState* cpu);
bool x86_uintr_notification(CPUState* cpu, unsigned vector);
bool x86_deliver_user_interrupt(CPUState* cpu);
#endif
#endif
void x86_system_group(DisasContext* d, unsigned opcode);
void x86_write_pkru(CPUState* cpu, uint32_t value);

void x86_execute_0f(DisasContext* ctx, unsigned op);
#ifdef X86_HAVE_APX
bool x86_execute_apx(DisasContext* ctx, const X86Evex* evex);
uint64_t x86_shift(CPUArchState* a, unsigned op, unsigned n, uint64_t v, unsigned count);
void x86_muldiv(DisasContext* d, unsigned op, uint64_t v, unsigned n);
#endif
#ifdef TARGET_X86_64
bool x86_execute_cmpccxadd(DisasContext* ctx, const X86Vex* vex);
#endif
static inline bool x86_vex_prefix_allowed(const DisasContext* ctx) {
    return !ctx->rex && !ctx->override_op && !ctx->rep && !ctx->lock;
}

static inline void x86_check_vex_mode(CPUState* cpu) {
    if (!(cpu_env(cpu)->cr[0] & 1) || (x86_flags(cpu_env(cpu)) & X86_EFLAGS_VM)) {
        x86_undefined_instruction(cpu);
    }
}

X86Vex x86_decode_vex(DisasContext* ctx, unsigned lead, unsigned second, unsigned control,
                      unsigned opcode);
void x86_execute_vex(DisasContext* ctx, unsigned lead);
void x86_execute_evex(DisasContext* ctx, unsigned p0);
bool x86_execute_opmask(DisasContext* ctx, const X86Vex* vex);
bool x86_execute_bmi(DisasContext* ctx, const X86Vex* vex);
bool x86_execute_vex_simd(DisasContext* ctx, const X86Vex* vex);
bool x86_execute_scalar_0f38(DisasContext* ctx, unsigned opcode);
void x86_execute_rao_int(DisasContext* ctx, unsigned prefix, unsigned width);
void x86_cmpxchg16b(DisasContext* ctx, Operand operand);
void x86_execute_x87(DisasContext* ctx, unsigned op);
static inline unsigned x86_sse_prefix(const DisasContext* d) {
    return d->rep == 0xf3 ? X86_PREFIX_F3 : d->rep == 0xf2 ? X86_PREFIX_F2
                                                           : d->override_op;
}

bool x86_prepare_simd(X86DecodedInsn* insn, unsigned op, unsigned pp, const X86Vex* vex);
uint64_t x86_replay_address(const CPUState* cpu, const X86DecodedInsn* insn, uint64_t next);
void x86_execute_sse(DisasContext* ctx, unsigned op);
bool x86_is_sse_opcode(unsigned op);

#pragma GCC visibility pop

#endif
