/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/host-atomic.h"
#ifdef __x86_64__
#include <cpuid.h>
#endif

uint64_t host_atomic_load_le(void* p, unsigned size) {
    switch (size) {
    case 1:
        return __atomic_load_n((uint8_t*)p, __ATOMIC_SEQ_CST);
    case 2:
        return le16_to_cpu(__atomic_load_n((uint16_t*)p, __ATOMIC_SEQ_CST));
    case 4:
        return le32_to_cpu(__atomic_load_n((uint32_t*)p, __ATOMIC_SEQ_CST));
    default:
        return le64_to_cpu(__atomic_load_n((uint64_t*)p, __ATOMIC_SEQ_CST));
    }
}

void host_atomic_store_le(void* p, unsigned size, uint64_t value) {
    switch (size) {
    case 1:
        __atomic_store_n((uint8_t*)p, value, __ATOMIC_SEQ_CST);
        break;
    case 2:
        __atomic_store_n((uint16_t*)p, cpu_to_le16(value), __ATOMIC_SEQ_CST);
        break;
    case 4:
        __atomic_store_n((uint32_t*)p, cpu_to_le32(value), __ATOMIC_SEQ_CST);
        break;
    default:
        __atomic_store_n((uint64_t*)p, cpu_to_le64(value), __ATOMIC_SEQ_CST);
        break;
    }
}

/* On failure return the competing value through *expected. */
bool host_atomic_cas_le(void* p, unsigned size, uint64_t* expected, uint64_t desired) {
    switch (size) {
    case 1: {
        uint8_t e = *expected;
        bool ok = __atomic_compare_exchange_n((uint8_t*)p, &e, desired, false,
                                              __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        *expected = e;
        return ok;
    }
    case 2: {
        uint16_t e = cpu_to_le16(*expected);
        bool ok = __atomic_compare_exchange_n((uint16_t*)p, &e, cpu_to_le16(desired),
                                              false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        *expected = le16_to_cpu(e);
        return ok;
    }
    case 4: {
        uint32_t e = cpu_to_le32(*expected);
        bool ok = __atomic_compare_exchange_n((uint32_t*)p, &e, cpu_to_le32(desired),
                                              false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        *expected = le32_to_cpu(e);
        return ok;
    }
    default: {
        uint64_t e = cpu_to_le64(*expected);
        bool ok = __atomic_compare_exchange_n((uint64_t*)p, &e, cpu_to_le64(desired),
                                              false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        *expected = le64_to_cpu(e);
        return ok;
    }
    }
}

bool host_atomic128_supported(void) {
#if defined(__x86_64__)
    static int support;
    int value = __atomic_load_n(&support, __ATOMIC_RELAXED);

    if (!value) {
        unsigned eax, ebx, ecx, edx;
        bool available = __get_cpuid(1, &eax, &ebx, &ecx, &edx) && (ecx & bit_CMPXCHG16B);
        value = available ? 1 : -1;
        __atomic_store_n(&support, value, __ATOMIC_RELAXED);
    }
    return value > 0;
#elif defined(__aarch64__) || defined(__GCC_HAVE_SYNC_COMPARE_AND_SWAP_16)
    return true;
#else
    return false;
#endif
}

/* Expected and desired words are in host byte order for each memory half. */
AtomicPair host_atomic_cas_pair(AtomicPair* ptr, AtomicPair expected, AtomicPair desired) {
#if defined(__x86_64__)
    asm volatile("lock cmpxchg16b %0"
                 : "+m"(*ptr), "+a"(expected.lo), "+d"(expected.hi)
                 : "b"(desired.lo), "c"(desired.hi)
                 : "cc", "memory");
    return expected;
#elif defined(__aarch64__)
    AtomicPair old, store;
    unsigned status;

    /* Complete an exclusive store even on mismatch to validate the full load. */
    asm volatile("0: ldaxp %[lo], %[hi], %[mem]\n\t"
                 "cmp %[lo], %[cmp_lo]\n\t"
                 "ccmp %[hi], %[cmp_hi], #0, eq\n\t"
                 "csel %[store_lo], %[new_lo], %[lo], eq\n\t"
                 "csel %[store_hi], %[new_hi], %[hi], eq\n\t"
                 "stlxp %w[status], %[store_lo], %[store_hi], %[mem]\n\t"
                 "cbnz %w[status], 0b\n\t"
                 "dmb ish"
                 : [mem] "+Q"(*ptr), [status] "=&r"(status),
                   [lo] "=&r"(old.lo), [hi] "=&r"(old.hi),
                   [store_lo] "=&r"(store.lo), [store_hi] "=&r"(store.hi)
                 : [cmp_lo] "r"(expected.lo), [cmp_hi] "r"(expected.hi),
                   [new_lo] "r"(desired.lo), [new_hi] "r"(desired.hi)
                 : "cc", "memory");
    return old;
#elif defined(__GCC_HAVE_SYNC_COMPARE_AND_SWAP_16)
    __uint128_t compare, newval, old;
    AtomicPair result;

    memcpy(&compare, &expected, sizeof(compare));
    memcpy(&newval, &desired, sizeof(newval));
    old = __sync_val_compare_and_swap((__uint128_t*)ptr, compare, newval);
    memcpy(&result, &old, sizeof(result));
    return result;
#else
    g_assert_not_reached();
#endif
}

AtomicPair interp_cas_pair(AtomicPair* ptr, AtomicPair expected, AtomicPair desired) {
    if (host_atomic128_supported()) {
        return host_atomic_cas_pair(ptr, expected, desired);
    }
    AtomicPair old;
    memcpy(&old, ptr, sizeof(old));
    if (old.lo == expected.lo && old.hi == expected.hi) {
        memcpy(ptr, &desired, sizeof(desired));
    }
    return old;
}
