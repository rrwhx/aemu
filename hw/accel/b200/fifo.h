#ifndef AEMU_B200_FIFO_H
#define AEMU_B200_FIFO_H

#include <stdbool.h>
#include <stdint.h>

/* C76F host NOP can precede binding. Each supported engine class
 * also accepts an arbitrary 32-bit parameter at NO_OPERATION. */
static inline bool push_nop(uint16_t cls, unsigned method) {
    return method == 8 || (cls && method == 0x100);
}

/* C76F and C96F use the same short GPFIFO and method packet format. */
typedef struct GpuPush {
    uint64_t addr;
    unsigned words, method, remaining, mode, subchannel;
    bool skip, saved_skip;
} GpuPush;

enum PushResult {
    PUSH_INVALID,
    PUSH_HEADER,
    PUSH_METHOD,
};

static inline bool push_begin(GpuPush* p, uint64_t entry) {
    *p = (GpuPush){
        .skip = p->skip,
        .saved_skip = p->saved_skip,
        .addr = entry & UINT64_C(0xfffffffffc),
        .words = (entry >> 42) & 0x1fffff,
    };
    return p->words && !(entry & 3) && !((entry >> 40) & 3);
}

/* Consume exactly one word, including immediate and increment-once packets. */
static inline enum PushResult push_word(GpuPush* p, uint32_t word,
                                        unsigned* method, uint32_t* value) {
    *method = p->method;
    *value = word;
    p->addr += 4;
    --p->words;
    if (p->remaining) {
        --p->remaining;
        if (p->mode != 3) {
            p->method += 4;
            if (p->mode == 5) {
                p->mode = 3;
            }
        }
        return p->skip ? PUSH_HEADER : PUSH_METHOD;
    }
    if (!word) {
        return PUSH_HEADER;
    }
    p->mode = word >> 29;
    p->subchannel = (word >> 13) & 7;
    p->method = (word & 0xfff) << 2;
    p->remaining = (word >> 16) & 0x1fff;
    if (p->mode == 7 && word == 0xe0000000) { /* END_PB_SEGMENT */
        p->words = 0;
        return PUSH_HEADER;
    }
    if (p->mode == 0 || p->mode == 2) {
        /* Legacy GPFIFO packets encode a byte address and 11-bit count.
         * Subdevice mask methods target bit zero on this endpoint. */
        unsigned op = (word >> 16) & 3;
        if (!p->mode && op && !(word & 0xfffc000f)) {
            bool skip = !(word & 16);
            if (op == 2) {
                p->saved_skip = skip;
            } else {
                p->skip = op == 3 ? p->saved_skip : skip;
            }
            p->remaining = 0;
            return PUSH_HEADER;
        }
        if (op || (word & 3)) {
            return PUSH_INVALID;
        }
        p->method = word & 0x1ffc;
        p->remaining = (word >> 18) & 0x7ff;
        p->mode = p->mode ? 3 : 1;
    }
    if (p->mode == 4) {
        *method = p->method;
        *value = p->remaining;
        p->remaining = 0;
        return p->skip ? PUSH_HEADER : PUSH_METHOD;
    }
    if ((p->mode != 1 && p->mode != 3 && p->mode != 5) ||
        !p->remaining || p->remaining > p->words) {
        return PUSH_INVALID;
    }
    return PUSH_HEADER;
}

#endif
