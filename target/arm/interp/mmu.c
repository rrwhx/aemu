#include "qemu/osdep.h"
#include "exec/interp-memory.h"

#include <endian.h>

static _Noreturn void abort_access(CPUState* cpu, uint64_t vaddr, MMUAccessType access,
                                   unsigned syndrome) {
    unsigned ec = access == MMU_INST_FETCH ? 0x20 : 0x24;
    if (cpu_env(cpu)->pstate & 12) {
        ec++; /* same exception level */
    }
    aarch64_exception(cpu, ec, syndrome | (access == MMU_DATA_STORE ? 1U << 6 : 0), vaddr);
}

static int arm_walk(CPUState* cpu, uint64_t vaddr, MMUAccessType access,
                    bool user, uint64_t* paddr, uint64_t* leaf) {
    CPUArchState* env = cpu_env(cpu);
    bool wr = access == MMU_DATA_STORE;
    bool exec = access == MMU_INST_FETCH;
    bool upper = vaddr >> 55 & 1;
    unsigned tsz = env->tcr >> (upper ? 16 : 0) & 63;
    /* TG0 and TG1 use different encodings for the same three granules. */
    static const uint8_t page_shifts[2][4] = {{12, 16, 14, 0}, {0, 14, 12, 16}};
    unsigned tg = env->tcr >> (upper ? 30 : 14) & 3;
    unsigned page_shift = page_shifts[upper][tg];
    if (tsz < 16 || tsz > 39 || !page_shift) {
        return 4;
    }
    uint64_t high_mask = UINT64_MAX << (64 - tsz);
    if ((env->tcr & (UINT64_C(1) << (upper ? 38 : 37))) &&
        !(exec && (env->tcr & (UINT64_C(1) << (upper ? 52 : 51))))) {
        high_mask &= UINT64_C(0x00ffffffffffffff); /* top byte ignored */
    }
    if ((vaddr & high_mask) != (upper ? high_mask : 0)) {
        return 0;
    }
    unsigned stride = page_shift - 3;
    unsigned index_bits = 64 - tsz - page_shift;
    unsigned start = 4 - (index_bits + stride - 1) / stride;
    unsigned topbits = index_bits - stride * (3 - start);
    unsigned ips = (env->tcr >> 32) & 7;
    unsigned pa_bits = ips == 0 ? 32 : ips == 1 ? 36
                                                : 40;
    uint64_t pa_mask = (UINT64_C(1) << pa_bits) - 1;
    uint64_t table = (upper ? env->ttbr1 : env->ttbr0) & UINT64_C(0xffffffffffff) &
                     ~((UINT64_C(8) << topbits) - 1);
    if (env->tcr & (UINT64_C(1) << (upper ? 23 : 7))) {
        return 4 + start;
    }
    if (table & ~pa_mask) {
        return 0; /* Address size fault on the translation base. */
    }
    uint64_t restrictions = 0;
    for (unsigned level = start; level < 4; level++) {
        unsigned shift = page_shift + stride * (3 - level);
        unsigned mask = (1U << (level == start ? topbits : stride)) - 1;
        uint64_t pte_addr = table + ((vaddr >> shift) & mask) * 8;
        const void* pte_ptr = interp_phys_ptr(cpu, pte_addr, 8, false);
        if (!pte_ptr) {
            return 0x14 + level;
        }
        uint64_t pte;
        memcpy(&pte, pte_ptr, 8);
        pte = le64toh(pte);
        bool block_allowed = level == 2 || (level == 1 && page_shift == 12);
        if (!(pte & 1) || (!(pte & 2) && !block_allowed)) {
            return 4 + level;
        }
        table = pte & UINT64_C(0xffffffffffff) & ~((UINT64_C(1) << page_shift) - 1);
        if (table & ~pa_mask) {
            return level; /* Address size fault at this level. */
        }
        if (level != 3 && (pte & 2)) {
            restrictions |= pte;
            continue;
        }
        if (!(pte & (1U << 10))) {
            return 8 + level;
        }
        bool user_allowed = (pte & (1U << 6)) && !(restrictions & (UINT64_C(1) << 61));
        bool readonly = (pte & (1U << 7)) || (restrictions & (UINT64_C(1) << 62));
        bool xn = (pte & (UINT64_C(1) << (user ? 54 : 53))) ||
                  (restrictions & (UINT64_C(1) << (user ? 60 : 59)));
        if ((user && !user_allowed) || (!user && !exec && user_allowed && (env->pstate & A64_PSTATE_PAN)) ||
            (wr && readonly) || (exec && xn)) {
            return 12 + level;
        }
        uint64_t offset_mask = (UINT64_C(1) << shift) - 1;
        if (leaf) {
            *leaf = pte;
        }
        *paddr = (table & ~offset_mask) | (vaddr & offset_mask);
        return -1;
    }
    return 7;
}

static uint64_t arm_page_walk(CPUState* cpu, uint64_t vaddr, MMUAccessType access, bool user) {
    uint64_t paddr = 0;
    int syndrome = arm_walk(cpu, vaddr, access, user, &paddr, NULL);
    if (syndrome >= 0) {
        abort_access(cpu, vaddr, access, syndrome);
    }
    return paddr;
}

bool a64_guarded_page(CPUState* cpu, uint64_t addr) {
    unsigned context = interp_mmu_context(cpu, MMU_INST_FETCH);
    uint64_t pa, leaf = 0;
    if (context & INTERP_MMU_PAGING) {
        arm_walk(cpu, addr, MMU_INST_FETCH, context & INTERP_MMU_USER, &pa, &leaf);
    }
    return (leaf >> 50) & 1; /* GP */
}

/* LSE2 relaxes atomic alignment only for Normal memory. Translation disabled
 * at EL1 assigns Device attributes to data accesses on this machine. */
bool a64_atomic_normal_memory(CPUState* cpu, uint64_t addr, MMUAccessType access) {
    unsigned context = interp_mmu_context(cpu, access);
    uint64_t pa, leaf = 0;
    if (!(context & INTERP_MMU_PAGING)) {
        return false;
    }
    int fault = arm_walk(cpu, addr, access, context & INTERP_MMU_USER, &pa, &leaf);
    if (fault >= 0) {
        abort_access(cpu, addr, access, fault);
    }
    unsigned attr_index = (leaf >> 2) & 7;
    return (cpu_env(cpu)->mair >> (attr_index * 8)) & 0xf0;
}

bool interp_probe_read(CPUState* cpu, uint64_t vaddr, uint64_t* paddr) {
    unsigned context = interp_mmu_context(cpu, MMU_DATA_LOAD);
    if (!(context & INTERP_MMU_PAGING)) {
        *paddr = vaddr;
        return true;
    }
    return arm_walk(cpu, vaddr, MMU_DATA_LOAD, context & INTERP_MMU_USER, paddr, NULL) < 0;
}

InterpDataAddress interp_fill_tlb(CPUState* cpu, uint64_t vaddr, unsigned size,
                                  MMUAccessType access, unsigned context) {
    bool user = context & INTERP_MMU_USER;
    uint64_t pa = (context & INTERP_MMU_PAGING) ? arm_page_walk(cpu, vaddr, access, user) : vaddr;
    return interp_cache_access(cpu, vaddr, pa, access);
}

uint64_t interp_mmio_fault(CPUState* cpu, uint64_t vaddr, uint64_t paddr, unsigned size,
                           MMUAccessType access) {
    abort_access(cpu, vaddr, access, 0x10);
}
