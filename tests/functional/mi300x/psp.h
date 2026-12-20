/* Guest-owned synthetic PSP images exercise the upload transport only. */
#define C2PMSG(n) ((0x16040u + (n)) * 4)
enum {
    PSP_IMAGE = 1u << 20,
    PSP_RING = 0x110000,
    PSP_COMMAND = 0x111000,
    PSP_FENCE = 0x112000,
    PSP_TMR = 0x120000,
    PSP_READY = 0x80000000u,
};

static uint32_t psp_request(unsigned id, unsigned fence) {
    unsigned wptr = read32(regs, C2PMSG(67));
    unsigned frame = PSP_RING + wptr * 4;
    write64(mem, frame, VRAM + PSP_COMMAND);
    write64(mem, frame + 12, VRAM + PSP_FENCE);
    write32(mem, frame + 20, fence);
    write32(mem, PSP_COMMAND + 8, id);
    write32(mem, PSP_COMMAND + 864, 0xdeadbeef);
    write32(regs, C2PMSG(67), (wptr + 16) % 1024);
    CHECK(read32(regs, C2PMSG(68)) == (wptr + 16) % 1024);
    CHECK(read32(mem, PSP_FENCE) == fence);
    return read32(mem, PSP_COMMAND + 864);
}

static void test_psp(void) {
    CHECK(read32(regs, C2PMSG(35)) == PSP_READY);
    CHECK(!read32(regs, C2PMSG(81)));
    write32(regs, C2PMSG(36), (VRAM + PSP_IMAGE) >> 20);
    write32(regs, C2PMSG(35), 0x10000);
    CHECK(read32(regs, C2PMSG(35)) != PSP_READY); /* Missing image. */
    write32(mem, PSP_IMAGE + 16, 0x31535024);
    write32(mem, PSP_IMAGE + 20, 0x1000);
    write32(mem, PSP_IMAGE + 96, 0x123456);
    write32(mem, PSP_IMAGE + 108, 0x1300);
    write32(regs, C2PMSG(35), 0x20000); /* SOS needs the system driver. */
    CHECK(!read32(regs, C2PMSG(81)));
    write32(regs, C2PMSG(35), 0x10000);
    CHECK(read32(regs, C2PMSG(35)) == PSP_READY);
    write32(regs, C2PMSG(35), 0x20000);
    CHECK(read32(regs, C2PMSG(58)) == 0x123456);
    unsigned heartbeat = read32(regs, C2PMSG(81));
    CHECK(heartbeat && heartbeat != read32(regs, C2PMSG(81)));

    write64(regs, C2PMSG(69), VRAM + PSP_RING);
    write32(regs, C2PMSG(71), 4096);
    write32(regs, C2PMSG(64), 0x20000);
    CHECK(read32(regs, C2PMSG(64)) == PSP_READY);
    write32(regs, C2PMSG(67), 1); /* WPTR is in units of 16 dwords. */
    CHECK(!read32(regs, C2PMSG(67)));
    write64(mem, PSP_COMMAND + 28, VRAM + PSP_TMR);
    write32(mem, PSP_COMMAND + 36, 8192);
    CHECK(!psp_request(5, 1)); /* SETUP_TMR */
    write32(mem, PSP_IMAGE + 4096, 0xaabbccdd);
    write64(mem, PSP_COMMAND + 28, VRAM + PSP_IMAGE);
    write32(mem, PSP_COMMAND + 36, 0x1300);
    write32(mem, PSP_COMMAND + 40, 4); /* MEC */
    CHECK(!psp_request(6, 2));         /* LOAD_IP_FW */
    CHECK(read32(mem, PSP_TMR + 16) == 0x31535024);
    CHECK(read32(mem, PSP_TMR + 4096) == 0xaabbccdd);
    CHECK(read32(mem, PSP_COMMAND + 872) == PSP_TMR);
    CHECK(read32(mem, PSP_COMMAND + 876) == (VRAM >> 32));
    CHECK(psp_request(6, 3));               /* TMR full. */
    CHECK(!psp_request(7, 4));              /* DESTROY_TMR */
    CHECK(psp_request(1, 5) == 0xffff000a); /* No TA execution. */
    write64(mem, PSP_COMMAND + 28, 1);
    write64(mem, PSP_COMMAND + 36, 0);
    CHECK(!psp_request(0x27, 6));
    CHECK(read32(regs, (0xa000 + 0x5828) * 4) == 8);
    write32(mem, PSP_COMMAND + 28, 2);
    CHECK(psp_request(0x27, 7) == 0xffff000a);
    for (unsigned fence = 8; fence <= 65; fence++) {
        CHECK(psp_request(0xffffffff, fence) == 0x100);
    }
    CHECK(read32(regs, C2PMSG(67)) == 16);
    write32(regs, C2PMSG(64), 0x30000);
    CHECK(!read32(regs, C2PMSG(67)));
}
#undef C2PMSG
