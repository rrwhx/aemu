#ifndef AEMU_MIGRATION_STREAM_H
#define AEMU_MIGRATION_STREAM_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "qemu/fifo8.h"

int checkpoint_u64(FILE* stream, bool save, uint64_t* value);
int checkpoint_bytes(FILE* stream, bool save, void* data, size_t size);
int checkpoint_string(FILE* stream, bool save, char* text, size_t capacity);
int checkpoint_uart_rx(FILE* stream, bool save, Fifo8* fifo, unsigned capacity);

/* Encode integer fields explicitly, independent of host layout and padding. */
#define CKPT_FIELD(field)                                                            \
    do {                                                                             \
        uint64_t checkpoint_value = save ? (uint64_t)(field) : 0;                    \
        int checkpoint_status = checkpoint_u64(stream, save, &checkpoint_value);     \
        if (checkpoint_status) {                                                     \
            return checkpoint_status;                                                \
        }                                                                            \
        if (!save) {                                                                 \
            if ((uint64_t)(__typeof__(field))checkpoint_value != checkpoint_value) { \
                return -EINVAL;                                                      \
            }                                                                        \
            (field) = checkpoint_value;                                              \
        }                                                                            \
    } while (0)

#define CKPT_ARRAY(field)                                                                        \
    do {                                                                                         \
        for (size_t checkpoint_index = 0; checkpoint_index < sizeof(field) / sizeof((field)[0]); \
             checkpoint_index++) {                                                               \
            CKPT_FIELD((field)[checkpoint_index]);                                               \
        }                                                                                        \
    } while (0)

#define CKPT_BYTES(field)                                                             \
    do {                                                                              \
        int checkpoint_status = checkpoint_bytes(stream, save, field, sizeof(field)); \
        if (checkpoint_status) {                                                      \
            return checkpoint_status;                                                 \
        }                                                                             \
    } while (0)
#endif
