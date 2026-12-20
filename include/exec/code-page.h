#ifndef AEMU_EXEC_CODE_PAGE_H
#define AEMU_EXEC_CODE_PAGE_H

#include <stdbool.h>
#include <stdint.h>

enum { EXEC_PAGE_BITS = 12,
       EXEC_PAGE_SIZE = 1 << EXEC_PAGE_BITS };
#define EXEC_PAGE_OFFSET_MASK ((uint64_t)EXEC_PAGE_SIZE - 1)

static inline unsigned exec_page_remaining(uint64_t addr) {
    return EXEC_PAGE_SIZE - (addr & EXEC_PAGE_OFFSET_MASK);
}

/* Only whole, permission-checked pages can use direct host addressing.
 * The low tag bits hold permissions or a valid bit. Zero is invalid. */
typedef struct CachedPage {
    uint64_t tag;
    uintptr_t addend;
} CachedPage;

static inline uint8_t* cached_page_ptr(const CachedPage* page, uint64_t addr) {
    /* Integer arithmetic permits guest addresses above the host mapping. */
    return (uint8_t*)(page->addend + (uintptr_t)addr);
}

typedef struct CodeMapping {
    const uint8_t* host;
    bool whole_page;
} CodeMapping;

#endif
