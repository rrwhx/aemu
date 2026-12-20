#ifndef AEMU_EXEC_SYSTEM_MEMORY_H
#define AEMU_EXEC_SYSTEM_MEMORY_H

#include "exec/interp-runtime.h"

uint8_t* interp_phys_ptr(CPUState* cpu, uint64_t addr, uint64_t size, bool write);

/* A target checks the requested access and installs only whole-page permissions
 * it can prove. A subpage translation may be returned without caching it. */
InterpDataAddress interp_fill_tlb(CPUState* cpu, uint64_t va, unsigned size,
                                  MMUAccessType access, unsigned context);

InterpDataAddress interp_cache_access(CPUState* cpu, uint64_t va, uint64_t pa, MMUAccessType access);

/* Fetch and data share one context. A switch invalidates every entry,
 * so only the miss path needs to select a new context. */
static inline const InterpDataAddress* interp_cached_page(CPUState* cpu, uint64_t va,
                                                          MMUAccessType access, unsigned context) {
    SoftTLB* tlb = &cpu->runtime.tlb;
    const SoftTLBEntry* entry = soft_tlb_entry(tlb, va);
    if (tlb->context != context || !soft_tlb_matches(tlb, entry, va) ||
        !(entry->permissions & (1u << access))) {
        return NULL;
    }
    INTERP_COUNT(cpu, data_hits);
    return &entry->page;
}

static inline InterpDataAddress interp_page_miss(CPUState* cpu, uint64_t va, unsigned size,
                                                 MMUAccessType access, unsigned context) {
    soft_tlb_select(&cpu->runtime.tlb, context);
    INTERP_COUNT(cpu, data_misses);
    return interp_fill_tlb(cpu, va, size, access, context);
}

static inline InterpDataAddress interp_lookup_page(CPUState* cpu, uint64_t va, unsigned size,
                                                   MMUAccessType access, unsigned context) {
    const InterpDataAddress* page = interp_cached_page(cpu, va, access, context);
    return likely(page) ? *page : interp_page_miss(cpu, va, size, access, context);
}

static inline InterpDataAddress interp_memory_page(CPUState* cpu, uint64_t va, unsigned size,
                                                   MMUAccessType access) {
    return interp_lookup_page(cpu, va, size, access, interp_mmu_context(cpu, access));
}

static inline InterpDataAddress interp_page_address(CPUState* cpu, InterpDataAddress page,
                                                    uint64_t va, unsigned size, MMUAccessType access) {
    unsigned offset = va & EXEC_PAGE_OFFSET_MASK;
    uint64_t pa = page.physical + offset;
    uint8_t* host = page.host ? page.host + offset : interp_phys_ptr(cpu, pa, size, access == MMU_DATA_STORE);
    return (InterpDataAddress){.physical = pa, .host = host};
}

static inline InterpDataAddress interp_data_address(CPUState* cpu, uint64_t va, unsigned size,
                                                    MMUAccessType access) {
    InterpDataAddress page = interp_memory_page(cpu, va, size, access);
    return interp_page_address(cpu, page, va, size, access);
}

CodeMapping interp_resolve_code(CPUState* cpu, uint64_t va, unsigned size, unsigned context);

/* Check the context before the one-page fast path, including MPRV fetch/data switches. */
static inline CodeMapping interp_fetch_mapping(CPUState* cpu, uint64_t va, unsigned size) {
    SoftTLB* tlb = &cpu->runtime.tlb;
    unsigned context = interp_mmu_context(cpu, MMU_INST_FETCH);
    uint64_t tag = (va & ~EXEC_PAGE_OFFSET_MASK) | 1;
    if (likely(tlb->code.tag == tag && tlb->context == context)) {
        INTERP_COUNT(cpu, code_hits);
        return (CodeMapping){cached_page_ptr(&tlb->code, va), true};
    }
    INTERP_COUNT(cpu, code_misses);
    return interp_resolve_code(cpu, va, size, context);
}

#endif
