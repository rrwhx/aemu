#include "qemu/osdep.h"
#include "exec/interp-memory.h"

static uint64_t x86_walk(CPUState* cpu, uint64_t vaddr, MMUAccessType access,
                         bool user, bool probe, bool shadow) {
    CPUArchState* env = cpu_env(cpu);
    bool store = access == MMU_DATA_STORE;
    bool fetch = access == MMU_INST_FETCH;
    bool pae = env->cr[4] & 32;
    bool lm = env->efer & (1 << 10);
    bool keys_enabled = lm && !fetch && !shadow && (env->cr[4] & X86_CR4_PKE) && env->pkru;
    bool user_page = true;
    bool check_write = !shadow && store && (user || (env->cr[0] & 0x10000));
    bool write_protected = false;
    if (lm && x86_canonicalize(env, vaddr) != vaddr) {
        if (probe) {
            return UINT64_MAX;
        }
        x86_fault(cpu, 13, 0);
    }
    unsigned size = pae ? 8 : 4;
    unsigned bits = pae ? 9 : 10;
    unsigned shift = lm ? ((env->cr[4] & X86_CR4_LA57) ? 48 : 39) : pae ? 30
                                                                        : 22;
    uint64_t frame = pae ? 0xffffffffff000ULL : 0xfffff000;
    uint64_t table = env->cr[3] & frame;
    uint64_t idx_mask = (1 << bits) - 1;
    bool fetch_error = fetch && ((env->efer & 0x800) || (env->cr[4] & X86_CR4_SMEP));
    unsigned error = (store ? 2 : 0) | (user ? 4 : 0) | (fetch_error ? 16 : 0) |
                     (shadow ? 1U << 6 : 0);
    if (pae && !lm) {
        table = env->cr[3] & ~31ULL;
        idx_mask = 3;
    }
    for (;;) {
        uint64_t pte_addr = table + ((vaddr >> shift) & idx_mask) * size;
        const uint8_t* pte_ptr = interp_phys_ptr(cpu, pte_addr, size, false);
        uint64_t pte = 0;
        if (pte_ptr) {
            memcpy(&pte, pte_ptr, size);
        }
        if (!(pte & 1)) {
            break;
        }
        bool legacy_pdpt = pae && !lm && shift == 30;
        if (!legacy_pdpt &&
            ((user && !(pte & 4)) ||
             (fetch && (pte >> 63) && (env->efer & 0x800)))) {
            error |= 1;
            break;
        }
        bool leaf = shift == 12 || (!legacy_pdpt && shift <= 30 && (pte & 128));
        user_page &= legacy_pdpt || (pte & 4);
        if (leaf && user_page && !user &&
            (fetch ? (env->cr[4] & X86_CR4_SMEP) : x86_smap_active(env))) {
            error |= 1;
            break;
        }
        write_protected |= !legacy_pdpt && (check_write || (shadow && !leaf)) && !(pte & 2);
        if (leaf && shadow && (write_protected || (pte & 2) || !(pte & 64) || user != user_page)) {
            error |= 1;
            break;
        }
        if (leaf && keys_enabled && user_page) {
            unsigned key = (pte >> 59) & 15;
            unsigned rights = (env->pkru >> (2 * key)) & 3;
            if ((rights & X86_PKRU_AD) ||
                ((rights & X86_PKRU_WD) && check_write)) {
                error |= 1 | (1U << 5); /* Present, protection key violation. */
                break;
            }
        }
        /* A key violation sets PF.PK even if the same page is read-only. */
        if (!shadow && write_protected && (leaf || !user_page)) {
            error |= 1;
            break;
        }
        if (!probe && !legacy_pdpt) {
            uint64_t updated = pte | 32 | ((leaf && store) ? 64 : 0);
            if (pte != updated) {
                uint8_t* write_ptr = interp_phys_ptr(cpu, pte_addr, size, true);
                if (!write_ptr) {
                    break;
                }
                memcpy(write_ptr, &updated, size);
            }
        }
        table = pte & frame;
        if (leaf) {
            uint64_t offset_mask = (1ULL << shift) - 1;
            return (table & ~offset_mask) | (vaddr & offset_mask);
        }
        shift -= bits;
        idx_mask = (1 << bits) - 1;
    }
    if (probe) {
        return UINT64_MAX;
    }
    env->cr[2] = vaddr;
    x86_fault(cpu, 14, error);
}

bool interp_probe_read(CPUState* cpu, uint64_t vaddr, uint64_t* paddr) {
    unsigned context = interp_mmu_context(cpu, MMU_DATA_LOAD);
    if (!(context & INTERP_MMU_PAGING)) {
        *paddr = (uint32_t)vaddr;
        return true;
    }
    uint64_t physical = x86_walk(cpu, vaddr, MMU_DATA_LOAD, context & INTERP_MMU_USER, true, false);
    if (physical == UINT64_MAX) {
        return false;
    }
    *paddr = physical;
    return true;
}

InterpDataAddress interp_fill_tlb(CPUState* cpu, uint64_t vaddr, unsigned size,
                                  MMUAccessType access, unsigned context) {
    bool user = context & INTERP_MMU_USER;
    uint64_t pa = (context & INTERP_MMU_PAGING)
                      ? x86_walk(cpu, vaddr, access, user, false, false)
                      : (uint32_t)vaddr;
    return interp_cache_access(cpu, vaddr, pa, access);
}

void* x86_shadow_ptr(CPUState* cpu, uint64_t addr, unsigned size, bool user, bool write) {
    if (cpu_env(cpu)->cr[0] & (UINT64_C(1) << 31)) {
        MMUAccessType access = write ? MMU_DATA_STORE : MMU_DATA_LOAD;
        uint64_t phys = x86_walk(cpu, addr, access, user, false, true);
        void* ptr = interp_phys_ptr(cpu, phys, size, write);
        if (ptr) {
            return ptr;
        }
    }
    cpu_env(cpu)->cr[2] = addr;
    x86_fault(cpu, 14, (1U << 6) | (user ? 4 : 0) | (write ? 2 : 0));
}
