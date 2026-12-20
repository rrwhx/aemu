/* Private anonymous backing for RAM and device-local memory. */
#ifndef AEMU_ANON_MEMORY_H
#define AEMU_ANON_MEMORY_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

typedef struct AnonMemory {
    uint8_t* data;
    size_t size;
} AnonMemory;

static inline void* anon_map(size_t size, int prot) {
    void* p = mmap(NULL, size, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

static inline bool anon_memory_init(AnonMemory* mem, size_t size) {
    mem->data = anon_map(size, PROT_READ | PROT_WRITE);
    mem->size = mem->data ? size : 0;
    return mem->data != NULL;
}

static inline void anon_memory_destroy(AnonMemory* mem) {
    if (mem->data) {
        munmap(mem->data, mem->size);
        *mem = (AnonMemory){0};
    }
}

static inline uint8_t* anon_memory_span(const AnonMemory* mem, uint64_t addr, size_t bytes) {
    return addr < mem->size && bytes <= mem->size - addr ? mem->data + addr : NULL;
}

/* Only use on private anonymous memory. Discarding complete host pages
 * avoids populating zero pages. Partial pages may contain adjacent data. */
static inline void anon_zero(void* ptr, size_t bytes) {
    if (!bytes) {
        return;
    }
    size_t page = getpagesize();
    size_t head = -(uintptr_t)ptr & (page - 1);
    uint8_t* p = ptr;
    if (head >= bytes) {
        memset(p, 0, bytes);
        return;
    }
    memset(p, 0, head);
    p += head;
    bytes -= head;
    size_t whole = bytes & ~(page - 1);
    if (whole && !madvise(p, whole, MADV_DONTNEED)) {
        p += whole;
        bytes -= whole;
    }
    memset(p, 0, bytes);
}

static inline void anon_memory_reset(AnonMemory* mem) {
    anon_zero(mem->data, mem->size);
}

#endif
