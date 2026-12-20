#ifndef AEMU_I386_INTERP_OPERANDS_H
#define AEMU_I386_INTERP_OPERANDS_H

#include "exec/gpr.h"
#include "cpu.h"
#include "exec/insn-ops.h"

enum {
    CF = 1,
    PF = 4,
    AF = 16,
    ZF = 64,
    SF = 128,
    TF = 256,
    IF = 512,
    DF = 1024,
    OF = 2048,
    CC_MASK = CF | PF | AF | ZF | SF | OF
};

/* x86 operand sizes are in bytes. */
static inline uint64_t mask(unsigned n) {
    return MAKE_64BIT_MASK(0, 8 * n);
}

static inline int64_t sext(uint64_t value, unsigned n) {
    return insn_sext(value, 8 * n);
}

/* A shift of eight selects AH, CH, DH or BH. Byte and word writes
 * preserve the other bits, while a dword write clears the upper half. */
static inline uint64_t x86_gpr_read(const CPUArchState* a, unsigned reg, unsigned n, unsigned shift) {
    return (interp_gpr_read(a->gpr, reg) >> shift) & mask(n);
}

static inline void x86_gpr_write(CPUArchState* a, unsigned reg, unsigned n, unsigned shift, uint64_t value) {
    uint64_t bits = mask(n);
    value &= bits;
    if (n < 4) {
        value = (a->gpr[reg] & ~(bits << shift)) | (value << shift);
    }
    interp_gpr_write(a->gpr, reg, value);
}

static inline uint64_t x86_gpr(const CPUArchState* a, unsigned reg) {
    return x86_gpr_read(a, reg, 8, 0);
}

static inline void x86_set_gpr(CPUArchState* a, unsigned reg, uint64_t value) {
    x86_gpr_write(a, reg, 8, 0, value);
}

/* Implicit EDX:EAX pair used by MSRs, TSC and extended state instructions. */
static inline uint64_t x86_edx_eax(const CPUArchState* a) {
    return (x86_gpr_read(a, R_DX, 4, 0) << 32) | x86_gpr_read(a, R_AX, 4, 0);
}

static inline void x86_set_edx_eax(CPUArchState* a, uint64_t value) {
    x86_gpr_write(a, R_AX, 4, 0, value);
    x86_gpr_write(a, R_DX, 4, 0, value >> 32);
}

static inline uint64_t x86_flags(const CPUArchState* a) {
    return a->flags;
}

static inline void x86_set_flags(CPUArchState* a, uint64_t value) {
    a->flags = value;
}

static inline void x86_update_flags(CPUArchState* a, uint64_t changed, uint64_t value) {
    x86_set_flags(a, (x86_flags(a) & ~changed) | (value & changed));
}

static inline void x86_set_cc(CPUArchState* a, uint64_t value) {
    /* ALU helpers already produce only arithmetic flags. */
    x86_set_flags(a, (x86_flags(a) & ~CC_MASK) | value);
}

static inline uint64_t x86_kreg(const CPUArchState* a, unsigned reg) {
    return a->opmask[reg];
}

static inline void x86_set_kreg(CPUArchState* a, unsigned reg, uint64_t value) {
    a->opmask[reg] = value;
}

/* The accessors expose storage without copying a whole ZMM register.
 * Legacy SSE, VEX and EVEX have different upper-lane write policies. */
static inline const X86Vector* x86_vec(const CPUArchState* a, unsigned reg) {
    return &a->vec[reg];
}

static inline X86Vector* x86_vec_dest(CPUArchState* a, unsigned reg) {
    return &a->vec[reg];
}

#ifdef TARGET_X86_64
typedef uint8_t X86TileRow[X86_AMX_ROW_BYTES];

static inline const X86TileRow* x86_tile(const CPUArchState* a, unsigned reg) {
    return a->tile[reg];
}

static inline X86TileRow* x86_tile_dest(CPUArchState* a, unsigned reg) {
    return a->tile[reg];
}
#endif

#endif
