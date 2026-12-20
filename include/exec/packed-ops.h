#ifndef AEMU_PACKED_OPS_H
#define AEMU_PACKED_OPS_H

#include "qemu/compiler.h"
#include <stdint.h>
#include <string.h>

typedef enum PackedOp {
    PACKED_ADD,
    PACKED_SUB,
    PACKED_EQ,
    PACKED_TEST,
    PACKED_NEGATIVE
} PackedOp;

static inline uint64_t packed_lane(PackedOp op, uint64_t x, uint64_t y, unsigned bits) {
    switch (op) {
    case PACKED_ADD:
        return x + y;
    case PACKED_SUB:
        return x - y;
    case PACKED_EQ:
        return -(uint64_t)(x == y);
    case PACKED_TEST:
        return -(uint64_t)((x & y) != 0);
    case PACKED_NEGATIVE:
        return -(x >> (bits - 1));
    }
    __builtin_unreachable();
}

/* Each operation is lane-local, so native lane ordering works on both
 * endian hosts. Snapshot the inputs before writing an aliased destination.
 * The fixed trip counts and widths let the compiler vectorize each loop. */
static inline QEMU_ALWAYS_INLINE void packed_128(void* dst, const void* left, const void* right,
                                                 unsigned bits, PackedOp op) {
#define PACKED_CASE(width)                                    \
    case width: {                                             \
        uint##width##_t x[128 / width], y[128 / width] = {0}; \
        memcpy(x, left, sizeof(x));                           \
        if (right) {                                          \
            memcpy(y, right, sizeof(y));                      \
        }                                                     \
        for (unsigned i = 0; i < 128 / width; i++) {          \
            x[i] = packed_lane(op, x[i], y[i], width);        \
        }                                                     \
        memcpy(dst, x, sizeof(x));                            \
        break;                                                \
    }
    switch (bits) {
        PACKED_CASE(8)
        PACKED_CASE(16)
        PACKED_CASE(32)
        PACKED_CASE(64)
    default:
        __builtin_unreachable();
    }
#undef PACKED_CASE
}

#endif
