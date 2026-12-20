#ifndef AEMU_EXEC_SOFT_TLB_H
#define AEMU_EXEC_SOFT_TLB_H

#include "exec/code-page.h"
#include "exec/stats.h"
#include "exec/mmu-access.h"
#include <string.h>

enum { SOFT_TLB_SLOTS = 2048 };
_Static_assert((SOFT_TLB_SLOTS & (SOFT_TLB_SLOTS - 1)) == 0, "TLB size must be a power of two");

typedef struct SoftTLBEntry {
    uint64_t vpage;
    InterpDataAddress page; /* Physical page base and optional whole-page host mapping. */
    uint32_t generation;
    uint8_t permissions; /* One bit per checked MMUAccessType. Zero is invalid. */
} SoftTLBEntry;

typedef struct SoftTLB {
    CachedPage code;
    unsigned context; /* Effective translation context shared by all live entries. */
    uint32_t generation;
    SoftTLBEntry entries[SOFT_TLB_SLOTS];
    uint64_t flushes, switches, wraps;
} SoftTLB;

static inline void soft_tlb_flush(SoftTLB* tlb) {
#ifdef CONFIG_STAT
    tlb->flushes++;
#endif
    tlb->code.tag = 0;
    if (++tlb->generation == 0) {
#ifdef CONFIG_STAT
        tlb->wraps++;
#endif
        memset(tlb->entries, 0, sizeof(tlb->entries));
    }
}

static inline void soft_tlb_select(SoftTLB* tlb, unsigned context) {
    if (tlb->context != context) {
#ifdef CONFIG_STAT
        tlb->switches++;
#endif
        soft_tlb_flush(tlb);
        tlb->context = context;
    }
}

static inline SoftTLBEntry* soft_tlb_entry(SoftTLB* tlb, uint64_t va) {
    return &tlb->entries[(va >> EXEC_PAGE_BITS) & (SOFT_TLB_SLOTS - 1)];
}

static inline bool soft_tlb_matches(const SoftTLB* tlb, const SoftTLBEntry* entry,
                                    uint64_t va) {
    return entry->generation == tlb->generation &&
           entry->vpage == (va & ~EXEC_PAGE_OFFSET_MASK);
}

static inline void soft_tlb_install(SoftTLB* tlb, uint64_t va, InterpDataAddress page,
                                    unsigned permissions) {
    *soft_tlb_entry(tlb, va) = (SoftTLBEntry){
        .vpage = va & ~EXEC_PAGE_OFFSET_MASK,
        .page = page,
        .generation = tlb->generation,
        .permissions = permissions,
    };
}

#endif
