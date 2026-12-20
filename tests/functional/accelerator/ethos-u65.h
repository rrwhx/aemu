#include "ethos-u65-kernels.h"

enum {
    NPU_ID = 0x00,
    NPU_STATUS = 0x04,
    NPU_CMD = 0x08,
    NPU_RESET = 0x0c,
    NPU_QBASE = 0x10,
    NPU_QREAD = 0x18,
    NPU_QSIZE = 0x20,
    NPU_PROT = 0x24,
    NPU_CONFIG = 0x28,
    NPU_BASEP = 0x80,
    NPU_PMCR = 0x180,
    NPU_PMCNTENSET = 0x184,
    NPU_PMCCNTR = 0x1a0,
    NPU_PMEVCNTR = 0x300,
    NPU_PMEVTYPER = 0x380,
};

static void npu_reset(void) {
    write32(ETHOS, NPU_RESET, 2); /* Non-secure, unprivileged. */
    CHECK(read32(ETHOS, NPU_STATUS) == 0);
    CHECK(read32(ETHOS, NPU_PROT) == 2);
}

static void npu_region(unsigned n, const void* data) {
    write64(ETHOS, NPU_BASEP + 8 * n, (uintptr_t)data);
}

static void npu_run(const uint32_t* words, uint32_t bytes, unsigned fault) {
    write64(ETHOS, NPU_QBASE, (uintptr_t)words);
    write32(ETHOS, NPU_QSIZE, bytes);
    write32(ETHOS, NPU_CMD, 1);
    unsigned status;
    for (unsigned i = 0; (status = read32(ETHOS, NPU_STATUS)) & 1; ++i) {
        CHECK(i < 1000000);
    }
    CHECK((status & 0x3f) == (2 | (fault ? fault : 0x20)));
    CHECK(irq_pending(ETHOS));
    if (!fault) {
        CHECK(read32(ETHOS, NPU_QREAD) == bytes);
        CHECK((status >> 16) == 0xffff); /* STOP mask */
    }
    write32(ETHOS, NPU_CMD, 0xffff0002); /* Clear history and IRQ. */
    CHECK(!(read32(ETHOS, NPU_STATUS) & 0xffff0002));
}

static void test_ethos_u65(void) {
    /* Read three alternate 16-byte rows and write them contiguously. */
    static const uint32_t dma[] = {
        0x02000130,
        0x00010131,
        0x00030132, /* 2D source, 1D destination, SIZE0 */
        0x4030,
        0,
        0x4031,
        0,
        0x4032,
        16, /* offsets and line length */
        0x4033,
        16,
        0x10,
        0x11,
        0xffff0000, /* SKIP0, START, WAIT, STOP */
    };
    static _Alignas(16) uint8_t a[80], b[64], sum[16], pool[16];
    CHECK(read32(ETHOS, NPU_ID) == 0x10066001);
    CHECK(read32(ETHOS, NPU_CONFIG) == 0x10003008);
    CHECK(!irq_pending(ETHOS));
    npu_reset();
    npu_run((const uint32_t*)WORMHOLE, 4, 4); /* QBASE at MMIO, bus fault */
    npu_reset();
    npu_run(dma, 16, 16); /* Truncated two-word SET_DMA0_SRC. */
    npu_reset();

    /* Count both the whole workload and the active MAC interval. */
    write32(ETHOS, NPU_PMEVTYPER, 0x30);
    write32(ETHOS, NPU_PMCNTENSET, 0x80000001);
    write32(ETHOS, NPU_PMCR, 1);
    for (unsigned i = 0; i < sizeof(a); ++i) {
        a[i] = 1 + i;
    }
    npu_region(0, a);
    npu_region(1, b);
    npu_run(dma, sizeof(dma), 0);
    for (unsigned i = 0; i < 48; ++i) {
        CHECK(b[i] == a[i + (i & ~15u)]);
    }
    CHECK(b[48] == 0);
    CHECK(read32(ETHOS, NPU_PMCCNTR) > 0);
    CHECK(read32(ETHOS, NPU_PMEVCNTR) == 0);

    npu_region(3, sum);
    npu_region(4, pool);
    /* Exercise saturation and different max positions in the four windows. */
    for (unsigned i = 0; i < 16; ++i) {
        b[i] = 77 * i + 13;
    }
    npu_run(add_pool, sizeof(add_pool), 0);
    for (unsigned i = 0; i < 16; ++i) {
        unsigned value = a[i] + b[i];
        CHECK(sum[i] == (value > 255 ? 255 : value));
    }
    static const uint8_t expected[] = {148, 248, 255, 160};
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(pool[i] == expected[i]);
    }

    npu_region(3, weights);
    npu_region(4, scale);
    npu_run(conv, sizeof(conv), 0);
    CHECK(read32(ETHOS, NPU_PMEVCNTR) > 0);
    for (unsigned i = 0; i < 16; ++i) {
        CHECK(b[i] == 3 * a[i] + 7);
    }
}
