/* MP1 v13.0.6 mailbox. Linux clears the response before each request. */
enum {
    MP1_MSG = 0x16282 * 4,
    MP1_ARG = 0x16292 * 4,
    MP1_RESP = 0x1629a * 4,
    MP1_TABLE = 0x200000,
};

static uint32_t smu_request(uint32_t message, uint32_t arg, uint32_t response) {
    write32(regs, MP1_RESP, 0);
    CHECK(read32(regs, MP1_RESP) == 0);
    write32(regs, MP1_ARG, arg);
    write32(regs, MP1_MSG, message);
    CHECK(read32(regs, MP1_RESP) == response);
    return read32(regs, MP1_ARG);
}

static void smu_set_table(uint64_t address) {
    smu_request(0xd, address >> 32, 1);
    smu_request(0xe, address, 1);
}

/* Two-byte address write followed by a 2-byte transfer, using the same
 * SwI2cRequest_t command encoding as amdgpu's RAS and FRU readers. */
static uint16_t smu_eeprom(uint8_t target, uint16_t offset, unsigned commands,
                           uint32_t response) {
    write32(mem, MP1_TABLE, 0x04000200 | ((unsigned)target << 16));
    write32(mem, MP1_TABLE + 4, 0x04000400 | (offset >> 8) | ((offset & 255u) << 16));
    write32(mem, MP1_TABLE + 8, commands);
    smu_request(7, 0, response);
    unsigned result = read32(mem, MP1_TABLE + 8);
    return ((result & 255) << 8) | ((result >> 16) & 255);
}

static void test_smu(void) {
    /* MP1_FIRMWARE_FLAGS via NBIO PCIE_INDEX2/DATA2. */
    write32(regs, 0x11 * 4, 0);
    write32(regs, 0x0e * 4, 0x03b10028);
    CHECK(read32(regs, 0x0f * 4) == 1);
    CHECK(read32(regs, MP1_RESP) == 1);
    write32(regs, 0x0f * 4, 0);
    smu_request(1, 41, 0xfd);
    write32(regs, 0x0f * 4, 1);
    CHECK(smu_request(1, 41, 1) == 42);
    CHECK(smu_request(2, 0, 1) == 0x552f00);
    CHECK(smu_request(4, 0, 1) == 0x08042024);
    CHECK(smu_request(8, 0, 1) == 0x11);
    CHECK(smu_request(0x100, 0xdead, 0xfe) == 0xdead);
    smu_request(5, 0, 1);
    CHECK(smu_request(0xb, 0, 1) == 9);
    CHECK(!smu_request(0xc, 0, 1));
    CHECK(smu_request(0x17, 0x30000, 1) == 1300);
    CHECK(!smu_request(0x17, 0x300ff, 1)); /* highest UCLK index */
    smu_request(0x17, 0x30001, 0xff);
    smu_request(0x17, 0x60000, 0xff);
    CHECK(smu_request(0x32, 0, 1) == 500);
    CHECK(smu_request(0x33, 0, 1) == 2100);
    smu_request(0x30, 850, 1);
    smu_request(0x31, 1500, 1);
    smu_request(0x30, 1600, 0xff);
    smu_request(0x31, 700, 0xff);

    /* A bad table must not alter the payload or advance sample counters. */
    smu_request(9, 0, 0xfd);
    write32(mem, MP1_TABLE, 0xdeadbeef);
    write32(mem, MP1_TABLE + 2268, 0xaabbccdd);
    smu_set_table(VRAM + MP1_TABLE + 4);
    smu_request(9, 0, 0xff);
    smu_set_table(VRAM + AEMU_MI_VRAM_SIZE);
    smu_request(9, 0, 0xff);
    CHECK(read32(mem, MP1_TABLE) == 0xdeadbeef);
    smu_set_table(VRAM + MP1_TABLE);
    smu_request(9, 0, 1);
    CHECK(read32(mem, MP1_TABLE) == 1);
    CHECK(read32(mem, MP1_TABLE + 40) == smu_request(0x19, 0, 1) << 10);
    CHECK(read32(mem, MP1_TABLE + 104) == 1500u << 10);
    CHECK(read32(mem, MP1_TABLE + 1044) == 1300u << 10);
    CHECK(read32(mem, MP1_TABLE + 1372) == 850u << 10);
    CHECK(read32(mem, MP1_TABLE + 1404) == 8); /* AID serial, 00:01.0 */
    CHECK(read32(mem, MP1_TABLE + 2268) == 0xaabbccdd);
    smu_request(9, 0, 1);
    CHECK(read32(mem, MP1_TABLE) == 2);
    CHECK(read32(mem, MP1_TABLE + 180) == 2 * 850u << 10);

    /* DMA to guest RAM observes the PCI bus master enable bit. */
    static _Alignas(4096) uint32_t metrics[1024];
    smu_set_table((uintptr_t)metrics);
    write32(CFG, 4, 2);
    smu_request(9, 0, 0xff);
    CHECK(metrics[0] == 0);
    write32(CFG, 4, 6);
    smu_request(9, 0, 1);
    CHECK(metrics[0] == 3);
    smu_request(6, 0, 1);
    smu_request(9, 0, 0xfd);
    CHECK(metrics[0] == 3);
    smu_set_table(VRAM + MP1_TABLE);

    /* Validate STOP before committing writes. FRU is read-only. */
    CHECK(smu_eeprom(0xb0, 0, 0x01000200, 1) == 0x0100);
    unsigned sum = 0;
    for (unsigned i = 8; i < 48; i += 2) {
        uint16_t word = smu_eeprom(0xb0, i, 0x01000200, 1);
        sum += (word >> 8) + (word & 255);
    }
    CHECK(!(sum & 255));
    CHECK(smu_eeprom(0xb0, 40, 0x01000200, 1) == 0x3031); /* AEMU0001 */
    smu_eeprom(0xb0, 47, 0x01000200, 0xff);
    smu_eeprom(0xb0, 0, 0x05340412, 0xff);
    smu_eeprom(0xac, 0xff, 0x05340412, 1);
    CHECK(smu_eeprom(0xac, 0xff, 0x01000200, 1) == 0x12ff);
    CHECK(smu_eeprom(0xac, 0, 0x01000200, 1) == 0x34ff);
    write32(mem, MP1_TABLE, 0x19a80200); /* 25 commands exceed SwI2cRequest_t */
    smu_request(7, 0, 0xff);
    smu_eeprom(0xa8, 0, 0x04340412, 0xff);
    CHECK(smu_eeprom(0xa8, 0, 0x01000200, 1) == 0xffff);
    smu_eeprom(0xa8, 0, 0x05340412, 1);
    CHECK(smu_eeprom(0xa8, 0, 0x01000200, 1) == 0x1234);
    CHECK(smu_eeprom(0xaa, 0, 0x01000200, 1) == 0xffff);
    smu_request(0x34, 0, 1); /* Driver unload preserves board EEPROM. */
    CHECK(!smu_request(0xb, 0, 1));
    smu_request(7, 0, 0xfd);
    smu_set_table(VRAM + MP1_TABLE);
    CHECK(smu_eeprom(0xa8, 0, 0x01000200, 1) == 0x1234);
}
