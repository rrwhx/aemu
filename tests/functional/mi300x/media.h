/* One VCN ring and JPEG pipe 7 exercise distinct register banks. The
 * synthetic firmware header supplies an opaque, bounded VCPU image. */
static void test_media(void) {
    enum {
        FW = 0x180000,
        VCN = 0x181000,
        JPEG = 0x182000,
        IB = 0x183000,
        FENCE = 0x184000,
        IH = 0x185000,
        MSG = 0x186000,
        JRBC = 0x7980,
        VCN_BELL = 0x6800,
        JPEG_BELL = 0x6810,
    };
    write64(regs, 0x1121 * 4, (VRAM + IH) >> 8);
    write32(regs, 0x1123 * 4, 0);
    write32(regs, 0x1124 * 4, 0);
    write32(regs, 0x1120 * 4, 0x40000015); /* IH in VRAM, 4 KiB */

    write64(regs, 0x8044 * 4, VRAM + FW);
    write32(regs, 0x7f81 * 4, 0x400);
    write32(regs, 0x7f96 * 4, 0x200);
    write32(regs, 0x7f43 * 4, 2); /* Cannot force a missing VCPU ready. */
    CHECK(!(read32(regs, 0x7f43 * 4) & 2));
    write32(mem, FW + 16, 0x31535024);
    write32(mem, FW + 20, 0x100);
    write32(regs, 0x7f96 * 4, 0x200);
    CHECK(read32(regs, 0x7f43 * 4) == 2);

    /* A wrapped VCN fence followed by a trap and END. */
    write32(mem, VCN + 30 * 4, 3);
    write32(mem, VCN + 31 * 4, FENCE);
    write32(mem, VCN, VRAM >> 32);
    write32(mem, VCN + 4, 0x3456);
    write32(mem, VCN + 8, 4);
    write32(mem, VCN + 12, 1);
    write64(regs, 0x7eea * 4, VRAM + VCN);
    write32(regs, 0x7eec * 4, 32);
    write32(regs, 0x7eac * 4, 30);
    write32(regs, 0x7ee1 * 4, 2);
    write32(regs, 0x7e72 * 4, 0x40000000 | VCN_BELL);
    write32(regs, 0x7e85 * 4, 1);
    write32(db, VCN_BELL, 4);
    CHECK(read32(regs, 0x7eac * 4) == 4);
    CHECK(read32(mem, FENCE) == 0x3456);
    CHECK(read32(mem, IH) == (119 << 8 | 0x10));

    /* Submit the unified decode ABI's create and destroy messages. Change
     * one checksum bit on a third submission before the following fence. */
    static const uint32_t descriptor[43] = {
        16,
        0x30000002,
        0,
        39,
        16,
        0x30000001,
        3,
        156,
        140,
        1,
        1,
        VRAM >> 32,
        MSG,
    };
    uint32_t checksum = 0;
    for (unsigned i = 4; i < 43; i++) {
        checksum += descriptor[i];
    }
    for (unsigned i = 0; i < 43; i++) {
        write32(mem, IB + i * 4, i == 2 ? checksum : descriptor[i]);
    }
    for (unsigned i = 0; i < 3; i++) {
        uint32_t message[] = {40, i == 1 ? 24 : 56, i != 1, i == 1 ? 2 : 0, 9, 0,
                              1, 40, 16, 0, 7, 0, 1280, 720};
        uint32_t job[] = {2, 0, IB, VRAM >> 32, 43, 3, FENCE, VRAM >> 32, 100 + i};
        unsigned start = 4 + i * 9;
        for (unsigned j = 0; j < sizeof(message) / 4; j++) {
            write32(mem, MSG + j * 4, message[j]);
        }
        for (unsigned j = 0; j < sizeof(job) / 4; j++) {
            write32(mem, VCN + (start + j) * 4, job[j]);
        }
        if (i == 2) {
            write32(mem, IB + 8, checksum ^ 1);
        }
        write32(db, VCN_BELL, start + 9);
        CHECK(read32(mem, FENCE) == (i == 2 ? 101 : 100 + i));
        CHECK(read32(regs, 0x7eac * 4) == (i == 2 ? start : start + 9));
    }

    /* JRBC executes a PACKETJ scratch-register write from an IB. */
    static const uint32_t packets[] = {
        0x40b6,
        IB,
        0x40b7,
        VRAM >> 32,
        0x4082,
        2,
        0x20000000,
        0,
        0x404e,
        0x81,
        0x404f,
        0x81,
        0x40ab,
        FENCE + 4,
        0x40ac,
        VRAM >> 32,
        0x404d,
        8,
        0x4000404d,
        0,
        0x70000000,
        0,
    };
    write32(mem, IB, 0x4094);
    write32(mem, IB + 4, 0x12345678);
    for (unsigned i = 0; i < sizeof(packets) / 4; i++) {
        write32(mem, JPEG + i * 4, packets[i]);
    }
    write64(regs, (JRBC + 41) * 4, VRAM + JPEG);
    write32(regs, (JRBC + 1) * 4, 2);
    write32(regs, (JRBC + 19) * 4, 32);
    write32(regs, 0x8501 * 4, 1 << 15);
    write32(regs, 0x7e63 * 4, 0x40000000 | JPEG_BELL);
    write32(db, JPEG_BELL, sizeof(packets) / 4);
    CHECK(read32(regs, (JRBC + 20) * 4) == 0x12345678);
    CHECK(read32(regs, (JRBC + 10) * 4) == sizeof(packets) / 4);
    CHECK(read32(mem, FENCE + 4) == 0x81);
    CHECK(read32(mem, IH + 32) == (7 << 16 | 175 << 8 | 0x10));

    /* A nested IB and an unknown VCN opcode must each stop before the
     * following fence and cause no additional interrupt. */
    write32(mem, IB, 0x20000000);
    write32(mem, FENCE + 4, 0);
    write32(regs, (JRBC + 10) * 4, 0);
    write32(db, JPEG_BELL, sizeof(packets) / 4);
    CHECK(read32(regs, (JRBC + 10) * 4) == 6);
    CHECK(!read32(mem, FENCE + 4));
    write32(mem, VCN + 29 * 4, 0x99);
    write32(mem, VCN + 30 * 4, 3);
    write32(mem, VCN + 31 * 4, FENCE);
    write32(regs, 0x7f96 * 4, 0x200); /* restart after bad checksum */
    write32(mem, FENCE, 0);
    write32(regs, 0x7eac * 4, 29);
    write32(db, VCN_BELL, 4);
    CHECK(read32(regs, 0x7eac * 4) == 29);
    CHECK(!read32(mem, FENCE));
    CHECK(read32(regs, 0x1124 * 4) == 64);
    write32(regs, 0x1120 * 4, 0);
}
