#include "wormhole-kernel.h"

static void wh_xfer(uintptr_t base, unsigned op, uint64_t addr, void* data, uint32_t size) {
    write32(base, AEMU_WH_OPERATION, op);
    write64(base, AEMU_WH_ADDRESS_LO, addr);
    submit(base, data, size);
}

static void wh_write(unsigned op, uint64_t addr, uint32_t value) {
    wh_xfer(WORMHOLE, op, addr, &value, sizeof(value));
}

static uint32_t wh_read(uintptr_t base, unsigned op, uint64_t addr) {
    uint32_t value;
    wh_xfer(base, op, addr, &value, sizeof(value));
    return value;
}

static void test_dram(void) {
    /* Check address decoding and isolation at the end of each 2 GiB channel.
     * Each DRAM controller has several NoC endpoints. */
    static const unsigned ports[][2] = {
        {0, 1 << 6},
        {5 << 6, 6 << 6},
        {5, 5 | (1 << 6)},
        {5 | (2 << 6), 5 | (9 << 6)},
        {5 | (3 << 6), 5 | (4 << 6)},
        {5 | (5 << 6), 5 | (6 << 6)},
    };
    for (unsigned i = 0; i < 6; ++i) {
        write32(WORMHOLE, AEMU_WH_COORD, ports[i][0]);
        wh_write(AEMU_WH_TILE_WRITE, 0x7ffffffc, i + 1);
    }
    for (unsigned i = 0; i < 6; ++i) {
        write32(WORMHOLE, AEMU_WH_COORD, ports[i][1]);
        CHECK(wh_read(WORMHOLE, AEMU_WH_TILE_READ, 0x7ffffffc) == i + 1);
    }

    /* A rejected transaction becomes a device fault. No bytes transfer. */
    uint64_t guard = UINT64_MAX;
    start(WORMHOLE, (uintptr_t)&guard, sizeof(guard));
    finish(WORMHOLE, AEMU_ACCEL_DEVICE_ERROR);
    CHECK(guard == UINT64_MAX);
    CHECK(read32(WORMHOLE, AEMU_ACCEL_FAULT_LO) == 0x7ffffffc);
}

static void test_wormhole(void) {
    const uint32_t tile = 1 | (1 << 6); /* physical NoC 0 coordinate (1, 1) */
    const unsigned soft_reset = 0xffb121b0;
    uint32_t completion = 0;
    test_dram();
    CHECK(wh_read(WORMHOLE, AEMU_WH_CONFIG_READ, 0) == AEMU_WORMHOLE_ID);
    /* Invalid coordinates must give the guest a recoverable fault. */
    write32(WORMHOLE, AEMU_WH_COORD, 63);
    write32(WORMHOLE, AEMU_WH_OPERATION, AEMU_WH_TILE_READ);
    start(WORMHOLE, (uintptr_t)&completion, sizeof(completion));
    finish(WORMHOLE, AEMU_ACCEL_UNSUPPORTED);
    write32(WORMHOLE, AEMU_WH_COORD, tile);
    write32(PEER, AEMU_WH_COORD, tile);

    /* Program the first 1 MiB BAR0 window to access tile L1, then use
     * the BAR2 DMA read channel to load BRISC and post a completion. */
    uint64_t tlb = (uint64_t)tile << 16;
    wh_xfer(WORMHOLE, AEMU_WH_BAR_WRITE, AEMU_WH_BAR0 + 0x1fc00000, &tlb, sizeof(tlb));
    wh_write(AEMU_WH_BAR_WRITE, AEMU_WH_BAR2 + 0x02c, 1);
    wh_write(AEMU_WH_BAR_WRITE, AEMU_WH_BAR2 + 0x308, sizeof(brisc));
    wh_write(AEMU_WH_BAR_WRITE, AEMU_WH_BAR2 + 0x30c, (uintptr_t)brisc);
    wh_write(AEMU_WH_BAR_WRITE, AEMU_WH_BAR2 + 0x0cc, (uintptr_t)&completion);
    wh_write(AEMU_WH_BAR_WRITE, AEMU_WH_BAR2 + 0x0dc, 0x1234);
    wh_write(AEMU_WH_BAR_WRITE, AEMU_WH_BAR2 + 0x030, 0);
    CHECK(completion == 0x1234);
    CHECK(wh_read(WORMHOLE, AEMU_WH_TILE_READ, 0) == brisc[0]);
    CHECK(wh_read(PEER, AEMU_WH_TILE_READ, 0) == 0);
    CHECK(wh_read(WORMHOLE, AEMU_WH_TILE_READ, soft_reset) == 0x47800);
    wh_write(AEMU_WH_TILE_WRITE, soft_reset, 0x47000); /* Release BRISC. */
    wh_xfer(WORMHOLE, AEMU_WH_STEP, 0, NULL, 256);
    CHECK(read32(WORMHOLE, AEMU_WH_CLOCK_LO) == 256);
    CHECK(read32(PEER, AEMU_WH_CLOCK_LO) == 0);
    CHECK(wh_read(WORMHOLE, AEMU_WH_BAR_READ, AEMU_WH_BAR0 + 0x100) == 42);
    CHECK(wh_read(WORMHOLE, AEMU_WH_BAR_READ, AEMU_WH_BAR0 + 0x104) == 43);

    /* DBG_ARRAY_RD_DATA exposes two BF16 cells with exponent in bits 7:0.
     * Each dot product has length 16, giving (32,64) or (64,128). */
    wh_write(AEMU_WH_TILE_WRITE, 0xffb12060, 1);
    for (unsigned row = 8; row < 16; ++row) {
        uint32_t pair = row < 12 ? 0x00850084 : 0x00860085;
        for (unsigned col = 0; col < 8; ++col) {
            wh_write(AEMU_WH_TILE_WRITE, 0xffb12064, 0x20000 | (col << 12) | row);
            CHECK(wh_read(WORMHOLE, AEMU_WH_TILE_READ, 0xffb1206c) == pair);
        }
    }

    /* A device-side DMA failure must reach the bridge fault registers. */
    wh_write(AEMU_WH_BAR_WRITE, AEMU_WH_BAR2 + 0x30c, ETHOS);
    uint32_t doorbell = 0;
    write64(WORMHOLE, AEMU_WH_ADDRESS_LO, AEMU_WH_BAR2 + 0x030);
    start(WORMHOLE, (uintptr_t)&doorbell, sizeof(doorbell));
    finish(WORMHOLE, AEMU_ACCEL_DMA_ERROR);
    CHECK(read32(WORMHOLE, AEMU_ACCEL_FAULT_LO) == ETHOS);

    /* Reset a running chip. A stale deadline must not restart it. */
    write32(WORMHOLE, AEMU_WH_OPERATION, AEMU_WH_STEP);
    start(WORMHOLE, 0, 1u << 24);
    write32(WORMHOLE, AEMU_WH_OPERATION, AEMU_WH_TILE_READ);
    CHECK(read32(WORMHOLE, AEMU_WH_OPERATION) == AEMU_WH_STEP);
    CHECK(read32(WORMHOLE, AEMU_ACCEL_STATUS) == AEMU_ACCEL_BUSY);
    write32(WORMHOLE, AEMU_ACCEL_CMD, AEMU_ACCEL_RESET);
    wh_xfer(PEER, AEMU_WH_STEP, 0, NULL, 256);
    CHECK(read32(WORMHOLE, AEMU_WH_CLOCK_LO) == 0);
    CHECK(read32(WORMHOLE, AEMU_ACCEL_STATUS) == 0);
    write32(WORMHOLE, AEMU_WH_COORD, tile);
    CHECK(wh_read(WORMHOLE, AEMU_WH_TILE_READ, 0) == 0);
    CHECK(wh_read(WORMHOLE, AEMU_WH_TILE_READ, soft_reset) == 0x47800);
}
