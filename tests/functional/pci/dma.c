/* Guest physical RAM spans and device access control. */
#include "hw/core/dma.h"

#include <assert.h>
#include <string.h>

#define GPA UINT64_C(0x120000000)
enum { PAGE = 32 };

int main(void) {
    uint8_t ram[PAGE * 4] = {0}, buf[4];
    PhysicalAddressSpace space = {
        .backing = (char*)ram,
        .size = sizeof(ram),
        .region_count = 4,
        .regions = {
            {GPA, PAGE, 2 * PAGE, MEMORY_RAM},
            {GPA + PAGE, PAGE, 0, MEMORY_RAM},
            {GPA + 2 * PAGE, PAGE, PAGE, MEMORY_ROM},
            {GPA + 4 * PAGE, PAGE, 3 * PAGE, MEMORY_RAM_RESERVED},
        },
    };
    DMAAddressSpace as = {.memory = &space, .enabled = true};

    /* A copy can span consecutive guest regions with disjoint backing.
     * A borrowed pointer must stay within a single region. */
    assert(dma_map(&as, GPA, PAGE, DMA_RW) == ram + 2 * PAGE);
    assert(!dma_map(&as, GPA + PAGE - 1, 2, DMA_READ));
    assert(dma_write(&as, GPA + PAGE - 2, "abcd", 4));
    assert(!memcmp(ram + 3 * PAGE - 2, "ab", 2) && !memcmp(ram, "cd", 2));
    assert(dma_read(&as, GPA + PAGE - 2, buf, 4) && !memcmp(buf, "abcd", 4));

    /* A fault in a later region leaves the completed prefix intact. */
    uint64_t rom = GPA + 2 * PAGE;
    assert(!dma_map(&as, rom, 1, DMA_READ));
    assert(!dma_write(&as, rom - 2, "wxyz", 4));
    assert(!memcmp(ram + PAGE - 2, "wx", 2) && !ram[PAGE] && !ram[PAGE + 1]);
    memcpy(buf, "----", sizeof(buf));
    assert(!dma_read(&as, rom - 2, buf, 4) && !memcmp(buf, "wx--", 4));
    assert(!dma_read(&as, GPA + 3 * PAGE, buf, 1)); /* hole */
    assert(dma_map(&as, GPA + 4 * PAGE, PAGE, DMA_WRITE) == ram + 3 * PAGE);

    assert(!dma_map(&as, GPA, 0, DMA_READ));
    assert(!dma_map(&as, GPA, 1, 0));
    assert(!dma_map(&as, GPA, 1, DMA_RW | 4));
    assert(!dma_map(&as, UINT64_MAX - 1, 3, DMA_RW));
    assert(!dma_read(&as, UINT64_MAX, buf, 2));

    as.enabled = false;
    assert(!dma_map(&as, GPA, 1, DMA_RW));
    assert(!dma_read(&as, GPA, buf, 1));
    assert(!dma_write(&as, GPA, "x", 1) && !ram[2 * PAGE]);
    return 0;
}
