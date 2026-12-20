// SPDX-FileCopyrightText: (c) 2025-2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0
// AEMU changes: Wormhole-only GNU C11 port.

// Architecture-independent simulator core: the error taxonomy + reporting, bit/integer helpers,
// and value-semantic raw memory access.
#pragma once
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"

#define bit_cast(type, expr)                       \
    ({                                             \
        __auto_type src_val = (expr);              \
        type dst_val;                              \
        _Static_assert(sizeof(src_val) == sizeof(dst_val), "size mismatch"); \
        memcpy(&dst_val, &src_val, sizeof(dst_val)); \
        dst_val;                                   \
    })

typedef enum TTSimErrorCategory {
    UndefinedBehavior, // as defined in tt-isa-documentation
    UnpredictableValue, // as defined in tt-isa-documentation
    NonContractualBehavior, // as defined in tt-isa-documentation
    AssertionFailure, // internal bug in simulator
    UnimplementedFunctionality, // not implemented yet
    UnsupportedFunctionality, // planned to never be implemented
    SystemError, // OS errors and similar
    ConfigurationError, // bad command line options, env vars, configuration files, etc.
} TTSimErrorCategory;

#define TTSIM_ERROR(category, fmt, ...) \
    ttsim_error(category, __func__, fmt "\n", ##__VA_ARGS__)

#define TTSIM_ERROR_NOFMT(category) \
    ttsim_error(category, __func__, NULL)

#define TTSIM_VERIFY(cond, category, fmt, ...) \
    do { \
        if (!(cond)) { \
            ttsim_error(category, __func__, fmt "\n", ##__VA_ARGS__); \
        } \
    } while (0)

// Use ASSERT instead of VERIFY only in cases where a sufficiently smart compiler could
// prove that the condition will never be violated. The message is optional; without one,
// the condition is printed.
#define TTSIM_ASSERT(cond, ...) TTSIM_VERIFY(cond, AssertionFailure, "%s", #cond)

// Code that can never be reached, e.g. the default of a switch whose cases cover every value.
#define TTSIM_UNREACHABLE(fmt, ...) TTSIM_ERROR(AssertionFailure, fmt, ##__VA_ARGS__)

// Whether [addr, addr + size) lies within [0, limit). The sum is never formed, so an address or size the guest supplies
// can't wrap around past the check.
static inline bool in_bounds(uint64_t addr, uint64_t size, uint64_t limit) {
    return (addr <= limit) && (size <= limit - addr);
}

_Noreturn void ttsim_error(TTSimErrorCategory category, const char *func, const char *fmt, ...);
