/* Exercise the hardware interface directly, without the platform bridge. */
#include "wormhole-kernel.h"

static void test_msi(uintptr_t cfg, uintptr_t bar2) {
    unsigned cap = pci_enable_msi(cfg);
    /* Replay device-to-host DMA with IMWR directed to the MSI doorbell. */
    write64(bar2, 0x60, PCI_MSI);
    write32(bar2, 0x70, 81);
    write32(bar2, 0x10, 0);
    CHECK(msi_pending());
    write32(cfg, cap, read32(cfg, cap) & ~(1 << 16));
}

static void test_arc(uintptr_t bar4) {
    uintptr_t reset = bar4 + 0x1f30000;
    uintptr_t csm = bar4 + 0x1e80000;
    CHECK(read32(reset, 0x60) == 0xc0de0001); /* ARC L2 firmware ready */

    /* Legacy scratch-register GET_AICLK. */
    write32(reset, 0x74, 0xaa34);
    write32(reset, 0x100, 1 << 16);
    CHECK(read32(reset, 0x74) == 0x34 && read32(reset, 0x6c) == 1000);

    /* TEST on the ARC request/response rings. Run past the wrap bit. */
    uintptr_t qcb = csm + read32(reset, 0x1d8) - 0x10000000;
    uintptr_t queue = csm + read32(qcb, 0);
    unsigned count = read32(qcb, 4) & 255;
    CHECK(count && !(count & (count - 1)));
    for (unsigned i = 0; i < count * 2 + 1; ++i) {
        unsigned slot = i & (count - 1);
        unsigned next = (i + 1) & (2 * count - 1);
        uintptr_t req = queue + 32 + slot * 32;
        uintptr_t resp = req + count * 32;
        write32(req, 0, 0x90);
        write32(req, 4, i);
        write32(queue, 0, next);
        write32(reset, 0x100, 1 << 16);
        CHECK(read32(queue, 0x14) == next && read32(queue, 0x10) == next);
        CHECK(read32(resp, 0) == 0 && read32(resp, 4) == i + 1);
        write32(queue, 4, next);
    }
}

static void test_iatu(uintptr_t bar0, uintptr_t bar2, uintptr_t tlb) {
    /* The endpoint's outbound iATU maps a NoC peer access to guest RAM.
     * Route the third 1 MiB TLB to PCIe tile (0,3) at 0x800000000. */
    static _Alignas(4096) uint32_t page[1024];
    write64(tlb, 16, (3u << 22) | 0x8000);
    write64(bar2, 0x1208, 0);
    write32(bar2, 0x1210, sizeof(page) - 1);
    write64(bar2, 0x1214, (uintptr_t)page);
    write32(bar2, 0x1204, 0x88280000); /* enable, DMA/TLP/function bypass */
    page[0] = 0x12345678;
    CHECK(read32(bar0, 0x200000) == page[0]);
    write32(bar0, 0x200ffc, 0x98765432);
    CHECK(page[1023] == 0x98765432);
    write32(bar2, 0x1204, 0);
}

/* Keep an independent platform chip in slot 0. PCIe traffic must not
 * advance its clock or modify its memory. */
static void check_isolation(unsigned coord) {
    uintptr_t peer = PLATFORM_BASE;
    uint32_t value = UINT32_MAX;
    CHECK(read32(peer, AEMU_ACCEL_ID) == AEMU_WORMHOLE_ID);
    write32(peer, AEMU_WH_OPERATION, AEMU_WH_TILE_READ);
    write32(peer, AEMU_WH_COORD, coord);
    write64(peer, AEMU_ACCEL_BASE_LO, (uintptr_t)&value);
    write32(peer, AEMU_ACCEL_COUNT, sizeof(value));
    write32(peer, AEMU_ACCEL_CMD, AEMU_ACCEL_START);
    CHECK(wait_status(peer) == AEMU_ACCEL_DONE);
    CHECK(read32(peer, AEMU_WH_CLOCK_LO) == 0);
    CHECK(value == 0);
    write32(peer, AEMU_ACCEL_CMD, AEMU_ACCEL_ACK);
}

typedef struct WormholeBars {
    uintptr_t bar0, bar2, bar4;
} WormholeBars;

static WormholeBars setup_wormhole(uintptr_t cfg) {
    CHECK(read32(cfg, 0) == AEMU_WORMHOLE_ID);
    CHECK(read32(cfg, 8) == 0x12000001);
    WormholeBars bars = {
        .bar0 = pci_bar(cfg, 0, AEMU_WH_BAR0_SIZE, true),
        .bar2 = pci_bar(cfg, 2, AEMU_WH_BAR2_SIZE, false),
        .bar4 = pci_bar(cfg, 4, AEMU_WH_BAR4_SIZE, true),
    };
    write32(cfg, 4, 6); /* Memory space and bus master enable. */
    /* Inbound iATU for the BAR4 system register aperture. */
    write32(bars.bar2, 0x1514, 0x1e000000);
    write32(bars.bar2, 0x1504, 0xc8000400);
    return bars;
}

static void test_wormhole_pci(void) {
    uintptr_t cfg = PCI_ECAM + 0x8000; /* 00:01.0 */
    WormholeBars card = setup_wormhole(cfg);
    uintptr_t bar0 = card.bar0, bar2 = card.bar2;
    test_arc(card.bar4);

    /* Two 1 MiB BAR0 TLBs for L1 and the BRISC debug registers. */
    uintptr_t tlb = card.bar4 + 0x1c00000;
    test_iatu(bar0, bar2, tlb);
    const unsigned coord = 1 | (1 << 6);
    check_isolation(coord);
    write64(tlb, 0, coord << 16);
#if UINTPTR_MAX > UINT32_MAX
    /* Two cards exceed the low aperture. Map the same tile on both and
     * make sure writes through their high BARs reach distinct memories. */
    WormholeBars peer = setup_wormhole(PCI_ECAM + 0x10000); /* 00:02.0 */
    CHECK(peer.bar0 != bar0 && peer.bar2 != bar2 && peer.bar4 != card.bar4);
    write64(peer.bar4, 0x1c00000, coord << 16);
    write32(peer.bar0, 0x200, 0x12345678);
    CHECK(read32(peer.bar0, 0x200) == 0x12345678);
    CHECK(read32(bar0, 0x200) == 0);
#endif
    write64(tlb, 8, (coord << 16) | 0xffb);
    uintptr_t dbg = bar0 + 0x100000 + 0x12000;
    CHECK(read32(dbg, 0x1b0) == 0x47800);

    /* Host-to-device DMA launches the same kernel as the MMIO test.
     * PCIe tiles advance on the machine clock without explicit stepping. */
    uint32_t completion = 0;
    write32(bar2, 0x2c, 1);
    write32(bar2, 0x308, sizeof(brisc));
    write64(bar2, 0x30c, (uintptr_t)brisc);
    write64(bar2, 0xcc, (uintptr_t)&completion);
    write32(bar2, 0xdc, 0x1234);
    write32(bar2, 0x30, 0);
    CHECK(completion == 0x1234);
    CHECK(read32(bar0, 0) == brisc[0]);
    write32(dbg, 0x1b0, 0x47000);
    for (unsigned i = 0; read32(bar0, 0x104) != 43; ++i) {
        CHECK(i < 100000);
    }
    write32(dbg, 0x60, 1);
    for (unsigned row = 8; row < 16; ++row) {
        uint32_t expected = row < 12 ? 0x00850084 : 0x00860085;
        for (unsigned i = 0; i < 8; ++i) {
            write32(dbg, 0x64, 0x20000 | (i << 12) | row);
            CHECK(read32(dbg, 0x6c) == expected);
        }
    }
    check_isolation(coord);
    write32(dbg, 0x1b0, 0x47800);

    /* Device-to-host DMA returns BRISC results and an IMWR completion. */
    uint32_t result[2] = {0};
    write32(bar2, 0x00c, 1);
    write32(bar2, 0x208, 8);
    write32(bar2, 0x20c, 0x100);
    write64(bar2, 0x214, (uintptr_t)result);
    write64(bar2, 0x60, (uintptr_t)&completion);
    write32(bar2, 0x70, 0x5678);
    write32(bar2, 0x10, 0);
    CHECK(completion == 0x5678 && result[0] == 42 && result[1] == 43);
    test_msi(cfg, bar2);
    CHECK(!(read32(cfg, 4) & 0xf8000000u));

    /* Disable bus mastering and acknowledge the resulting master abort. */
    write32(cfg, 4, 2);
    write32(bar2, 0x30, 0);
    CHECK(read32(cfg, 4) & 0x20000000);
    CHECK(completion == 0x5678);
    write32(cfg, 4, 6 | 0x20000000);
    CHECK(!(read32(cfg, 4) & 0x20000000));

    /* Power down the first card with a live TLB. The second card's
     * mapping and tile remain independent during power changes and FLR. */
    write32(bar0, 0x200, 0xfeed1234);
    pci_power(cfg, 3);
    CHECK(read32(bar0, 0x200) == UINT32_MAX);
    write32(bar0, 0x200, 0);
#if UINTPTR_MAX > UINT32_MAX
    CHECK(read32(peer.bar0, 0x200) == 0x12345678);
#endif
    pci_power(cfg, 0);
    CHECK(read32(bar0, 0x200) == 0xfeed1234);
    pci_flr(cfg);
    card = setup_wormhole(cfg);
    write64(card.bar4, 0x1c00000, coord << 16);
    CHECK(!read32(card.bar0, 0x200));
#if UINTPTR_MAX > UINT32_MAX
    CHECK(read32(peer.bar0, 0x200) == 0x12345678);
#endif
    test_iatu(card.bar0, card.bar2, card.bar4 + 0x1c00000);
}
