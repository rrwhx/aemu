#ifndef AEMU_INSN_OPS_H
#define AEMU_INSN_OPS_H

#include "qemu/bitops.h"
#include "qemu/host-utils.h"

/* Nonempty operand widths are specified in bits (1..64). */
static inline int64_t insn_sext(uint64_t value, unsigned bits) {
    unsigned shift = 64 - bits;
    return (int64_t)(value << shift) >> shift;
}

/* Rotate in the operand width. The bitops helpers mask the count, so
 * callers can express a left rotation by negating an unsigned count. */
static inline uint64_t insn_ror(uint64_t value, unsigned count, unsigned bits) {
    switch (bits) {
    case 8:
        return ror8(value, count);
    case 16:
        return ror16(value, count);
    case 32:
        return ror32(value, count);
    case 64:
        return ror64(value, count);
    default:
        __builtin_unreachable();
    }
}

/* Operate on unsigned bit patterns so guest wraparound is well defined. */
static inline uint64_t sext32(uint32_t value) {
    return (int32_t)value;
}

static inline uint64_t insn_brev8(uint64_t value) {
    return __builtin_bswap64(revbit64(value));
}

/* Both RV64 and LA64 mask the count and sign-extend a word shift result. */
static inline uint64_t insn_sllw(uint32_t value, unsigned count) {
    return sext32(value << (count & 31));
}

static inline uint64_t insn_srlw(uint32_t value, unsigned count) {
    return sext32(value >> (count & 31));
}

static inline uint64_t insn_sraw(int32_t value, unsigned count) {
    return value >> (count & 31);
}

static inline uint64_t insn_mulh(int64_t lhs, int64_t rhs) {
    uint64_t low, high;
    muls64(&low, &high, lhs, rhs);
    return high;
}

static inline uint64_t insn_mulhu(uint64_t lhs, uint64_t rhs) {
    uint64_t low, high;
    mulu64(&low, &high, lhs, rhs);
    return high;
}

#endif
