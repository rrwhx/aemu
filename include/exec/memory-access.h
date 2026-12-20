#ifndef AEMU_MEMORY_ACCESS_H
#define AEMU_MEMORY_ACCESS_H

#include "exec/mmu-access.h"
#include "qemu/compiler.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct CPUState CPUState;

/* A single data access includes up to one 64-byte cache block. */
enum { INTERP_MAX_ACCESS_SIZE = 64 };

/* A fetched instruction contains only the bytes required by its encoding. */
typedef struct InterpWord {
    uint32_t bits;
    unsigned length;
} InterpWord;

InterpWord interp_fetch_word(CPUState* cpu, uint64_t pc);

uint64_t cpu_ld8(CPUState* cpu, uint64_t addr);
uint64_t cpu_ld16(CPUState* cpu, uint64_t addr);
uint64_t cpu_ld32(CPUState* cpu, uint64_t addr);
uint64_t cpu_ld64(CPUState* cpu, uint64_t addr);
void cpu_st8(CPUState* cpu, uint64_t addr, uint64_t value);
void cpu_st16(CPUState* cpu, uint64_t addr, uint64_t value);
void cpu_st32(CPUState* cpu, uint64_t addr, uint64_t value);
void cpu_st64(CPUState* cpu, uint64_t addr, uint64_t value);
uint64_t cpu_ld_size(CPUState* cpu, uint64_t addr, unsigned size);
void cpu_st_size(CPUState* cpu, uint64_t addr, unsigned size, uint64_t value);

/* Callers specify bytes. Only dispatch here when the compiler knows the width. */
static inline QEMU_ALWAYS_INLINE uint64_t cpu_ld(CPUState* cpu, uint64_t addr, unsigned size) {
    if (__builtin_constant_p(size)) {
        switch (size) {
        case 1:
            return cpu_ld8(cpu, addr);
        case 2:
            return cpu_ld16(cpu, addr);
        case 4:
            return cpu_ld32(cpu, addr);
        case 8:
            return cpu_ld64(cpu, addr);
        }
    }
    return cpu_ld_size(cpu, addr, size);
}

static inline QEMU_ALWAYS_INLINE void cpu_st(CPUState* cpu, uint64_t addr, unsigned size,
                                             uint64_t value) {
    if (__builtin_constant_p(size)) {
        switch (size) {
        case 1:
            cpu_st8(cpu, addr, value);
            return;
        case 2:
            cpu_st16(cpu, addr, value);
            return;
        case 4:
            cpu_st32(cpu, addr, value);
            return;
        case 8:
            cpu_st64(cpu, addr, value);
            return;
        }
    }
    cpu_st_size(cpu, addr, size, value);
}

/* Byte buffers are in guest memory order. Word buffers hold host integers. */
void interp_load_bytes(CPUState* cpu, uint64_t addr, void* data, unsigned size,
                       MMUAccessType access);
void interp_store_bytes(CPUState* cpu, uint64_t addr, const void* data, unsigned size);
void interp_load_words(CPUState* cpu, uint64_t addr, uint64_t* words, unsigned size);
void interp_store_words(CPUState* cpu, uint64_t addr, const uint64_t* words, unsigned size);

#ifdef TARGET_RISCV64
/* Stop at inaccessible memory or a device without performing a guest read. */
bool interp_probe_ram_read(CPUState* cpu, uint64_t addr, unsigned size);
#endif

#ifndef CONFIG_USER_ONLY
uint64_t interp_access_physical(CPUState* cpu, uint64_t va, uint64_t pa, unsigned size,
                                MMUAccessType access, uint64_t value);
uint64_t interp_mmio_fault(CPUState* cpu, uint64_t va, uint64_t pa, unsigned size,
                           MMUAccessType access);
#endif

#endif
