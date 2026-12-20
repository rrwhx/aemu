/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef AEMU_HOST_ATOMIC_H
#define AEMU_HOST_ATOMIC_H

/* Sequentially consistent accesses to naturally aligned guest memory. */
uint64_t host_atomic_load_le(void* p, unsigned size);
void host_atomic_store_le(void* p, unsigned size, uint64_t value);
bool host_atomic_cas_le(void* p, unsigned size, uint64_t* expected, uint64_t desired);

typedef struct AtomicPair {
    uint64_t lo, hi;
} AtomicPair;

/* Each half of the pair is in host byte order. */
bool host_atomic128_supported(void);
AtomicPair host_atomic_cas_pair(AtomicPair* p, AtomicPair expected, AtomicPair desired);

/* A single guest CPU may perform the comparison and store in software when
 * no hardware 128-bit compare-and-swap is available. */
AtomicPair interp_cas_pair(AtomicPair* p, AtomicPair expected, AtomicPair desired);

#endif
