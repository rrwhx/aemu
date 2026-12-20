#ifndef AEMU_EXEC_DECODE_CACHE_H
#define AEMU_EXEC_DECODE_CACHE_H

#include "exec/decode-stats.h"
#include "qemu/compiler.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { DECODE_CACHE_SLOTS = 1 << 18 };

static inline unsigned decoded_insn_index(uint64_t pc) {
    /* Only architecturally aligned PCs can reach the decoder. */
    return (pc / TARGET_INSN_ALIGNMENT) & (DECODE_CACHE_SLOTS - 1);
}

#ifdef DECODE_CACHE_OPERAND_BYTES
typedef bool (*DecodedInsnReplay)(void* ctx, const void* data);

typedef struct DecodedInsn {
    DecodedInsnReplay replay;
    uint32_t word;
    unsigned char operands[DECODE_CACHE_OPERAND_BYTES];
} DecodedInsn;

/* Index by the fetch PC, then validate against the freshly fetched word.
 * A slot holds only decoded operands and a function to replay them. */
static inline DecodedInsn* decoded_insn_slot(DecodedInsn* cache, uint64_t pc) {
    return &cache[decoded_insn_index(pc)];
}

static inline DecodedInsnReplay decoded_insn_handler(const DecodedInsn* slot, uint32_t word) {
    return slot->word == word ? slot->replay : NULL;
}

typedef bool (*DecodedInsnDecode)(void* ctx, uint32_t word, DecodedInsn* slot);

static inline bool decoded_insn_dispatch(DecodedInsn* slot, void* ctx, uint32_t word,
                                         DecodedInsnDecode decode, DecodeStats* stats) {
    DecodedInsnReplay previous = decoded_insn_handler(slot, word);
    if (likely(previous) && likely(previous(ctx, slot->operands))) {
        decode_stats_hit(stats);
        return true;
    }
    bool handled = decode(ctx, word, slot);
    if (handled) {
        /* A declined replay cannot refill itself. Only a newly installed handler is a fill. */
        decode_stats_slow(stats, decoded_insn_handler(slot, word) != previous);
    }
    return handled;
}

/* On the slow path, a matching replay has already declined this word. */
static inline bool decoded_insn_tried(const DecodedInsn* slot, uint32_t word,
                                      DecodedInsnReplay replay) {
    return slot->word == word && slot->replay == replay;
}

static inline void decoded_insn_fill(DecodedInsn* slot, uint32_t word,
                                     DecodedInsnReplay replay, const void* operands, size_t size) {
    if (size <= sizeof(slot->operands)) {
        if (size) {
            memcpy(slot->operands, operands, size);
        }
        slot->word = word;
        slot->replay = replay;
    }
}

/* Fixed-size copies in integer-sized chunks let the optimizer keep small
 * decoded operands in registers, even with stack protection enabled. */
static inline __attribute__((always_inline)) void decoded_insn_copy(
    void* dest, const void* data, size_t size) {
    unsigned char* out = dest;
    const unsigned char* in = data;

#pragma GCC unroll 16
    for (size_t i = 0; i < size; i += sizeof(int)) {
        size_t left = size - i;
        memcpy(out + i, in + i, left < sizeof(int) ? left : sizeof(int));
    }
}

/* Keep the original decoded operands available for a fill after execution. */
#define DECODE_REPLAY_CONTEXT(name, type, execute, context)   \
    static bool name(void* ctx, const void* data) {           \
        type operands;                                        \
        decoded_insn_copy(&operands, data, sizeof(operands)); \
        return execute(context, &operands);                   \
    }

#define DECODE_REPLAY(name, type, execute) DECODE_REPLAY_CONTEXT(name, type, execute, ctx)

static inline bool decoded_insn_execute(DecodedInsn* slot, void* ctx, uint32_t word,
                                        DecodedInsnReplay replay, const void* operands, size_t size) {
    if (decoded_insn_tried(slot, word, replay)) {
        return false;
    }
    bool handled = replay(ctx, operands);
    if (handled) {
        decoded_insn_fill(slot, word, replay, operands, size);
    }
    return handled;
}

#endif

#endif
