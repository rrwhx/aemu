#include "qemu/osdep.h"
#include "exec/plugin.h"
#include "qemu/emu-utils.h"
#include "qemu/bswap.h"
#include "exec/interp-memory.h"
#ifdef CONFIG_USER_ONLY
#include "linux-user/interp.h"
#include "linux-user/mmap.h"
#include "linux-user/uaccess.h"
#include <sys/mman.h>
#else
#include "hw/core/machine.h"
#endif

static inline bool crosses_page(uint64_t addr, unsigned size) {
    return size > exec_page_remaining(addr);
}

static inline void account_access(CPUState* cpu, bool store, bool crossing) {
#ifdef CONFIG_STAT
    uint64_t* counts = cpu->runtime.insn_counters[STAT_PRIVILEGE(cpu_env(cpu))];
    counts[store ? COUNTER_INST_STORE : COUNTER_INST_LOAD]++;
    if (unlikely(crossing)) {
        counts[store ? COUNTER_INST_CROSS_PAGE_STORE : COUNTER_INST_CROSS_PAGE_LOAD]++;
    }
#endif
}

static inline void note_store(CPUState* cpu, InterpDataAddress addr, unsigned size) {
#ifdef TARGET_RISCV64
    if (unlikely(cpu_env(cpu)->load_res != UINT64_MAX)) {
        invalidate_reservation(cpu_env(cpu), addr.physical, size);
    }
#endif
}

#ifdef CONFIG_USER_ONLY
/* Keep range lookup and fault delivery out of the instruction replay loop. */
CodeMapping __attribute__((noinline)) interp_resolve_code(CPUState* cpu, uint64_t pc, unsigned size) {
    const uint8_t* host = linux_user_lookup(cpu, pc, size ? size : exec_page_remaining(pc), PROT_EXEC);
    if (size && !host) {
        linux_user_memory_fault(cpu, pc, size, PROT_EXEC);
    }
    /* Flat cores validate each access and never populate the page cache. */
    return (CodeMapping){host, host && cpu->runtime.user.memory};
}

static inline InterpDataAddress user_address(CPUState* cpu, uint64_t addr, unsigned size,
                                             MMUAccessType access, bool in_page) {
    addr = linux_user_untag_address(cpu, addr);
    unsigned prot = access == MMU_DATA_STORE ? PROT_WRITE : access == MMU_INST_FETCH ? PROT_EXEC
                                                                                     : PROT_READ;
    return (InterpDataAddress){
        .host = in_page ? linux_user_access_in_page(cpu, addr, size, prot) : linux_user_access(cpu, addr, size, prot),
        .physical = addr,
    };
}
#else
typedef struct MemoryChunk {
    uint8_t* host;
    uint64_t physical;
    unsigned size;
} MemoryChunk;

uint8_t* interp_phys_ptr(CPUState* cpu, uint64_t addr, uint64_t size, bool write) {
    return machine_memory_ptr(interp_cpu_machine(cpu), addr, size, write);
}

/* Some walkers validate one access at a time. Only combine checks for the
 * same backing: a ROM page can have a direct read pointer but no write pointer. */
InterpDataAddress interp_cache_access(CPUState* cpu, uint64_t va, uint64_t pa, MMUAccessType access) {
    SoftTLB* tlb = &cpu->runtime.tlb;
    uint64_t base = pa & ~EXEC_PAGE_OFFSET_MASK;
    InterpDataAddress page = {
        .physical = base,
        .host = interp_phys_ptr(cpu, base, EXEC_PAGE_SIZE, access == MMU_DATA_STORE),
    };
    SoftTLBEntry* entry = soft_tlb_entry(tlb, va);
    unsigned permissions = 1u << access;
    if (soft_tlb_matches(tlb, entry, va) &&
        entry->page.physical == base && entry->page.host == page.host) {
        permissions |= entry->permissions;
    }
    qemu_log_mask(CPU_LOG_MMU, "mmu pc=0x%" PRIx64 " va=0x%" PRIx64 " pa=0x%" PRIx64 " access=%u permissions=0x%x\n",
                  interp_current_pc(cpu), va, pa, access, permissions);
    soft_tlb_install(tlb, va, page, permissions);
    return page;
}

CodeMapping interp_resolve_code(CPUState* cpu, uint64_t va, unsigned size, unsigned context) {
    InterpDataAddress page = interp_lookup_page(cpu, va, size, MMU_INST_FETCH, context);
    unsigned offset = va & EXEC_PAGE_OFFSET_MASK;
    if (page.host) {
        uint64_t base = va & ~EXEC_PAGE_OFFSET_MASK;
        cpu->runtime.tlb.code = (CachedPage){
            .tag = base | 1,
            .addend = (uintptr_t)page.host - (uintptr_t)base,
        };
        return (CodeMapping){page.host + offset, true};
    }
    uint64_t pa = page.physical + offset;
    const uint8_t* host = size ? interp_phys_ptr(cpu, pa, size, false) : NULL;
    if (size && !host) {
        if (machine_is_core(cpu->runtime.machine)) {
            interp_core_access_fault(cpu, AEMU_CORE_ADDRESS_PHYSICAL, pa);
        }
        interp_mmio_fault(cpu, va, pa, size, MMU_INST_FETCH);
    }
    return (CodeMapping){host, false};
}

/* Apply the same policy before probing a split transfer and issuing a
 * transaction. A differential reference has no external bus attached. */
static IoBus* mmio_bus(CPUState* cpu, uint64_t va, uint64_t pa, unsigned size,
                       MMUAccessType access) {
    MachineState* machine = interp_cpu_machine(cpu);
    if (machine_is_core(machine)) {
        interp_core_access_fault(cpu, AEMU_CORE_ADDRESS_PHYSICAL, pa);
    }
    if (access == MMU_INST_FETCH && !machine->mc->mmio.allow_fetch) {
        interp_mmio_fault(cpu, va, pa, size, access);
    }
    return machine->mode == MACHINE_MODE_DIFF ? NULL : &machine->io;
}

static uint64_t access_mmio(CPUState* cpu, uint64_t va, uint64_t pa, unsigned size,
                            MMUAccessType access, uint64_t value) {
    IoBus* bus = mmio_bus(cpu, va, pa, size, access);
    bool store = access == MMU_DATA_STORE;
    if (store) {
        note_store(cpu, (InterpDataAddress){.physical = pa}, size);
    }
    if (!bus) {
        return 0;
    }
    uint64_t result = 0;
    if (store) {
        INTERP_COUNT(cpu, mmio_writes);
    } else {
        INTERP_COUNT(cpu, mmio_reads);
    }
    IoResult status = store ? io_write(bus, IO_MMIO, pa, value, size)
                            : io_read(bus, IO_MMIO, pa, size, &result);
    if (status == IO_OK) {
        return result;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "mmio %s pc=0x%" PRIx64 " va=0x%" PRIx64 " pa=0x%" PRIx64 " size=%u %s\n", store ? "write" : "read",
                  interp_current_pc(cpu), va, pa, size,
                  status == IO_UNMAPPED ? "unmapped" : "access error");
    const BoardMmioPolicy* mmio = &interp_cpu_machine(cpu)->mc->mmio;
    return mmio->unassigned ? mmio->unassigned(pa, size, store)
                            : interp_mmio_fault(cpu, va, pa, size, access);
}

static unsigned prepare_device(CPUState* cpu, uint64_t va, uint64_t pa,
                               const uint8_t* data, unsigned size, MMUAccessType access) {
    const IoBus* bus = mmio_bus(cpu, va, pa, 1, access);
    if (!bus) {
        return 1;
    }

    unsigned limit = MIN(size, 8);
    bool store = access == MMU_DATA_STORE;
    for (unsigned width = 8; width; width >>= 1) {
        if (width <= limit && !(pa & (width - 1)) &&
            (store ? io_can_write(bus, IO_MMIO, pa, ldn_le_p(data, width), width)
                   : io_can_read(bus, IO_MMIO, pa, width))) {
            return width;
        }
    }
    if (!interp_cpu_machine(cpu)->mc->mmio.unassigned) {
        interp_mmio_fault(cpu, va, pa, 1, access);
    }
    return 1;
}

static MemoryChunk* prepare_chunks(CPUState* cpu, MemoryChunk* next, InterpDataAddress page,
                                   uint64_t va, const uint8_t* data, unsigned size,
                                   MMUAccessType access) {
    if (page.host) {
        *next++ = (MemoryChunk){.host = page.host, .physical = page.physical, .size = size};
        return next;
    }

    uint64_t pa = page.physical;
    while (size) {
        uint64_t available;
        uint8_t* host = address_space_lookup(&interp_cpu_machine(cpu)->address_space,
                                             pa, 1, access == MMU_DATA_STORE, &available);
        unsigned width = MIN(size, available);
        if (!host) {
            width = prepare_device(cpu, va, pa, data, width, access);
        }
        *next++ = (MemoryChunk){.host = host, .physical = pa, .size = width};
        pa += width;
        va += width;
        data += width;
        size -= width;
    }
    return next;
}

static void transfer_ram(CPUState* cpu, void* buffer, InterpDataAddress addr,
                         unsigned size, MMUAccessType access) {
    if (access == MMU_DATA_STORE) {
        note_store(cpu, addr, size);
        memcpy(addr.host, buffer, size);
    } else {
        memcpy(buffer, addr.host, size);
    }
}

static void __attribute__((noinline)) transfer_split(CPUState* cpu, uint64_t va, uint8_t* data,
                                                     unsigned size, unsigned first_size,
                                                     InterpDataAddress first, MMUAccessType access) {
    MemoryChunk chunks[INTERP_MAX_ACCESS_SIZE];
    MemoryChunk* end = chunks;
    unsigned second_size = size - first_size;
    InterpDataAddress second;

    if (second_size) {
        second = interp_data_address(cpu, va + first_size, second_size, access);
    }
    end = prepare_chunks(cpu, end, first, va, data, first_size, access);
    if (second_size) {
        end = prepare_chunks(cpu, end, second, va + first_size, data + first_size,
                             second_size, access);
    }

    /* Translation and device access checks are complete. Deliver bytes in
     * address order using the widths supported by the backing memory. */
    for (const MemoryChunk* chunk = chunks; chunk < end; chunk++) {
        unsigned width = chunk->size;
        if (chunk->host) {
            transfer_ram(cpu, data, (InterpDataAddress){.host = chunk->host, .physical = chunk->physical},
                         width, access);
        } else if (access == MMU_DATA_STORE) {
            access_mmio(cpu, va, chunk->physical, width, access, ldn_le_p(data, width));
        } else {
            uint64_t value = access_mmio(cpu, va, chunk->physical, width, access, 0);
            stn_le_p(data, width, value);
        }
        data += width;
        va += width;
    }
}

static void transfer_data(CPUState* cpu, uint64_t va, void* data, unsigned size,
                          MMUAccessType access) {
    unsigned first_size = MIN(size, exec_page_remaining(va));
    InterpDataAddress first = interp_data_address(cpu, va, first_size, access);
    if (first_size == size && first.host) {
        transfer_ram(cpu, data, first, size, access);
        return;
    }
    transfer_split(cpu, va, data, size, first_size, first, access);
}
#endif

#ifdef TARGET_RISCV64
bool interp_probe_ram_read(CPUState* cpu, uint64_t addr, unsigned size) {
    if (!size || size - 1 > UINT64_MAX - addr) {
        return false;
    }
#ifdef CONFIG_USER_ONLY
    return riscv_linux_probe_read(cpu_env(cpu), addr, size);
#else
    while (size) {
        unsigned chunk = MIN(size, exec_page_remaining(addr));
        hwaddr pa;
        if (!riscv_probe_read_pa(cpu, addr, chunk, &pa, false) ||
            !interp_phys_ptr(cpu, pa, chunk, false)) {
            return false;
        }
        addr += chunk;
        size -= chunk;
    }
    return true;
#endif
}
#endif

void interp_load_bytes(CPUState* cpu, uint64_t addr, void* data, unsigned size,
                       MMUAccessType access) {
    assert(size > 0 && size <= INTERP_MAX_ACCESS_SIZE);
    if (access == MMU_DATA_LOAD) {
        account_access(cpu, false, crosses_page(addr, size));
    }
#ifdef CONFIG_USER_ONLY
    memcpy(data, user_address(cpu, addr, size, access, false).host, size);
#else
    transfer_data(cpu, addr, data, size, access);
#endif
#ifdef CONFIG_PLUGIN
    if (access == MMU_DATA_LOAD) {
        interp_plugin_memory(addr, data, size, false);
    }
#endif
}

void interp_store_bytes(CPUState* cpu, uint64_t addr, const void* data, unsigned size) {
    assert(size > 0 && size <= INTERP_MAX_ACCESS_SIZE);
    account_access(cpu, true, crosses_page(addr, size));
#ifdef CONFIG_USER_ONLY
    InterpDataAddress dst = user_address(cpu, addr, size, MMU_DATA_STORE, false);
    note_store(cpu, dst, size);
    memcpy(dst.host, data, size);
#else
    transfer_data(cpu, addr, (void*)data, size, MMU_DATA_STORE);
#endif
    interp_plugin_memory(addr, data, size, true);
}

void interp_load_words(CPUState* cpu, uint64_t addr, uint64_t* words, unsigned size) {
    uint64_t data[INTERP_MAX_ACCESS_SIZE / sizeof(uint64_t)] = {0};
    interp_load_bytes(cpu, addr, data, size, MMU_DATA_LOAD);
    for (unsigned i = 0; i < DIV_ROUND_UP(size, sizeof(uint64_t)); i++) {
        words[i] = le64_to_cpu(data[i]);
    }
}

void interp_store_words(CPUState* cpu, uint64_t addr, const uint64_t* words, unsigned size) {
    uint64_t data[INTERP_MAX_ACCESS_SIZE / sizeof(uint64_t)];
    assert(size > 0 && size <= INTERP_MAX_ACCESS_SIZE);
    for (unsigned i = 0; i < DIV_ROUND_UP(size, sizeof(uint64_t)); i++) {
        data[i] = cpu_to_le64(words[i]);
    }
    interp_store_bytes(cpu, addr, data, size);
}

static uint64_t __attribute__((cold, noinline))
access_scalar_bytes(CPUState* cpu, uint64_t va, unsigned size, MMUAccessType access,
                    uint64_t value) {
    if (access == MMU_DATA_STORE) {
        uint64_t bytes = cpu_to_le64(value);
        interp_store_bytes(cpu, va, &bytes, size);
        return 0;
    }
    uint64_t bytes = 0;
    interp_load_bytes(cpu, va, &bytes, size, access);
    return le64_to_cpu(bytes);
}

static inline uint64_t access_translated(CPUState* cpu, uint64_t va, InterpDataAddress addr,
                                         unsigned size, MMUAccessType access, uint64_t value) {
#ifndef CONFIG_USER_ONLY
    if (unlikely(!addr.host)) {
        uint64_t mask = UINT64_MAX >> (64 - 8 * size);
        return access_mmio(cpu, va, addr.physical, size, access, value & mask) & mask;
    }
#endif
    if (access == MMU_DATA_STORE) {
        note_store(cpu, addr, size);
        stn_le_p(addr.host, size, value);
        return 0;
    }
    return ldn_le_p(addr.host, size);
}

#ifndef CONFIG_USER_ONLY
uint64_t interp_access_physical(CPUState* cpu, uint64_t va, uint64_t pa, unsigned size,
                                MMUAccessType access, uint64_t value) {
    InterpDataAddress addr = {.physical = pa, .host = interp_phys_ptr(cpu, pa, size, access == MMU_DATA_STORE)};
    return access_translated(cpu, va, addr, size, access, value);
}

/* Finish an in-page access without a direct RAM mapping. A cached
 * translation may still describe a subpage region or MMIO. */
static uint64_t __attribute__((noinline))
access_scalar_slow(CPUState* cpu, uint64_t va, unsigned size, MMUAccessType access,
                   uint64_t value, const InterpDataAddress* cached, unsigned context) {
    InterpDataAddress page = cached ? *cached : interp_page_miss(cpu, va, size, access, context);
    InterpDataAddress addr = interp_page_address(cpu, page, va, size, access);
    return access_translated(cpu, va, addr, size, access, value);
}
#endif

static inline QEMU_ALWAYS_INLINE uint64_t
access_in_page(CPUState* cpu, uint64_t va, unsigned size, MMUAccessType access, uint64_t value) {
#ifdef CONFIG_USER_ONLY
    InterpDataAddress addr = user_address(cpu, va, size, access, true);
#else
    unsigned context = interp_mmu_context(cpu, access);
    const InterpDataAddress* page = interp_cached_page(cpu, va, access, context);
    if (unlikely(!page || !page->host)) {
        return access_scalar_slow(cpu, va, size, access, value, page, context);
    }
    InterpDataAddress addr = interp_page_address(cpu, *page, va, size, access);
#endif
    return access_translated(cpu, va, addr, size, access, value);
}

static inline QEMU_ALWAYS_INLINE uint64_t
access_scalar(CPUState* cpu, uint64_t va, unsigned size, MMUAccessType access,
              bool crossing, uint64_t value) {
    assert(size > 0 && size <= sizeof(value));
    if (unlikely(crossing || (size & (size - 1)))) {
        return access_scalar_bytes(cpu, va, size, access, value);
    }
    if (access != MMU_INST_FETCH) {
        account_access(cpu, access == MMU_DATA_STORE, false);
    }
    uint64_t result = access_in_page(cpu, va, size, access, value);
#ifdef CONFIG_PLUGIN
    if (access != MMU_INST_FETCH) {
        bool store = access == MMU_DATA_STORE;
        interp_plugin_value(va, store ? value : result, size, store);
    }
#endif
    return result;
}

/* Keep one access policy for dynamic and fixed widths. Constant sizes
 * eliminate the width dispatch and the byte-access page boundary test. */
#define DEFINE_SCALAR_ACCESS(bits)                                    \
    uint64_t cpu_ld##bits(CPUState* cpu, uint64_t addr) {             \
        return access_scalar(cpu, addr, bits / 8, MMU_DATA_LOAD,      \
                             crosses_page(addr, bits / 8), 0);        \
    }                                                                 \
    void cpu_st##bits(CPUState* cpu, uint64_t addr, uint64_t value) { \
        access_scalar(cpu, addr, bits / 8, MMU_DATA_STORE,            \
                      crosses_page(addr, bits / 8), value);           \
    }

DEFINE_SCALAR_ACCESS(8)
DEFINE_SCALAR_ACCESS(16)
DEFINE_SCALAR_ACCESS(32)
DEFINE_SCALAR_ACCESS(64)
#undef DEFINE_SCALAR_ACCESS

uint64_t cpu_ld_size(CPUState* cpu, uint64_t addr, unsigned size) {
    bool crossing = crosses_page(addr, size);
    return access_scalar(cpu, addr, size, MMU_DATA_LOAD, crossing, 0);
}

void cpu_st_size(CPUState* cpu, uint64_t addr, unsigned size, uint64_t value) {
    bool crossing = crosses_page(addr, size);
    access_scalar(cpu, addr, size, MMU_DATA_STORE, crossing, value);
}

#if defined(TARGET_AARCH64) || defined(TARGET_LOONGARCH64)
InterpWord interp_fetch_word(CPUState* cpu, uint64_t pc) {
    /* An aligned instruction fits in a single page. Never speculate a
     * second page or perform a data read from an MMIO device. */
    _Static_assert(TARGET_INSN_ALIGNMENT == sizeof(uint32_t), "unaligned instruction fetch");
    const uint8_t* host = interp_fetch_mapping(cpu, pc, sizeof(uint32_t)).host;
    return (InterpWord){ldl_le_p(host), sizeof(uint32_t)};
}
#endif

uint64_t cpu_fetch(CPUState* cpu, uint64_t addr, unsigned size) {
    return access_scalar(cpu, addr, size, MMU_INST_FETCH, crosses_page(addr, size), 0);
}
