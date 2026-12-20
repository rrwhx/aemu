#ifndef AEMU_MIGRATION_CHECKPOINT_H
#define AEMU_MIGRATION_CHECKPOINT_H

#ifndef CONFIG_USER_ONLY
#include <errno.h>
#include <limits.h>

#include "hw/core/machine.h"
#include "qemu/emu-options.h"
#include "migration/stream.h"

/* Validate fixed capabilities against the selected preset. When the caller
 * supplies -cpu, validate its effective options instead of replacing them. */
#define CKPT_FIXED(value)                               \
    do {                                                \
        uint64_t expected = (value), actual = expected; \
        CKPT_FIELD(actual);                             \
        if (actual != expected) {                       \
            return -EXDEV;                              \
        }                                               \
    } while (0)

/* A feature word may mix fixed, reserved and selectable bits. An explicit
 * -cpu pins all bits. Otherwise only the model's switches can be restored. */
#define CKPT_CONFIG_MASK(field, mask)                        \
    do {                                                     \
        __typeof__(field) saved = (field);                   \
        CKPT_FIELD(saved);                                   \
        uint64_t allowed = check_cpu ? 0 : (uint64_t)(mask); \
        if (((saved ^ (field)) & ~allowed) != 0) {           \
            return -EXDEV;                                   \
        }                                                    \
        if (!save) {                                         \
            (field) = saved;                                 \
        }                                                    \
    } while (0)

#define CKPT_CONFIG(field) CKPT_CONFIG_MASK(field, UINT64_MAX)

/* Return zero on success or a negative errno. Restore into a fresh machine. */
int restore_checkpoint(CPUState* cpu, const char* directory, bool check_cpu);
int save_checkpoint(CPUState* cpu, const char* prefix);
bool checkpoint_prepare_restore(EmuOptions* opts);
bool checkpoint_boot_restore(CPUState* cpu, const char* directory, bool check_cpu);

int checkpoint_cpu_config(CPUState* cpu, FILE* stream, bool save, bool check_cpu);
int checkpoint_cpu_state(CPUState* cpu, FILE* stream, bool save);

#endif

#endif
