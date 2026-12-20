/* Exercise the queue-management path used by amdgpu and ROCr. Hardware
 * slots are selected by KIQ, then by HIQ from its own SET_RESOURCES. */
static void test_scheduler(void) {
    enum {
        KIQ = 0x20000,
        HIQ = 0x21000,
        HMQD = 0x22000,
        RUNLIST = 0x23000,
        MQD = 0x24000,
        PDB = 0x25000,
        PD1 = 0x26000,
        PD0 = 0x27000,
        PT = 0x28000,
        USER = 0x29000,
        IH = 0x2a000,
        SLOT = 0x1000,
        IB = SLOT + 0x400,
        SIG = SLOT + 0x800,
        MAILBOX = SLOT + 0x900,
        INDEX = SLOT + 0xa00,
    };
    static const uint32_t kiq[] = {
        PKT3(0xa2, 7),
        0x24040000,
        48,
        GPU_ADDR(HMQD),
        0,
        0,
    };
    static const uint32_t hiq[] = {
        PKT3(0xa0, 8),
        0x20000008,
        1u << 4,
        0,
        0,
        0,
        0,
        0,
        PKT3(0xa5, 4),
        GPU_ADDR(RUNLIST),
        (1u << 23) | 28,
        PKT3(0xa3, 6),
        2u << 4,
        0,
        0,
        0,
        0,
    };
    static const uint32_t runlist[] = {
        PKT3(0xa1, 21),
        5,
        PDB | 1,
        0, /* PASID 5 */
        [21] = PKT3(0xa2, 7),
        0x20000010,
        56,
        GPU_ADDR(MQD),
        INDEX + 8,
        0,
    };
    for (unsigned i = 0; i < sizeof(kiq) / 4; ++i) {
        write32(mem, KIQ + 4 * i, kiq[i]);
    }
    for (unsigned i = 0; i < sizeof(hiq) / 4; ++i) {
        write32(mem, HIQ + 4 * i, hiq[i]);
    }
    for (unsigned i = 0; i < sizeof(runlist) / 4; ++i) {
        write32(mem, RUNLIST + 4 * i, runlist[i]);
    }
    write64(mem, HMQD + 512 + 8 * 4, (VRAM + HIQ) >> 8);
    write32(mem, HMQD + 512 + 17 * 4, 0xc0000007);
    write64(mem, MQD + 512 + 8 * 4, SLOT >> 8);
    write64(mem, MQD + 512 + 11 * 4, INDEX);
    write32(mem, MQD + 512 + 17 * 4, AEMU_MI_CP_SLOT_WPTR | 7);
    write32(mem, MQD + 512 + 53 * 4, 1);

    /* Linux's 48-bit layout uses translate-further at PDE0. */
    write64(mem, PDB, PD1 | 1);
    write64(mem, PD1, PD0 | 1 | (9ull << 59));
    write64(mem, PD0, PT | 1 | AEMU_MI_PTE_TF);
    write64(mem, PT + 8, USER | AEMU_MI_PTE_VALID | AEMU_MI_PTE_READ | AEMU_MI_PTE_WRITE);
    write32(regs, AEMU_MI_VM_CNTL(3), 1 | (2 << 1) | (9 << 3));
    write64(regs, AEMU_MI_VM_END(3), 0xff);
    write64(regs, 0x1121 * 4, (VRAM + IH) >> 8);
    write32(regs, 0x1123 * 4, 0);
    write32(regs, 0x1124 * 4, 0);
    write32(regs, 0x1120 * 4, 0x40000015);

    compute_queue(3, VRAM + KIQ, 40, 0);
    write32(regs, AEMU_MI_CP_HQD_PQ_CONTROL, 0xc0000007);
    write32(db, 40, 7);
    finish(0);
    write32(regs, AEMU_MI_GRBM_GFX_CNTL, 8); /* HIQ: MEC 2, pipe 0, queue 0 */
    CHECK(read32(regs, AEMU_MI_CP_HQD_ACTIVE));
    write32(db, 48, 12);
    finish(0);
    write32(regs, AEMU_MI_GRBM_GFX_CNTL, 4 | (4 << 8));
    CHECK(read32(regs, AEMU_MI_CP_HQD_ACTIVE));
    CHECK(read32(regs, AEMU_MI_CP_HQD_VMID) == 3);

    /* The AMD vendor-specific packet used by ROCr to submit PM4 from
     * AQL must retire its slot, write the event and signal the right PASID. */
    write32(mem, USER + 4, PKT3(0x3f, 4));
    write64(mem, USER + 8, IB);
    write32(mem, USER + 16, (1u << 23) | 5);
    write32(mem, USER + 20, 10);
    write64(mem, USER + 56, SIG);
    write32(mem, USER + 0x400, PKT3(0x37, 5));
    write32(mem, USER + 0x404, 5u << 8);
    write64(mem, USER + 0x408, MAILBOX + 8);
    write32(mem, USER + 0x410, 0x1234);
    write64(mem, USER + 0x800, 1);
    write64(mem, USER + 0x808, 1);
    write64(mem, USER + 0x810, MAILBOX);
    write32(mem, USER + 0x818, 42);
    write32(mem, USER, 0x10000);
    write64(mem, USER + 0xa08, 1);
    write32(db, 56, 0);
    finish(0);
    CHECK(read32(mem, USER + 0x908) == 0x1234);
    CHECK(read32(mem, USER + 0x900) == 42 && !read32(mem, USER + 0x808));
    CHECK(read32(mem, USER + 0xa00) == 1);
    CHECK(read32(mem, IH) == 0x0344b514 && read32(mem, IH + 12) == 5);
    CHECK(read32(mem, IH + 16) == 42);
    write32(regs, 0x1120 * 4, 0);

    write32(regs, AEMU_MI_GRBM_GFX_CNTL, 8);
    write32(db, 48, sizeof(hiq) / 4);
    finish(0);
    write32(regs, AEMU_MI_GRBM_GFX_CNTL, 4 | (4 << 8));
    CHECK(!read32(regs, AEMU_MI_CP_HQD_ACTIVE));
    CHECK(read32(mem, MQD + 512 + 57 * 4) == 1);
}
