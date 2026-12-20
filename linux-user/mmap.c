#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "hw/core/machine.h"
#include "exec/interp-runtime.h"
#include "exec/target.h"
#include "qemu/host-utils.h"
#include "qemu/bswap.h"
#include "linux-user/interp.h"
#include "mmap.h"
#include "uaccess.h"
#ifdef TARGET_X86_64
#include "target/i386/interp/insns.h"
#endif

#include <sys/mman.h>
#include <unistd.h>

enum { GUEST_PROT = PROT_READ | PROT_WRITE | PROT_EXEC };
_Static_assert((EXEC_PAGE_OFFSET_MASK & GUEST_PROT) == GUEST_PROT, "page tag permission bits");

static uint8_t* guest_to_host(const LinuxUserMemory* mem, uint64_t addr) {
    return (uint8_t*)(mem->guest_base + addr);
}

bool linux_user_memory_init(CPUState* cpu) {
    LinuxUserMemory* mem = calloc(1, sizeof(*mem));
    if (!mem) {
        return false;
    }
    mem->page_size = getpagesize();
    mem->limit = INTPTR_MAX;
#ifdef TARGET_X86_64
    mem->limit = x86_has(cpu_env(cpu), X86_FEAT_LA57) ? (UINT64_C(1) << 56)
                                                      : (UINT64_C(1) << 47);
    mem->allocated_pkeys = 1; /* Ordinary mappings start on key zero. */
    mem->exec_only_pkey = -1;
#endif
    if (interp_target.word_bits == 32) {
        mem->limit = UINT64_C(1) << 32;
        void* base = mmap(NULL, mem->limit, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                          -1, 0);
        if (base == MAP_FAILED) {
            free(mem);
            return false;
        }
        mem->guest_base = (uintptr_t)base;
    }
    cpu->runtime.user.memory = mem;
    return true;
}

size_t linux_user_page_size(const CPUState* cpu) {
    return cpu->runtime.user.memory ? cpu->runtime.user.memory->page_size : EXEC_PAGE_SIZE;
}

void linux_user_memory_destroy(CPUState* cpu) {
    LinuxUserMemory* mem = cpu->runtime.user.memory;
    if (mem) {
        if (mem->guest_base) {
            munmap(guest_to_host(mem, 0), mem->limit);
        } else {
            for (size_t i = 0; i < mem->count; i++) {
                UserMapping map = mem->maps[i];
                munmap(guest_to_host(mem, map.start), map.end - map.start);
            }
        }
        free(mem->maps);
        free(mem);
    }
#ifdef TARGET_I386
    free(cpu->runtime.user.vm86);
#endif
    free(cpu->runtime.user.interp_prefix);
    free(cpu->runtime.user.exec_path);
    free(cpu->runtime.user.signals);
#if defined(TARGET_I386) || defined(TARGET_X86_64)
    free(cpu->runtime.user.ldt);
#endif
}

/* Find the first mapping that ends after addr. */
static size_t mapping_at(const LinuxUserMemory* mem, uint64_t addr) {
    size_t lo = 0, hi = mem->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (mem->maps[mid].end <= addr) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

#if defined(TARGET_X86_64) || defined(TARGET_RISCV64) || defined(TARGET_AARCH64)
void* linux_user_shadow_lookup(CPUState* cpu, uint64_t addr, unsigned size) {
    const LinuxUserMemory* mem = cpu->runtime.user.memory;
    if (!mem) {
        return NULL;
    }
    size_t i = mapping_at(mem, addr);
    bool mapped = i < mem->count && mem->maps[i].start <= addr && size <= mem->maps[i].end - addr;
    unsigned required = LINUX_USER_SHADOW_STACK | PROT_WRITE;
    if (mapped && (mem->maps[i].prot & required) == required) {
        return guest_to_host(mem, addr);
    }
    return NULL;
}

void* linux_user_shadow_ptr(CPUState* cpu, uint64_t addr, unsigned size, bool write) {
    if (!cpu->runtime.user.memory) {
        interp_core_access_fault(cpu, AEMU_CORE_ADDRESS_VIRTUAL, addr);
    }
    void* ptr = linux_user_shadow_lookup(cpu, addr, size);
    if (ptr) {
        return ptr;
    }
#if defined(TARGET_RISCV64) || defined(TARGET_AARCH64)
    linux_user_memory_fault(cpu, addr, size, PROT_WRITE);
#else
    bool mapped = linux_user_lookup(cpu, addr, size, 0) != NULL;
    cpu_user_fault(cpu, SIGSEGV, (LinuxUserFault){
                                     .address = addr,
                                     .trap = 14,
                                     .code = mapped ? SEGV_ACCERR : SEGV_MAPERR,
                                     .error = (1U << 6) | 4 | (write ? 2 : 0) | mapped,
                                 });
#endif
}
#endif

#ifdef TARGET_X86_64
static unsigned pkey_denied_prot(const CPUState* cpu, unsigned pkey) {
    if (!(cpu_env(cpu)->cr[4] & X86_CR4_PKE) || cpu->runtime.user.setting_signal_frame) {
        return 0;
    }
    unsigned rights = (cpu_env(cpu)->pkru >> (2 * pkey)) & 3;
    if (rights & X86_PKRU_AD) {
        return PROT_READ | PROT_WRITE;
    }
    return rights & X86_PKRU_WD ? PROT_WRITE : 0;
}
#endif

static unsigned mapping_prot(const CPUState* cpu, unsigned prot, unsigned pkey) {
#if defined(TARGET_X86_64) || defined(TARGET_RISCV64) || defined(TARGET_AARCH64)
    if (prot & LINUX_USER_SHADOW_STACK) {
        prot &= ~(LINUX_USER_SHADOW_STACK | PROT_WRITE);
    }
#endif
#ifdef TARGET_X86_64
    if (cpu_env(cpu)->cr[4] & X86_CR4_PKE) {
        /* x86 implements execute-only mappings using the key's access disable bit. */
        if (prot == PROT_EXEC) {
            prot |= PROT_READ;
        }
        prot &= ~pkey_denied_prot(cpu, pkey);
    }
#endif
    return prot;
}

static uint8_t* lookup_range(CPUState* cpu, uint64_t addr, size_t size, unsigned prot,
                             size_t* prefix) {
    LinuxUserMemory* mem = cpu->runtime.user.memory;
    if (!mem) {
        if ((mapping_prot(cpu, GUEST_PROT, 0) & prot) != prot) {
            return NULL;
        }
        return machine_memory_ptr(interp_cpu_machine(cpu), addr, size, prot & PROT_WRITE);
    }
    if (addr >= mem->limit) {
        return NULL;
    }

    if (size > mem->limit - addr) {
        if (!prefix) {
            return NULL;
        }
        *prefix = size = mem->limit - addr;
    }
    size_t i = mapping_at(mem, addr);
    uint64_t end = addr + size;
    uint64_t pos = addr;
    while (i < mem->count) {
        UserMapping map = mem->maps[i++];
        unsigned effective = mapping_prot(cpu, map.prot, map.pkey);
        if (map.start > pos || (effective & prot) != prot) {
            break;
        }
        if (end <= map.end) {
            if (prot && !cpu->runtime.user.setting_signal_frame) {
                uint64_t page = pos & ~EXEC_PAGE_OFFSET_MASK;
                *linux_user_page(cpu, page, prot) = (CachedPage){
                    .tag = page | (prot == PROT_EXEC ? PROT_EXEC : effective),
                    .addend = mem->guest_base,
                };
            }
            return guest_to_host(mem, addr);
        }
        pos = map.end;
    }
    if (prefix && pos > addr) {
        *prefix = pos - addr;
        return guest_to_host(mem, addr);
    }
    return NULL;
}

uint8_t* linux_user_lookup(CPUState* cpu, uint64_t addr, size_t size, unsigned prot) {
    return lookup_range(cpu, addr, size, prot, NULL);
}

size_t linux_user_io_limit(const CPUState* cpu) {
    return INT32_MAX & ~(linux_user_page_size(cpu) - 1);
}

void* linux_user_io_buffer(CPUState* cpu, uint64_t addr, size_t* size, bool write) {
    if (!*size) {
        return NULL;
    }
    return lookup_range(cpu, linux_user_untag_address(cpu, addr), *size,
                        write ? PROT_WRITE : PROT_READ, size);
}

_Noreturn void linux_user_memory_fault(CPUState* cpu, uint64_t addr, size_t size, unsigned prot) {
    while (size > exec_page_remaining(addr)) {
        size_t chunk = exec_page_remaining(addr);
        if (chunk > UINT64_MAX - addr || !linux_user_lookup(cpu, addr, chunk, prot)) {
            break;
        }
        addr += chunk;
        size -= chunk;
    }
    if (machine_is_core(interp_cpu_machine(cpu))) {
        interp_core_access_fault(cpu, AEMU_CORE_ADDRESS_VIRTUAL, addr);
    }
    bool mapped = linux_user_lookup(cpu, addr, 1, 0) != NULL;
    int code = mapped ? SEGV_ACCERR : SEGV_MAPERR;
    unsigned pkey = 0;
#ifdef TARGET_X86_64
    if (mapped) {
        const LinuxUserMemory* mem = cpu->runtime.user.memory;
        UserMapping map = mem->maps[mapping_at(mem, addr)];
        if (pkey_denied_prot(cpu, map.pkey) & prot) {
            code = SEGV_PKUERR;
            pkey = map.pkey;
        }
    }
#endif
    cpu_user_fault(cpu, SIGSEGV, (LinuxUserFault){
                                     .address = addr,
                                     .code = code,
                                     .pkey = pkey,
#if defined(TARGET_I386) || defined(TARGET_X86_64)
                                     .trap = 14,
                                     .error = 4 | mapped | (code == SEGV_PKUERR ? 1U << 5 : 0) | ((prot & PROT_WRITE) ? 2 : 0) | ((prot & PROT_EXEC) ? 16 : 0),
#elif defined(TARGET_AARCH64)
                                     .trap = ((prot & PROT_EXEC ? 0x20U : 0x24U) << 26) | (1U << 25) | (mapped ? 0xf : 7) | (prot & PROT_WRITE ? 1U << 6 : 0),
#endif
                                 });
}

/* A replacement can split at most two intervals and add one in their place. */
static bool prepare_update(LinuxUserMemory* mem) {
    if (mem->capacity - mem->count >= 4) {
        return true;
    }
    size_t capacity = mem->capacity ? mem->capacity * 2 : 16;
    if (capacity > SIZE_MAX / sizeof(UserMapping)) {
        return false;
    }
    UserMapping* maps = realloc(mem->maps, capacity * sizeof(*maps));
    if (!maps) {
        return false;
    }
    mem->capacity = capacity;
    mem->maps = maps;
    return true;
}

static void update_mapping(CPUState* cpu, uint64_t start, uint64_t end, int prot, unsigned pkey) {
    LinuxUserMemory* mem = cpu->runtime.user.memory;
    size_t first = mapping_at(mem, start);
    size_t last = first;
    UserMapping entries[3];
    size_t count = 0;
    if (first < mem->count && mem->maps[first].start < start) {
        entries[count] = mem->maps[first];
        entries[count++].end = start;
    }
    if (prot >= 0) {
        entries[count++] = (UserMapping){.start = start, .end = end, .prot = prot, .pkey = pkey};
    }
    while (last < mem->count && mem->maps[last].start < end) {
        last++;
    }
    if (last > first && mem->maps[last - 1].end > end) {
        entries[count] = mem->maps[last - 1];
        entries[count++].start = end;
    }
    memmove(mem->maps + first + count, mem->maps + last,
            (mem->count - last) * sizeof(*mem->maps));
    memcpy(mem->maps + first, entries, count * sizeof(*mem->maps));
    mem->count = first + count + mem->count - last;

    /* Keep neighboring mappings distinct for mremap's VMA operations. */
    cpu->runtime.user.fetch = (CachedPage){0};
    memset(cpu->runtime.user.data, 0, sizeof(cpu->runtime.user.data));
}

#ifdef TARGET_X86_64
static bool pkey_allocated(const LinuxUserMemory* mem, int pkey) {
    return pkey >= 0 && pkey < X86_PKEY_COUNT && pkey != mem->exec_only_pkey &&
           (mem->allocated_pkeys & (1U << pkey));
}

static void set_pkey_rights(CPUState* cpu, unsigned pkey, unsigned rights) {
    unsigned shift = 2 * pkey;
    x86_write_pkru(cpu, (cpu_env(cpu)->pkru & ~(3U << shift)) | (rights << shift));
}

int linux_user_pkey_alloc(CPUState* cpu, uint64_t flags, uint64_t rights) {
    LinuxUserMemory* mem = cpu->runtime.user.memory;
    if (flags || (rights & ~(uint64_t)(X86_PKRU_AD | X86_PKRU_WD))) {
        return -EINVAL;
    }
    unsigned available = ~mem->allocated_pkeys & ((1U << X86_PKEY_COUNT) - 1);
    if (!(cpu_env(cpu)->cr[4] & X86_CR4_PKE) || !available) {
        return -ENOSPC;
    }
    unsigned pkey = ctz32(available);
    mem->allocated_pkeys |= 1U << pkey;
    set_pkey_rights(cpu, pkey, rights);
    return pkey;
}

int linux_user_pkey_free(CPUState* cpu, int pkey) {
    LinuxUserMemory* mem = cpu->runtime.user.memory;
    if (!pkey_allocated(mem, pkey)) {
        return -EINVAL;
    }
    mem->allocated_pkeys &= ~(1U << pkey);
    return 0;
}

static int execute_only_pkey(CPUState* cpu, unsigned prot) {
    if (prot != PROT_EXEC || !(cpu_env(cpu)->cr[4] & X86_CR4_PKE)) {
        return -1;
    }
    LinuxUserMemory* mem = cpu->runtime.user.memory;
    if (mem->exec_only_pkey < 0) {
        unsigned available = ~(mem->allocated_pkeys | 1U) & ((1U << X86_PKEY_COUNT) - 1);
        if (!available) {
            return -1;
        }
        mem->exec_only_pkey = ctz32(available);
        mem->allocated_pkeys |= 1U << mem->exec_only_pkey;
    }
    if (!(cpu_env(cpu)->pkru & (1U << (2 * mem->exec_only_pkey)))) {
        set_pkey_rights(cpu, mem->exec_only_pkey, X86_PKRU_AD);
    }
    return mem->exec_only_pkey;
}
#endif

static uint64_t round_length(const LinuxUserMemory* mem, uint64_t size) {
    if (size > mem->limit - (mem->page_size - 1)) {
        return 0;
    }
    return ROUND_UP(size, mem->page_size);
}

static bool valid_range(const LinuxUserMemory* mem, uint64_t addr, uint64_t size) {
    return addr >= mem->page_size && addr < mem->limit &&
           !(addr & (mem->page_size - 1)) && size && size <= mem->limit - addr;
}

static bool range_empty(const LinuxUserMemory* mem, uint64_t start, uint64_t end) {
    size_t i = mapping_at(mem, start);
    return i == mem->count || mem->maps[i].start >= end;
}

static uint64_t find_gap(const LinuxUserMemory* mem, uint64_t start, uint64_t size) {
    size_t i = mapping_at(mem, start);
    for (; i < mem->count; i++) {
        UserMapping map = mem->maps[i];
        if (map.start >= start && size <= map.start - start) {
            return start;
        }
        start = map.end;
    }
    return size <= mem->limit - start ? start : 0;
}

static uint64_t available_address(const LinuxUserMemory* mem, uint64_t hint, uint64_t size) {
    const uint64_t default_start = UINT64_C(1) << 30;
    uint64_t start = hint ? ROUND_DOWN(hint, mem->page_size) : default_start;
    if (start >= mem->page_size && start < mem->limit) {
        uint64_t addr = find_gap(mem, start, size);
        if (addr) {
            return addr;
        }
    }
    return find_gap(mem, mem->page_size, size);
}

/*
 * Change only gaps between registered mappings. For a fixed mapping on a
 * 64-bit guest, first reserve the gaps without replacing any host mappings.
 * Release exactly those reservations if acquisition or the fixed call fails.
 */
static int change_gaps(LinuxUserMemory* mem, uint64_t start, uint64_t end, bool reserve) {
    uint64_t pos = start;
    for (size_t i = mapping_at(mem, pos); pos < end; i++) {
        uint64_t next = i < mem->count ? MIN(end, mem->maps[i].start) : end;
        if (pos < next) {
            void* host = guest_to_host(mem, pos);
            if (reserve) {
                void* mapped = mmap(host, next - pos, PROT_NONE,
                                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE,
                                    -1, 0);
                if (mapped != host) {
                    int status = mapped == MAP_FAILED ? -errno : -EEXIST;
                    if (mapped != MAP_FAILED) {
                        munmap(mapped, next - pos);
                    }
                    change_gaps(mem, start, pos, false);
                    return status;
                }
            } else {
                munmap(host, next - pos);
            }
        }
        pos = i < mem->count ? mem->maps[i].end : end;
    }
    return 0;
}

static int host_prot(unsigned prot) {
    /* The interpreter reads the bytes of guest instructions. */
    return (prot & GUEST_PROT) | ((prot & PROT_EXEC) ? PROT_READ : 0);
}

static bool fits_abi32(uint64_t addr, uint64_t size) {
    const uint64_t limit = UINT64_C(1) << 32;
    return addr < limit && size <= limit - addr;
}

/* A long-mode process can use the i386 entry point for mappings below 4 GiB. */
static uint64_t reserve_compat_address(const LinuxUserMemory* mem, uint64_t hint, uint64_t size) {
    const uint64_t limit = UINT64_C(1) << 32;
    uint64_t first = hint ? ROUND_DOWN(hint, mem->page_size) : UINT64_C(1) << 30;
    uint64_t start = first >= mem->page_size && fits_abi32(first, size)
                         ? first
                         : mem->page_size;
    for (uint64_t addr = start; fits_abi32(addr, size); addr += mem->page_size) {
        addr = find_gap(mem, addr, size);
        if (!addr || !fits_abi32(addr, size)) {
            break;
        }
        void* host = guest_to_host(mem, addr);
        void* mapped = mmap(host, size, PROT_NONE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE,
                            -1, 0);
        if (mapped == host) {
            return addr;
        }
        if (mapped != MAP_FAILED) {
            munmap(mapped, size);
            break;
        }
        if (errno != EEXIST && errno != EPERM) {
            break;
        }
    }
    /* Retry below the preferred address if a large allocation filled the upper window. */
    if (start != mem->page_size && start < limit) {
        return reserve_compat_address(mem, mem->page_size, size);
    }
    return 0;
}

static int64_t map_memory(CPUState* cpu, uint64_t addr, uint64_t size,
                          unsigned prot, unsigned flags, int fd, uint64_t offset, bool abi32) {
    LinuxUserMemory* mem = cpu->runtime.user.memory;
    bool exclusive = flags & MAP_FIXED_NOREPLACE;
    bool fixed = flags & (MAP_FIXED | MAP_FIXED_NOREPLACE);
    size = round_length(mem, size);
    if (!size || (offset & (mem->page_size - 1)) ||
        offset > INT64_MAX || (flags & MAP_HUGETLB)) {
        return -EINVAL;
    }
    if (abi32 && !fits_abi32(fixed ? addr : 0, size)) {
        return -ENOMEM;
    }
    if (fixed && !valid_range(mem, addr, size)) {
        return -EINVAL;
    }
    if (!prepare_update(mem)) {
        return -ENOMEM;
    }
    /* Any guest stack growth must be represented in the guest mapping table. */
    flags &= ~(MAP_FIXED_NOREPLACE | MAP_FIXED | MAP_GROWSDOWN);
    if (!fixed && mem->guest_base) {
        addr = available_address(mem, addr, size);
        if (!addr) {
            return -ENOMEM;
        }
    }
    bool reserved = !fixed && abi32 && !mem->guest_base;
    if (reserved) {
        addr = reserve_compat_address(mem, addr, size);
        if (!addr) {
            return -ENOMEM;
        }
    }
    bool placed = fixed || mem->guest_base || reserved;
    if (exclusive && !range_empty(mem, addr, addr + size)) {
        return -EEXIST;
    }
    if (fixed && !mem->guest_base) {
        int status = change_gaps(mem, addr, addr + size, true);
        if (status) {
            return status == -EEXIST && !exclusive ? -ENOMEM : status;
        }
    }
    void* host = mmap(guest_to_host(mem, addr), size, host_prot(prot),
                      flags | (placed ? MAP_FIXED : 0), fd, offset);
    if (host == MAP_FAILED) {
        int status = -errno;
        if (reserved) {
            munmap(guest_to_host(mem, addr), size);
        } else if (fixed && !mem->guest_base) {
            change_gaps(mem, addr, addr + size, false);
        }
        return status;
    }
    addr = (uintptr_t)host - mem->guest_base;
    if (!valid_range(mem, addr, size)) {
        munmap(host, size);
        return -ENOMEM;
    }
    unsigned pkey = 0;
#ifdef TARGET_X86_64
    int exec_key = execute_only_pkey(cpu, prot);
    if (exec_key >= 0) {
        pkey = exec_key;
    }
#endif
    update_mapping(cpu, addr, addr + size, prot, pkey);
    return addr;
}

static unsigned guest_mmap_prot(const CPUState* cpu) {
#ifdef TARGET_AARCH64
    if (cpu_isar_feature(aa64_bti, cpu_env(cpu))) {
        return GUEST_PROT | LINUX_USER_PROT_BTI;
    }
#endif
    return GUEST_PROT;
}

int64_t linux_user_mmap_abi(CPUState* cpu, uint64_t addr, uint64_t size,
                            unsigned prot, unsigned flags, int fd, uint64_t offset, bool abi32) {
    if (prot & ~guest_mmap_prot(cpu)) {
        return -EINVAL;
    }
    return map_memory(cpu, addr, size, prot, flags, fd, offset, abi32);
}

#if defined(TARGET_X86_64) || defined(TARGET_RISCV64) || defined(TARGET_AARCH64)
int64_t linux_user_map_shadow_stack(CPUState* cpu, uint64_t addr, uint64_t size, unsigned flags) {
    LinuxUserMemory* mem = cpu->runtime.user.memory;
#ifdef TARGET_X86_64
    const uint64_t minimum = UINT64_C(1) << 32;
    const uint64_t limit = mem->limit;
    const unsigned allowed_flags = 1;
    bool supported = x86_has(cpu_env(cpu), X86_FEAT_CET_SHSTK);
#elif defined(TARGET_AARCH64)
    const uint64_t minimum = mem->page_size, limit = mem->limit;
    const unsigned allowed_flags = 3;
    bool supported = cpu_isar_feature(aa64_gcs, cpu_env(cpu));
#else
    const uint64_t minimum = mem->page_size, limit = mem->limit;
    const unsigned allowed_flags = 1;
    bool supported = riscv_cpu_cfg(cpu_env(cpu))->ext_zicfiss;
#endif
    if (!supported) {
        return -EOPNOTSUPP;
    }
    if (flags & ~allowed_flags) {
        return -EINVAL;
    }
#ifdef TARGET_AARCH64
    if ((addr & (mem->page_size - 1)) || (size & 7) || size == 8) {
        return -EINVAL;
    }
#endif
    if ((flags & 1) && size < 8) {
        return -ENOSPC;
    }
    if (addr && addr < minimum) {
        return -ERANGE;
    }
    uint64_t len = round_length(mem, size);
    if (!len) {
        return size ? -EOVERFLOW : -EINVAL;
    }
    if (addr >= limit || len > limit - MAX(addr, minimum)) {
        return -ENOMEM;
    }
    unsigned mmap_flags = MAP_PRIVATE | MAP_ANONYMOUS | (addr ? MAP_FIXED_NOREPLACE : 0);
    int64_t mapped = map_memory(cpu, addr ? addr : (minimum == mem->page_size ? 0 : minimum), len,
                                PROT_READ | PROT_WRITE | LINUX_USER_SHADOW_STACK,
                                mmap_flags, -1, 0, false);
    if (mapped < 0) {
        return mapped;
    }
    uint64_t base = mapped;
    if (base < minimum || base >= limit || len > limit - base) {
        linux_user_munmap(cpu, base, len);
        return -ENOMEM;
    }
    if (flags & 1) {
        if (size & 7) {
            linux_user_munmap(cpu, base, len);
            return -EINVAL;
        }
        uint64_t slot = base + size - 8, token = base + size;
#ifdef TARGET_X86_64
        token |= 1;
#elif defined(TARGET_AARCH64)
        slot -= flags & 2 ? 8 : 0;
        token = (slot & ~UINT64_C(4095)) | 1;
#endif
        stq_le_p(guest_to_host(mem, slot), token);
    }
    return mapped;
}

/* The stack allocated when enabling protection belongs to this thread.
 * Explicit map_shadow_stack calls do not change its bounds or pointer. */
int linux_user_alloc_shadow_stack(CPUState* cpu, uint64_t size, uint64_t* ssp) {
    LinuxUserMemory* mem = cpu->runtime.user.memory;
    int64_t base = linux_user_map_shadow_stack(cpu, 0, size, 0);
    if (base < 0) {
        return base;
    }
    mem->shadow_stack_base = base;
    mem->shadow_stack_size = size;
    *ssp = base + size;
    return 0;
}

int linux_user_free_shadow_stack(CPUState* cpu, uint64_t* ssp) {
    LinuxUserMemory* mem = cpu->runtime.user.memory;
    int status = linux_user_munmap(cpu, mem->shadow_stack_base, mem->shadow_stack_size);
    if (!status) {
        mem->shadow_stack_base = mem->shadow_stack_size = *ssp = 0;
    }
    return status;
}
#endif

int64_t linux_user_mmap(CPUState* cpu, uint64_t addr, uint64_t size,
                        unsigned prot, unsigned flags, int fd, uint64_t offset) {
    return linux_user_mmap_abi(cpu, addr, size, prot, flags, fd, offset, false);
}

static int reserve_range(const LinuxUserMemory* mem, uint64_t addr, uint64_t size) {
    void* host = mmap(guest_to_host(mem, addr), size, PROT_NONE,
                      MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return host == MAP_FAILED ? -errno : 0;
}

static void restore_reservation(const LinuxUserMemory* mem, uint64_t addr, uint64_t size) {
    int status = reserve_range(mem, addr, size);
    if (status) {
        fprintf(stderr, "could not restore guest address space reservation: %s\n",
                strerror(-status));
        exit(EXIT_FAILURE);
    }
}

int linux_user_munmap(CPUState* cpu, uint64_t addr, uint64_t size) {
    LinuxUserMemory* mem = cpu->runtime.user.memory;
    size = round_length(mem, size);
    if (!valid_range(mem, addr, size)) {
        return -EINVAL;
    }
    if (!prepare_update(mem)) {
        return -ENOMEM;
    }
    uint64_t end = addr + size;
    if (mem->guest_base) {
        int status = reserve_range(mem, addr, size);
        if (status) {
            return status;
        }
        update_mapping(cpu, addr, end, -1, 0);
    } else {
        size_t i;
        while ((i = mapping_at(mem, addr)) < mem->count && mem->maps[i].start < end) {
            uint64_t start = MAX(addr, mem->maps[i].start);
            uint64_t stop = MIN(end, mem->maps[i].end);
            if (munmap(guest_to_host(mem, start), stop - start) < 0) {
                return -errno;
            }
            update_mapping(cpu, start, stop, -1, 0);
            addr = stop;
        }
    }
    return 0;
}

static int protect_mapping(CPUState* cpu, uint64_t addr, uint64_t size, unsigned prot, int pkey) {
    LinuxUserMemory* mem = cpu->runtime.user.memory;
    if ((prot & ~guest_mmap_prot(cpu)) || (addr & (mem->page_size - 1))) {
        return -EINVAL;
    }
    if (!size) {
        return 0;
    }
#ifdef TARGET_X86_64
    if (pkey != -1 && !pkey_allocated(mem, pkey)) {
        return -EINVAL;
    }
#endif
    size = round_length(mem, size);
    if (!valid_range(mem, addr, size) || !linux_user_host(cpu, addr, size, 0) ||
        !prepare_update(mem)) {
        return -ENOMEM;
    }
    if (mprotect(guest_to_host(mem, addr), size, host_prot(prot)) < 0) {
        /* A host mprotect spanning multiple VMAs may partially succeed. */
        int status = -errno;
        uint64_t end = addr + size;
        for (size_t i = mapping_at(mem, addr); i < mem->count && mem->maps[i].start < end; i++) {
            UserMapping map = mem->maps[i];
            uint64_t start = MAX(addr, map.start);
            mprotect(guest_to_host(mem, start), MIN(end, map.end) - start, host_prot(map.prot));
        }
        return status;
    }
    uint64_t end = addr + size;
#ifdef TARGET_X86_64
    if (pkey == -1) {
        pkey = execute_only_pkey(cpu, prot);
    }
#endif
    while (addr < end) {
        UserMapping map = mem->maps[mapping_at(mem, addr)];
        uint64_t stop = MIN(end, map.end);
        unsigned key = pkey >= 0 ? (unsigned)pkey : map.pkey;
        unsigned applied = prot;
#ifdef TARGET_X86_64
        if (pkey < 0 && prot != PROT_EXEC && map.prot == PROT_EXEC &&
            (int)map.pkey == mem->exec_only_pkey) {
            key = 0;
        }
#endif
#if defined(TARGET_X86_64) || defined(TARGET_RISCV64) || defined(TARGET_AARCH64)
        applied |= map.prot & LINUX_USER_SHADOW_STACK;
#endif
        update_mapping(cpu, addr, stop, applied, key);
        addr = stop;
    }
    return 0;
}

int linux_user_mprotect(CPUState* cpu, uint64_t addr, uint64_t size, unsigned prot) {
    return protect_mapping(cpu, addr, size, prot, -1);
}

#ifdef TARGET_X86_64
int linux_user_pkey_mprotect(CPUState* cpu, uint64_t addr, uint64_t size, unsigned prot, int pkey) {
    return protect_mapping(cpu, addr, size, prot, pkey);
}
#endif

static int64_t move_mappings(CPUState* cpu, uint64_t addr, uint64_t size,
                             unsigned flags, uint64_t destination) {
    LinuxUserMemory* mem = cpu->runtime.user.memory;
    if (!valid_range(mem, destination, size) ||
        (addr < destination + size && destination < addr + size)) {
        return -EINVAL;
    }
    uint64_t end = addr + size;
    uint64_t pos = addr;
    size_t i;
    while ((i = mapping_at(mem, pos)) < mem->count && mem->maps[i].start < end) {
        uint64_t start = MAX(pos, mem->maps[i].start);
        uint64_t stop = MIN(end, mem->maps[i].end);
        int64_t status = linux_user_mremap(cpu, start, stop - start, stop - start,
                                           flags, destination + (start - addr), false);
        if (status < 0) {
            return status;
        }
        pos = stop;
    }
    return destination;
}

int64_t linux_user_mremap(CPUState* cpu, uint64_t addr, uint64_t old_size,
                          uint64_t new_size, unsigned flags, uint64_t new_addr, bool abi32) {
    LinuxUserMemory* mem = cpu->runtime.user.memory;
    uint64_t old_len = round_length(mem, old_size);
    uint64_t size = round_length(mem, new_size);
    const unsigned allowed = MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP;
    bool fixed = flags & MREMAP_FIXED;
    bool may_move = flags & MREMAP_MAYMOVE;
    bool keep_old = !old_size || (flags & MREMAP_DONTUNMAP);
    uint64_t source_len = old_size ? old_len : size;
    if ((flags & ~allowed) || ((fixed || keep_old) && !may_move) ||
        !valid_range(mem, addr, source_len) || !size ||
        (abi32 && (!fits_abi32(addr, source_len) ||
                   !fits_abi32(fixed ? new_addr : may_move ? 0
                                                           : addr,
                               size)))) {
        return -EINVAL;
    }
    size_t i = mapping_at(mem, addr);
    if (i == mem->count || mem->maps[i].start > addr) {
        return -ENOMEM;
    }
    if (source_len > mem->maps[i].end - addr) {
        /* Update ownership after each move, including if a later move fails. */
        return fixed && old_len == size
                   ? move_mappings(cpu, addr, size, flags, new_addr)
                   : -ENOMEM;
    }
    if (!prepare_update(mem)) {
        return -ENOMEM;
    }
    unsigned prot = mem->maps[i].prot;
    unsigned pkey = mem->maps[i].pkey;
    bool reserved = false;
    if (!fixed && (mem->guest_base || abi32) && may_move && (size > old_len || keep_old)) {
        reserved = !mem->guest_base;
        new_addr = reserved ? reserve_compat_address(mem, 0, size) : available_address(mem, 0, size);
        if (!new_addr) {
            return -ENOMEM;
        }
        fixed = true;
    }
    bool grow = !fixed && mem->guest_base && size > old_len;
    if (fixed) {
        if (!valid_range(mem, new_addr, size) ||
            (addr < new_addr + size && new_addr < addr + source_len)) {
            return -EINVAL;
        }
        if (!mem->guest_base && !reserved && change_gaps(mem, new_addr, new_addr + size, true)) {
            return -ENOMEM;
        }
    } else if (grow) {
        if (!valid_range(mem, addr, size) ||
            !range_empty(mem, addr + old_len, addr + size)) {
            return -ENOMEM;
        }
        if (munmap(guest_to_host(mem, addr + old_len), size - old_len) < 0) {
            return -errno;
        }
    }
    unsigned host_flags = fixed ? flags | MREMAP_FIXED : flags;
    if ((mem->guest_base || abi32) && !fixed) {
        host_flags &= ~MREMAP_MAYMOVE;
    }
    void* host = mremap(guest_to_host(mem, addr), old_len, size, host_flags,
                        guest_to_host(mem, new_addr));
    if (host == MAP_FAILED) {
        int status = -errno;
        if (reserved) {
            munmap(guest_to_host(mem, new_addr), size);
        } else if (fixed && !mem->guest_base) {
            change_gaps(mem, new_addr, new_addr + size, false);
        } else if (grow) {
            restore_reservation(mem, addr + old_len, size - old_len);
        }
        return status;
    }

    new_addr = (uintptr_t)host - mem->guest_base;
    if (!keep_old) {
        if (mem->guest_base) {
            if (new_addr != addr) {
                restore_reservation(mem, addr, old_len);
            } else if (size < old_len) {
                restore_reservation(mem, addr + size, old_len - size);
            }
        }
        update_mapping(cpu, addr, addr + old_len, -1, 0);
    }
    update_mapping(cpu, new_addr, new_addr + size, prot, pkey);
    return new_addr;
}

uint64_t linux_user_brk(CPUState* cpu, uint64_t requested) {
    LinuxUserMemory* mem = cpu->runtime.user.memory;
    if (requested < cpu->runtime.user.brk_min || requested > mem->limit - (mem->page_size - 1)) {
        return cpu->runtime.user.brk;
    }
    uint64_t start = ROUND_UP(cpu->runtime.user.brk, mem->page_size);
    uint64_t end = ROUND_UP(requested, mem->page_size);
    if (end > start) {
        if (linux_user_mmap(cpu, start, end - start, PROT_READ | PROT_WRITE,
                            MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) < 0) {
            return cpu->runtime.user.brk;
        }
    } else if (end < start && linux_user_munmap(cpu, end, start - end)) {
        return cpu->runtime.user.brk;
    }
    cpu->runtime.user.brk = requested;
    return requested;
}
