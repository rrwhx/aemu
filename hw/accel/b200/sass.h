#ifndef AEMU_SM100_SASS_H
#define AEMU_SM100_SASS_H

#include "internal.h"
#include "opcodes.inc"

/* Register access and predicates shared by all instruction classes. */
static inline uint32_t pred(const Warp* w, unsigned p) {
    return w->pred[p & 7] ^ -(uint32_t)((p >> 3) & 1);
}

static inline bool upred(const Warp* w, unsigned p) {
    return ((w->upred >> (p & 7)) ^ (p >> 3)) & 1;
}

static inline void set_pred(Warp* w, unsigned p, uint32_t mask, uint32_t bits) {
    if (p < SASS_PT) {
        w->pred[p] = (w->pred[p] & ~mask) | (bits & mask);
    }
}

static inline void set_upred(Warp* w, unsigned p, bool v) {
    if (p < SASS_PT) {
        w->upred = (w->upred & ~(1u << p)) | ((uint32_t)v << p);
    }
}

static inline void put_u(Warp* w, unsigned dst, uint32_t v) {
    if (dst != 255) {
        w->u[dst] = v;
    }
}

static inline uint64_t pair(const Warp* w, uint8_t r, unsigned lane) {
    return r == 255 ? 0 : reg(w, r, lane) | (uint64_t)reg(w, r + 1, lane) << 32;
}

static inline void broadcast(Warp* w, uint8_t r, uint32_t mask, uint32_t value) {
    if (r == 255) {
        return;
    }
    if (mask == UINT32_MAX) {
        for (unsigned i = 0; i < LANES; i++) {
            w->r[r][i] = value;
        }
    } else {
        FOR_LANES(i, mask) {
            w->r[r][i] = value;
        }
    }
}

static inline uint32_t lop3(uint32_t a, uint32_t b, uint32_t c, uint8_t lut) {
    /* Frequent truth tables avoid evaluating all eight minterms. */
    switch (lut) {
    case 0x18:
        return (a ^ b) & (a ^ c);
    case 0x3c:
        return a ^ b;
    case 0x60:
        return a & (b ^ c);
    case 0x96:
        return a ^ b ^ c;
    case 0xc0:
        return a & b;
    case 0xfc:
        return a | b;
    case 0xf8:
        return a | (b & c);
    case 0x33:
        return ~b;
    }
    uint32_t v = 0;
    for (unsigned i = 0; i < 8; i++) {
        if (lut & (1u << i)) {
            v |= (i & 4 ? a : ~a) & (i & 2 ? b : ~b) & (i & 1 ? c : ~c);
        }
    }
    return v;
}

static inline uint32_t minmax(uint32_t a, uint32_t b, bool sign, bool maximum) {
    bool lt = sign ? (int32_t)a < (int32_t)b : a < b;
    return lt == maximum ? b : a;
}

WarpOp* b200_warp_op(SassOp op);
bool b200_uniform_op(B200* s, Warp* w, uint32_t mask, SassOp op);
bool b200_fp64_op(B200* s, Warp* w, uint32_t mask, const SassInsn* insn);
bool b200_convert(B200* s, Warp* w, uint32_t mask, const SassInsn* insn);
bool b200_scalar(B200* s, Warp* w, uint32_t mask, const SassInsn* insn);

bool b200_constant(B200* s, Warp* w, uint32_t mask, bool u);
uint8_t* b200_local_ptr(B200* s, unsigned lane, uint32_t addr, unsigned bytes);
bool b200_in_shared_window(const B200* s, uint64_t addr);
bool b200_memory(B200* s, Warp* w, uint32_t mask, SassOp op);
bool b200_copy_shared(B200* s, Warp* w, uint32_t mask);
bool b200_matrix_transfer(B200* s, Warp* w, const SassInsn* insn);
bool b200_atomic_op(B200* s, Warp* w, uint32_t mask, const SassInsn* insn);

#endif
