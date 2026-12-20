/* Native GB100 checks before firmware boot, with no NVIDIA dependencies.
 * The host protocol test exercises the GSP queues and compute engines. */
static void test_gb100_pci(void) {
    const uintptr_t cfg = PCI_ECAM + 0x8000;
    CHECK(read32(cfg, 0) == 0x290110de);
    uintptr_t regs = pci_bar(cfg, 0, 64u << 20, false);
    pci_bar(cfg, 1, 256u << 20, true);
    pci_bar(cfg, 3, 32u << 20, true);
    write32(cfg, 4, 6);
    CHECK(read32(regs, 0) == 0x1a0000a1);

    unsigned cap = 256;
    while ((read32(cfg, cap) & 0xffff) != 0x15) {
        unsigned next = read32(cfg, cap) >> 20;
        CHECK(next > cap && !(next & 3));
        cap = next;
    }
    CHECK(read32(cfg, cap + 4) == 0x3f000); /* 256 MiB through 8 GiB */
    CHECK(read32(cfg, cap + 8) == 0x821);
    write32(cfg, cap + 8, 13 << 8);
    CHECK(read32(cfg, cap + 8) == 0x821); /* Still decoding memory. */
    uint32_t lo = read32(cfg, 0x14), hi = read32(cfg, 0x18);
    write32(cfg, 4, 0);
    write32(cfg, cap + 8, 13 << 8);
    write64(cfg, 0x14, UINT64_MAX);
    CHECK(read32(cfg, 0x14) == 12 && read32(cfg, 0x18) == 0xfffffffe);
    write32(cfg, cap + 8, 8 << 8);
    write32(cfg, 0x14, lo);
    write32(cfg, 0x18, hi);
    write32(cfg, 4, 6);

    unsigned devctl2 = find_cap(cfg, 0x10) + 0x28;
    write32(cfg, devctl2, 64); /* AtomicOp Requester Enable. */
    CHECK(read32(cfg, devctl2) == 64);
    /* Even a 32-bit guest can reach high VRAM through PRAMIN. */
    write32(regs, 0x10fd40, 0x1ffff);
    write32(regs, 0x70fffc, 0xa5a5cafe);
    write32(regs, 0x10fd40, 0xffff);
    CHECK(!read32(regs, 0x70fffc));
    pci_power(cfg, 3);
    CHECK(read32(regs, 0) == UINT32_MAX);
    pci_power(cfg, 0);
    write32(regs, 0x10fd40, 0x1ffff);
    CHECK(read32(regs, 0x70fffc) == 0xa5a5cafe);
    pci_flr(cfg);
    CHECK(!read32(cfg, devctl2) && !read32(regs, 0x10fd40));
    write32(regs, 0x10fd40, 0x1ffff);
    CHECK(!read32(regs, 0x70fffc));

    pci_enable_msi(cfg);
    write32(regs, 0xb81200, 4); /* GR nonstall interrupt. */
    write32(regs, 0xb81608, 1);
    write32(regs, 0xb81640, 2);
    CHECK(read32(regs, 0xb81000) == 4 && msi_pending());
}
