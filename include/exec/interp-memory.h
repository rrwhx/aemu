#ifndef AEMU_INTERP_MEMORY_H
#define AEMU_INTERP_MEMORY_H

#include "exec/interp-runtime.h"
#include "exec/memory-access.h"
#include "exec/stats.h"

#ifdef CONFIG_USER_ONLY
#include "linux-user/mmap.h"

CodeMapping interp_resolve_code(CPUState* cpu, uint64_t pc, unsigned size);

/* Instruction addresses do not use RISC-V's data pointer masking. A zero
 * size requests a speculative page pointer for variable-length decode. */
static inline CodeMapping interp_fetch_mapping(CPUState* cpu, uint64_t pc, unsigned size) {
#ifdef TARGET_AARCH64
    pc = aarch64_untag_user(pc);
#endif
    const CachedPage* entry = linux_user_cached_page(cpu, pc, PROT_EXEC);
    if (likely(entry)) {
        return (CodeMapping){cached_page_ptr(entry, pc), true};
    }
    return interp_resolve_code(cpu, pc, size);
}
#else
#include "exec/system-memory.h"

static inline uint64_t interp_translate(CPUState* cpu, uint64_t va, MMUAccessType access) {
    InterpDataAddress page = interp_memory_page(cpu, va, 1, access);
    return page.physical + (va & EXEC_PAGE_OFFSET_MASK);
}

/* Debug reads must leave guest fault state unchanged. */
bool interp_probe_read(CPUState* cpu, uint64_t vaddr, uint64_t* paddr);
#endif

static inline const uint8_t* interp_fetch_page(CPUState* cpu, uint64_t pc) {
    return interp_fetch_mapping(cpu, pc, 0).host;
}

uint64_t cpu_fetch(CPUState* cpu, uint64_t addr, unsigned size);

#endif
