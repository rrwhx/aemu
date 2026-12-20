/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef AEMU_BIT_PERMUTE_H
#define AEMU_BIT_PERMUTE_H

#include <stdint.h>

/* Number selected bits from least to most significant. */
static inline uint64_t bit_extract_mask(uint64_t value, uint64_t mask) {
    uint64_t result = 0;
    for (uint64_t dst = 1; mask; dst <<= 1, mask &= mask - 1) {
        if (value & (mask & -mask)) {
            result |= dst;
        }
    }
    return result;
}

static inline uint64_t bit_deposit_mask(uint64_t value, uint64_t mask) {
    uint64_t result = 0;
    for (; mask; value >>= 1, mask &= mask - 1) {
        if (value & 1) {
            result |= mask & -mask;
        }
    }
    return result;
}

#endif
