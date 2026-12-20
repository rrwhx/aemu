/* BAR mapping, resource allocation and PCI atomic capabilities. */
static void test_mapping(void) {
    /* PRAMIN covers the same FB pages that the driver uses for BAR2. */
    const uint64_t window = regs + 0x700000;
    store(regs + 0x10fd40, 1, 4);
    for (unsigned i = 0; i < 3; i++) {
        store(window + i * PAGE, 0x10000 + (i + 1) * PAGE + 2, 4);
    }
    store(window + 3 * PAGE + 8, 0x14002, 4);
    store(window + 4 * PAGE, 0x15081, 4);
    uint8_t pde[24] = {1};
    stq_le_p(pde + 8, 0x10002);
    stq_le_p(pde + 16, 56);
    enqueue(70, pde, sizeof(pde));
    store(regs + 0x110c00, 0, 4);
    response(70, 0, 1);
    store(inst, 0x12345678, 4);
    assert(load(window + 5 * PAGE, 4) == 0x12345678);
    store(window + 4 * PAGE, 0x150a1, 4); /* read-only */
    store(inst, 7, 4);
    assert(load(inst, 4) == 0x12345678);
    store(window + 4 * PAGE, pa(144) | 5, 8);
    store(inst, 123, 4);
    assert(ldl_le_p(buf(144)) == 123);
    store(CFG + PCI_COMMAND, PCI_COMMAND_MEMORY, 2);
    store(inst, 456, 4);
    assert(ldl_le_p(buf(144)) == 123);
    store(CFG + PCI_COMMAND, ENABLE, 2);
}

static void test_bar1_resize(PCIWindow high) {
    const uint64_t size = 256ULL << 30, window = regs + 0x700000;
    const unsigned ctrl = ext_capability(PCI_EXT_CAP_ID_REBAR) + PCI_REBAR_CTRL;
    const unsigned bar1 = CFG + PCI_BASE_ADDRESS_1;
    uint32_t saved = load(regs + 0x10fd40, 4);
    uint32_t original = load(bar1, 4);
    assert(!load(bar1 + 4, 4) && high.size > size);

    /* Use the same top levels as BAR2. Map the final BAR1 page through
     * the last 512 MiB directory and the last dual-PDE and 4 KiB PTE. */
    store(regs + 0x10fd40, 0, 4);
    store(window + PAGE, 0x10002, 8);
    store(regs + 0x10fd40, 1, 4);
    store(window + 0x2ff8, 0x1e002, 8);
    store(window + 0xeff8, 0x20002, 8);
    store(window + 0x10ff8, (size - PAGE) | 0x81, 8);
    /* Give the low 32-bit alias its own writable framebuffer page. */
    store(window + 0x2038, 0x21002, 8);
    store(window + 0x11ff8, 0x22002, 8);
    store(window + 0x12ff8, 0xfffff081, 8);

    store(CFG + PCI_COMMAND, 0, 2);
    store(ctrl, 18 << 8, 4);
    store(bar1, high.base, 4);
    store(bar1 + 4, high.base >> 32, 4);
    store(CFG + PCI_COMMAND, ENABLE, 2);
    store(high.base + 0xfffffffcu, 0xdecafbad, 4);
    assert(load(high.base + size - 4, 4) == 0x89abcdef);
    store(high.base + size - 4, 0x31415926, 4);
    assert(load(high.base + 0xfffffffcu, 4) == 0xdecafbad);
    store(regs + 0x10fd40, 0x3fffff, 4);
    assert(load(window + 0xfffc, 4) == 0x31415926);

    store(CFG + PCI_COMMAND, 0, 2);
    store(ctrl, 8 << 8, 4);
    store(bar1, original, 4);
    store(bar1 + 4, 0, 4);
    store(CFG + PCI_COMMAND, ENABLE, 2);
    assert(load(high.base + size - 4, 4) == UINT32_MAX);
    store(regs + 0x10fd40, saved, 4);
}

static void alloc_object(uint32_t parent, uint32_t handle, uint32_t type, const uint8_t* args) {
    uint8_t data[32] = {0};
    stl_le_p(data, 1);
    stl_le_p(data + 4, parent);
    stl_le_p(data + 8, handle);
    stl_le_p(data + 12, type);
    stl_le_p(data + 20, args ? 368 : 0);
    unsigned slot = put;
    enqueue(103, data, sizeof(data));
    if (args) {
        memcpy(buf(CMD + 1 + slot) + 112, args, 368);
    }
    store(regs + 0x110c00, 0, 4);
    response(103, 0, 1);
}

static const uint8_t* control(uint32_t object, uint32_t cmd, const uint8_t* params, unsigned n) {
    uint8_t request[PAGE] = {0};
    assert(n <= sizeof(request) - 40);
    stl_le_p(request, 1);
    stl_le_p(request + 4, object);
    stl_le_p(request + 8, cmd);
    stl_le_p(request + 16, n);
    memcpy(request + 40, params, n);
    unsigned slot = ldl_le_p(buf(CMD) + 32);
    enqueue(76, request, 40 + n);
    store(regs + 0x110c00, 0, 4);
    response(76, 0, 1);
    return buf(STAT + 1 + slot) + 80 + 40;
}

static void test_atomic_caps(void) {
    unsigned devctl2 = capability(PCI_CAP_ID_EXP, 0) + PCI_EXP_DEVCTL2;
    assert(devctl2 == CFG + 0x88);
    uint8_t inbound[4] = {0xff};
    assert(!ldl_le_p(control(2, 0x20801830, inbound, sizeof(inbound))));
    for (unsigned enabled = 0; enabled <= 1; enabled++) {
        store(devctl2, enabled ? PCI_EXP_DEVCTL2_ATOMIC_REQ : 0, 2);
        for (unsigned type = 0; type <= 2; type++) {
            bool supported = type == 1 || (type == 0 && enabled);
            uint8_t request[112] = {0};
            stl_le_p(request, type);
            const uint8_t* raw = control(2, 0x20801829, request, 12);
            assert(ldl_le_p(raw + 8) == (supported ? 0x7f : 0));
            const uint8_t* ops = control(2, 0x2080182a, request, sizeof(request)) + 8;
            for (unsigned i = 0; i < 13; i++) {
                uint32_t mask = !supported ? 0 : i == 0 ? 0xdd
                                             : i == 8   ? 0xd9
                                             : i == 9   ? 0xf9
                                                        : 0;
                assert(ldl_le_p(ops + 8 * i) == !!mask);
                assert(ldl_le_p(ops + 8 * i + 4) == mask);
            }
        }
    }
}
