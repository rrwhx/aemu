#ifndef AEMU_LINUX_USER_MMAP_H
#define AEMU_LINUX_USER_MMAP_H

#include "cpu.h"
#include "exec/stats.h"

#if defined(TARGET_X86_64) || defined(TARGET_RISCV64) || defined(TARGET_AARCH64)
enum { LINUX_USER_SHADOW_STACK = 1U << 8 };
void* linux_user_shadow_lookup(CPUState* cpu, uint64_t addr, unsigned size);
void* linux_user_shadow_ptr(CPUState* cpu, uint64_t addr, unsigned size, bool write);
int linux_user_alloc_shadow_stack(CPUState* cpu, uint64_t size, uint64_t* ssp);
int linux_user_free_shadow_stack(CPUState* cpu, uint64_t* ssp);
int64_t linux_user_map_shadow_stack(CPUState* cpu, uint64_t addr, uint64_t size, unsigned flags);
#endif

#include <sys/mman.h>

#ifdef TARGET_AARCH64
enum { LINUX_USER_PROT_BTI = 0x10 };
#endif

typedef struct UserMapping {
    uint64_t start, end;
    unsigned prot, pkey;
} UserMapping;

typedef struct LinuxUserMemory {
    uintptr_t guest_base;
    uint64_t limit;
    size_t page_size;
    /* Process startup data for /proc/self. argv belongs to the frontend. */
    char** argv;
    uint64_t stack_start, auxv;
    size_t auxv_size;
    UserMapping* maps;
    size_t count, capacity;
#ifdef TARGET_X86_64
    unsigned allocated_pkeys;
    int exec_only_pkey;
#endif
#if defined(TARGET_X86_64) || defined(TARGET_RISCV64) || defined(TARGET_AARCH64)
    uint64_t shadow_stack_base, shadow_stack_size, shadow_stack_locked;
#endif
} LinuxUserMemory;

bool linux_user_memory_init(CPUState* cpu);
void linux_user_memory_destroy(CPUState* cpu);
size_t linux_user_page_size(const CPUState* cpu);
uint8_t* linux_user_lookup(CPUState* cpu, uint64_t addr, size_t size, unsigned prot);
_Noreturn void linux_user_memory_fault(CPUState* cpu, uint64_t addr, size_t size, unsigned prot);

static inline CachedPage* linux_user_page(CPUState* cpu, uint64_t addr, unsigned prot) {
    unsigned slot = (addr >> EXEC_PAGE_BITS) % USER_PAGE_SLOTS;
    return prot == PROT_EXEC ? &cpu->runtime.user.fetch : &cpu->runtime.user.data[slot];
}

static inline uint64_t linux_user_untag_address(CPUState* cpu, uint64_t addr) {
#if defined(TARGET_RISCV64)
    return riscv_user_address(cpu_env(cpu), addr);
#elif defined(TARGET_AARCH64)
    return aarch64_untag_user(addr);
#else
    return addr;
#endif
}

/* A hit grants the requested permission for the rest of the page. */
static inline const CachedPage* linux_user_cached_page(CPUState* cpu, uint64_t addr, unsigned prot) {
    const CachedPage* entry = linux_user_page(cpu, addr, prot);
    uint64_t page_mask = ~EXEC_PAGE_OFFSET_MASK;
    /* Fetch has its own slot and never needs a data permission mask. */
    uint64_t tag = prot == PROT_EXEC ? entry->tag : entry->tag & (page_mask | prot);
    if (likely(tag == ((addr & page_mask) | prot))) {
        if (prot == PROT_EXEC) {
            INTERP_COUNT(cpu, code_hits);
        } else {
            INTERP_COUNT(cpu, data_hits);
        }
        return entry;
    }
    if (prot == PROT_EXEC) {
        INTERP_COUNT(cpu, code_misses);
    } else {
        INTERP_COUNT(cpu, data_misses);
    }
    return NULL;
}

/* Callers have checked the page boundary and applied pointer untagging.
 * prot requests at least one permission. Misses still check the full range. */
static inline uint8_t* linux_user_host_in_page(CPUState* cpu, uint64_t addr, size_t size, unsigned prot) {
    const CachedPage* entry = linux_user_cached_page(cpu, addr, prot);
    return likely(entry) ? cached_page_ptr(entry, addr) : linux_user_lookup(cpu, addr, size, prot);
}

/* Callers apply any architecture-specific pointer untagging. */
static inline uint8_t* linux_user_host(CPUState* cpu, uint64_t addr, size_t size, unsigned prot) {
    if (prot && size <= exec_page_remaining(addr)) {
        return linux_user_host_in_page(cpu, addr, size, prot);
    }
    return linux_user_lookup(cpu, addr, size, prot);
}

static inline uint8_t* linux_user_access(CPUState* cpu, uint64_t addr, size_t size, unsigned prot) {
    uint8_t* host = linux_user_host(cpu, addr, size, prot);
    if (!host) {
        linux_user_memory_fault(cpu, addr, size, prot);
    }
    return host;
}

static inline uint8_t* linux_user_access_in_page(CPUState* cpu, uint64_t addr, size_t size, unsigned prot) {
    uint8_t* host = linux_user_host_in_page(cpu, addr, size, prot);
    if (!host) {
        linux_user_memory_fault(cpu, addr, size, prot);
    }
    return host;
}

int64_t linux_user_mmap(CPUState* cpu, uint64_t addr, uint64_t size,
                        unsigned prot, unsigned flags, int fd, uint64_t offset);
int64_t linux_user_mmap_abi(CPUState* cpu, uint64_t addr, uint64_t size,
                            unsigned prot, unsigned flags, int fd, uint64_t offset, bool abi32);
int linux_user_munmap(CPUState* cpu, uint64_t addr, uint64_t size);
int64_t linux_user_mremap(CPUState* cpu, uint64_t addr, uint64_t old_size,
                          uint64_t new_size, unsigned flags, uint64_t new_addr, bool abi32);
int linux_user_mprotect(CPUState* cpu, uint64_t addr, uint64_t size, unsigned prot);
#ifdef TARGET_X86_64
int linux_user_pkey_alloc(CPUState* cpu, uint64_t flags, uint64_t rights);
int linux_user_pkey_free(CPUState* cpu, int pkey);
int linux_user_pkey_mprotect(CPUState* cpu, uint64_t addr, uint64_t size, unsigned prot, int pkey);
#endif
uint64_t linux_user_brk(CPUState* cpu, uint64_t requested);

#endif
