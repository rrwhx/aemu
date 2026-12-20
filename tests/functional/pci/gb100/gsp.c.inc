/* Firmware boot, RPC framing, topology and event delivery. */
static unsigned fsp(unsigned type, const uint32_t* payload, unsigned words) {
    store(regs + EMEMC, 1 << 24, 4);
    store(regs + EMEMD, 0xc0000000, 4);
    store(regs + EMEMD, 0x10de7e | type << 24, 4);
    for (unsigned i = 0; i < words; i++) {
        store(regs + EMEMD, payload[i], 4);
    }
    assert(load(regs + EMEMC, 4) == (1 << 24) + (words + 2) * 4);
    store(regs + TAIL, (words + 1) * 4, 4);
    store(regs + HEAD, 0, 4);
    assert(!load(regs + TAIL, 4) && load(regs + END, 4) == 16);
    store(regs + EMEMC, 1 << 25, 4);
    assert(load(regs + EMEMD, 4) == 0xc0000000);
    assert(load(regs + EMEMD, 4) == 0x1510de7e);
    assert(!load(regs + EMEMD, 4));
    assert(load(regs + EMEMD, 4) == type);
    unsigned result = load(regs + EMEMD, 4);
    store(regs + END, 0, 4);
    store(regs + REPLY, 0, 4);
    return result;
}

static uint32_t checksum(const uint8_t* p, unsigned len) {
    uint32_t sum = 0;
    for (unsigned i = 0; i < ((len + 7) & ~7u); i += 4) {
        sum ^= ldl_le_p(p + i);
    }
    return sum;
}

static void enqueue(unsigned fn, const uint8_t* data, unsigned len) {
    uint8_t msg[3 * PAGE] = {0};
    unsigned slots = (len + 80 + PAGE - 1) / PAGE;
    assert(slots <= 3);
    stl_le_p(msg + 36, seq++);
    stl_le_p(msg + 40, slots);
    stl_le_p(msg + 48, 0x3000000);
    stl_le_p(msg + 52, 0x43505256);
    stl_le_p(msg + 56, len + 32);
    stl_le_p(msg + 60, fn);
    stl_le_p(msg + 72, seq);
    memcpy(msg + 80, data, len);
    stl_le_p(msg + 32, checksum(msg, len + 80));
    for (unsigned i = 0; i < slots; i++) {
        memcpy(buf(CMD + 1 + put), msg + i * PAGE, PAGE);
        put = (put + 1) % 63;
    }
    stl_le_p(buf(CMD) + 16, put);
}

static void response(unsigned fn, unsigned result, unsigned slots) {
    unsigned get = ldl_le_p(buf(CMD) + 32);
    assert(ldl_le_p(buf(STAT) + 32) == put);
    assert(ldl_le_p(buf(STAT) + 16) == (get + slots) % 63);
    uint8_t msg[3 * PAGE];
    for (unsigned i = 0; i < slots; i++) {
        memcpy(msg + i * PAGE, buf(STAT + 1 + get), PAGE);
        get = (get + 1) % 63;
    }
    assert(ldl_le_p(msg + 36) == received++);
    assert(ldl_le_p(msg + 40) == slots);
    assert(ldl_le_p(msg + 60) == fn && ldl_le_p(msg + 64) == result);
    assert(!checksum(msg, 48 + ldl_le_p(msg + 56)));
    stl_le_p(buf(CMD) + 32, get);
}

static void boot_pages(uint32_t* request, bool tagged) {
    memset(ram, 0, PAGES * PAGE);
    request[213] = pa(BOOT);
    request[214] = pa(BOOT) >> 32;
    if (tagged) {
        stl_le_p(buf(BOOT), 0x20434d46);
        stw_le_p(buf(BOOT) + 4, 256);
    }
    uint8_t* desc = buf(BOOT) + (tagged ? 64 : 8);
    uint8_t* libos = buf(BOOT) + (tagged ? 128 : 40);
    stl_le_p(desc, 1);
    stl_le_p(desc + 4, 256);
    stq_le_p(desc + 8, pa(WPR));
    desc[28] = 1;
    stl_le_p(libos, 2);
    stq_le_p(libos + 8, pa(REGIONS));
    stq_le_p(buf(WPR), UINT64_C(0xdc3aae21371a60b3));
    stq_le_p(buf(WPR) + 8, 1);
    stq_le_p(buf(WPR) + 16, pa(RADIX));
    stq_le_p(buf(WPR) + 24, PAGE);
    for (unsigned i = RADIX; i < RADIX + 3; i++) {
        stq_le_p(buf(i), pa(i + 1));
    }
    stq_le_p(buf(REGIONS), UINT64_C(0x524d41524753));
    stq_le_p(buf(REGIONS) + 8, pa(ARGS));
    stq_le_p(buf(REGIONS) + 16, PAGE);
    buf(REGIONS)[24] = buf(REGIONS)[25] = 1;
    for (unsigned i = 0; i < (tagged ? 193 : 129); i++) {
        stq_le_p(buf(PAGES_TABLE) + i * 8, pa(PAGES_TABLE + i));
    }
    stl_le_p(buf(CMD) + 4, PAGE * 64);
    stl_le_p(buf(CMD) + 8, PAGE);
    stl_le_p(buf(CMD) + 12, 63);
}

static void bootstrap(void) {
    uint32_t request[215] = {(860u << 16) | 2};
    boot_pages(request, false);
    stq_le_p(buf(ARGS), pa(PAGES_TABLE));
    stl_le_p(buf(ARGS) + 8, 129);
    stq_le_p(buf(ARGS) + 16, PAGE);
    stq_le_p(buf(ARGS) + 24, PAGE * 65);
    stl_le_p(buf(CMD) + 20, 1);
    stl_le_p(buf(CMD) + 24, 32);
    stl_le_p(buf(CMD) + 28, PAGE);
    uint8_t data[968] = {0};
    enqueue(72, data, sizeof(data));
    stl_le_p(data, 8);
    enqueue(73, data, 8);
    store(CFG + PCI_COMMAND, PCI_COMMAND_MEMORY, 2);
    assert(fsp(0x14, request, 215) == 0xa1);
    store(CFG + PCI_COMMAND, ENABLE, 2);
    buf(CMD + 1)[32] ^= 1;
    assert(fsp(0x14, request, 215) == 0xa1);
    buf(CMD + 1)[32] ^= 1;
    /* Firmware may start before the driver publishes either init RPC. */
    stl_le_p(buf(CMD) + 16, 0);
    assert(!fsp(0x14, request, 215));
    assert(!ldl_le_p(buf(STAT) + 16));
    stl_le_p(buf(CMD) + 16, 1);
    store(regs + 0x110c00, 0, 4);
    assert(!ldl_le_p(buf(STAT) + 16));
    stl_le_p(buf(CMD) + 16, put);
    store(regs + 0x110c00, 0, 4);
    assert(load(regs + 0x111388, 4) == 0x80);
    response(0x1001, 0, 1);
}

/* R620 uses register counters and unencrypted MCTP messages. Build
 * independent wire records so this runs without any NVIDIA packages. */
static uint8_t* message(uint8_t* p, unsigned type, unsigned payload) {
    memset(p, 0, 24 + payload);
    stl_le_p(p, 0x4d435450);
    stl_le_p(p + 4, 24 + payload);
    stl_le_p(p + 8, 0xc0000001);
    stl_le_p(p + 12, (type << 24) | 0x10de7e);
    stl_le_p(p + 16, payload);
    return p + 24;
}

static unsigned submit_record(unsigned head, unsigned fn, unsigned id, unsigned len,
                              const void* payload, unsigned extra) {
    uint8_t msg[16 * PAGE] = {0};
    assert(len + extra <= sizeof(msg) - 56);
    uint8_t* rpc = message(msg, 0x25, 32 + len);
    stl_le_p(rpc, 0x03000000);
    stl_le_p(rpc + 4, 0x43505256);
    stl_le_p(rpc + 8, 32 + len);
    stl_le_p(rpc + 12, fn);
    stl_le_p(rpc + 24, id);
    if (payload) {
        memcpy(rpc + 32, payload, len + extra);
    } else if (fn == 76) {
        stl_le_p(rpc + 32 + 8, 0x20800a22); /* GLOBAL_SM_ORDER */
        stl_le_p(rpc + 32 + 16, 81952);
    }
    unsigned slots = (len + 56 + PAGE - 1) / PAGE;
    for (unsigned i = 0; i < slots; i++) {
        memcpy(buf(CMD + 1 + (head + i) % 63), msg + i * PAGE, PAGE);
    }
    store(regs + 0x110c00, head + slots, 4);
    assert(load(regs + 0x110c04, 4) == head + slots);
    return slots;
}

/* R620 ALLOC appends parameters outside the RPC payload. The status
 * ring also carries asynchronous events, independently of command GET. */
static uint8_t* rpc_v2(unsigned* head, unsigned fn, const uint8_t* p, unsigned len, unsigned status) {
    unsigned extra = fn == 103 ? ldl_le_p(p + 20) : 0;
    unsigned tail = load(regs + 0x110c80, 4);
    unsigned slots = submit_record(*head, fn, *head, len, p, extra);
    assert(load(regs + 0x110c80, 4) == tail + slots);
    uint8_t* reply = buf(STAT + 1 + tail % 127) + 24;
    assert(ldl_le_p(reply + 12) == fn && ldl_le_p(reply + 16) == status);
    assert(ldl_le_p(reply + 24) == *head);
    *head += slots;
    store(regs + 0x110c84, tail + slots, 4);
    return reply + 32;
}

static void test_gr_topology(unsigned* head) {
    /* R620 combines the active TPC count with SMs per TPC to set
     * the bound returned by %nsmid. Cross-check the independent masks. */
    uint8_t data[40 + 11392] = {0};
    stl_le_p(data + 8, 0x20800a2a); /* KGR_GET_INFO */
    stl_le_p(data + 16, 4032);
    const uint8_t* info = rpc_v2(head, 76, data, 40 + 4032, 0) + 40;
    unsigned tpcs = ldl_le_p(info + 9 * 8 + 4);
    assert(ldl_le_p(info + 20 * 8 + 4) == 1);
    assert(tpcs == 4 && ldl_le_p(info + 23 * 8 + 4) == tpcs);
    assert(ldl_le_p(info + 42 * 8 + 4) >= tpcs);
    assert(tpcs * ldl_le_p(info + 32 * 8 + 4) == 8);

    stl_le_p(data + 8, 0x20800a26); /* KGR_GET_FLOORSWEEPING_MASKS */
    stl_le_p(data + 16, 11392);
    const uint8_t* masks = rpc_v2(head, 76, data, sizeof(data), 0) + 40;
    uint32_t enabled = ldl_le_p(masks + 4);
    assert(enabled == (1u << tpcs) - 1);
    assert(ldl_le_p(masks + 4 + 64 * 4) == tpcs);

    stl_le_p(data + 8, 0x20803801); /* GRMGR_GET_GR_FS_INFO */
    stl_le_p(data + 16, 1928);
    const uint16_t types[] = {1, 3, 4, 3, 12};
    stw_le_p(data + 40, ARRAY_SIZE(types));
    for (unsigned i = 0; i < ARRAY_SIZE(types); i++) {
        stw_le_p(data + 48 + i * 20, types[i]);
    }
    stl_le_p(data + 48 + 3 * 20 + 8, 1); /* absent GPC */
    const uint8_t* q = rpc_v2(head, 76, data, 40 + 1928, 0) + 48;
    assert(ldl_le_p(q + 8) == 1);
    assert(ldl_le_p(q + 20 + 12) == enabled);
    assert(ldl_le_p(q + 40 + 12) == 1);
    assert(ldl_le_p(q + 60 + 4) == 0x1f);
    assert(!ldl_le_p(q + 80 + 12) && ldl_le_p(q + 80 + 16) == 1);
}

static void alloc_v2(unsigned* head, uint32_t parent, uint32_t handle, uint32_t type,
                     const uint8_t* args, unsigned size, unsigned status) {
    uint8_t data[32 + 368] = {1};
    assert(size <= sizeof(data) - 32);
    stl_le_p(data + 4, parent);
    stl_le_p(data + 8, handle);
    stl_le_p(data + 12, type);
    stl_le_p(data + 20, size);
    if (size) {
        memcpy(data + 32, args, size);
    }
    rpc_v2(head, 103, data, 32, status);
}

/* Trigger a terminal FIFO error by ringing a channel with no page
 * directory. No internal GPU objects are involved in the test. */
static void fifo_error(unsigned* head, unsigned id, bool notify) {
    uint8_t channel[368] = {0}, schedule[43] = {1};
    stl_le_p(channel + 16, 8);
    stl_le_p(channel + 136, 1);
    stl_le_p(channel + 140, id);
    stq_le_p(channel + 176, 0x8000);
    stl_le_p(channel + 192, 2);
    alloc_v2(head, 2, id, 0xc96f, channel, sizeof(channel), 0);
    stl_le_p(schedule + 4, id);
    stl_le_p(schedule + 8, 0xa06f0103);
    stl_le_p(schedule + 16, 3);
    schedule[40] = 1;
    rpc_v2(head, 76, schedule, sizeof(schedule), 0);
    unsigned tail = load(regs + 0x110c80, 4);
    store(regs + 0x10fd40, 0, 4);
    store(regs + 0x70808c, 1, 4);
    store(regs + 0x810090, id, 4);
    machine_run_events(&machine, ++now);
    assert(load(regs + 0x110c80, 4) == tail + notify);
    assert(load(regs + 0x110008, 4) == (notify ? 64 : 0));
    assert((load(regs + 0xb81000, 4) & 1) == notify);
    if (notify) {
        uint8_t* reply = buf(STAT + 1 + tail % 127) + 24;
        assert(ldl_le_p(reply + 12) == 0x1003 && !ldl_le_p(reply + 16));
        assert(ldl_le_p(reply + 32) == 1 && ldl_le_p(reply + 36) == 9);
        store(regs + 0x110004, 64, 4);
        store(regs + 0xb81000, 1, 4);
        store(regs + 0x110c84, tail + 1, 4);
    }
}

static void test_event_buffers(unsigned* head) {
    alloc_v2(head, 0, 0, 0, NULL, 0, 0);
    alloc_v2(head, 1, 2, 0x80, NULL, 0, 0);
    alloc_v2(head, 2, 3, 0x2080, NULL, 0, 0);
    alloc_v2(head, 3, 4, 0x208f, NULL, 0, 0);
    uint8_t params[48] = {1};
    stl_le_p(params + 4, 4);
    stl_le_p(params + 8, 0x208f1105);
    stl_le_p(params + 16, 8);
    stq_le_p(params + 40, UINT64_MAX);
    assert(!ldq_le_p(rpc_v2(head, 76, params, sizeof(params), 0) + 40));

    uint8_t memory[80] = {1};
    stl_le_p(memory + 4, 2);
    stl_le_p(memory + 8, 5);
    stl_le_p(memory + 12, 0x81);
    stq_le_p(memory + 32, PAGE);
    stl_le_p(memory + 40, 1);
    stl_le_p(memory + 44, PAGE);
    stl_le_p(memory + 56, 1 << 16);
    stq_le_p(memory + 64, pa(202) >> 12);
    rpc_v2(head, 4, memory, 71, 0x56); /* truncated PTE */
    rpc_v2(head, 4, memory, 72, 0);
    rpc_v2(head, 4, memory, 72, 0x56); /* duplicate handle */
    stl_le_p(memory + 8, 6);
    /* Split the first record between physical pages 203 and 208. */
    stl_le_p(memory + 20, PAGE - 40);
    stq_le_p(memory + 32, PAGE + 40);
    stl_le_p(memory + 16, 0x10); /* noncontiguous */
    rpc_v2(head, 4, memory, 72, 0x56);
    stl_le_p(memory + 40, 2);
    stl_le_p(memory + 56, 2 << 16);
    stq_le_p(memory + 64, pa(203) >> 12);
    stq_le_p(memory + 72, UINT64_MAX);
    rpc_v2(head, 4, memory, 80, 0x56);
    stq_le_p(memory + 72, pa(208) >> 12);
    rpc_v2(head, 4, memory, 80, 0);
    /* A single PTE can describe multiple contiguous system pages. */
    stl_le_p(memory + 8, 7);
    stl_le_p(memory + 20, 0);
    stq_le_p(memory + 32, 2 * PAGE);
    stl_le_p(memory + 16, 0);
    stl_le_p(memory + 40, 1);
    stl_le_p(memory + 56, 1 << 16);
    stq_le_p(memory + 64, pa(PAGES - 1) >> 12);
    rpc_v2(head, 4, memory, 72, 0x56);
    stq_le_p(memory + 64, pa(205) >> 12);
    rpc_v2(head, 4, memory, 72, 0);

    uint8_t ring[72] = {0}, bind[104] = {8, 0, 0, 0, 1};
    stl_le_p(ring + 16, 112);
    stl_le_p(ring + 20, 37); /* More space than the record buffer. */
    stl_le_p(ring + 32, 224);
    stl_le_p(ring + 36, 2);
    stl_le_p(ring + 52, 3);
    stl_le_p(ring + 60, 5);
    stl_le_p(ring + 64, 6);
    stl_le_p(ring + 68, 7);
    alloc_v2(head, 1, 8, 0x90cd, ring, sizeof(ring), 0x56);
    stl_le_p(ring + 20, 3);
    alloc_v2(head, 1, 8, 0x90cd, ring, sizeof(ring), 0);
    stq_le_p(bind + 32, UINT64_MAX);
    alloc_v2(head, 1, 9, 0x90d0, bind, sizeof(bind), 0x56); /* disabled */
    stl_le_p(params + 4, 8);
    stl_le_p(params + 8, 0x90cd0101);
    stl_le_p(params + 40, 1);
    stl_le_p(params + 44, 1);
    rpc_v2(head, 76, params, sizeof(params), 0);
    alloc_v2(head, 1, 9, 0x90d0, bind, sizeof(bind), 0);
    stl_le_p(params + 8, 0x90cd0102);
    stl_le_p(params + 40, 3);
    rpc_v2(head, 76, params, sizeof(params), 0x56);
    stl_le_p(params + 40, 0);
    stl_le_p(params + 44, 225);
    rpc_v2(head, 76, params, sizeof(params), 0x56);

    fifo_error(head, 10, true);
    assert(ldl_le_p(buf(202) + 4) == 1 && ldq_le_p(buf(202) + 8) == 1);
    uint8_t *rec = buf(203) + PAGE - 40, *tail = buf(208);
    assert(ldl_le_p(rec) == 0x10011 && ldl_le_p(rec + 4) == 64);
    assert(ldq_le_p(rec + 8) == 0x0200000000000001ULL && ldq_le_p(rec + 16) == 1);
    assert(lduw_le_p(tail + 8) == 9 && lduw_le_p(tail + 10) == 69);
    assert(ldl_le_p(tail + 24) == 1 && tail[36] == 1 && !tail[37]);
    assert(ldl_le_p(buf(205)) == 0x1008001 && ldl_le_p(buf(205) + 8) == 69);
    assert(!memcmp(buf(205) + 12, "channel=10 ", 11));
    assert(!ldq_le_p(buf(204))); /* No write into the hole. */

    fifo_error(head, 11, false); /* Coalesce until UPDATE_GET. */
    fifo_error(head, 12, false); /* Full, keep oldest. */
    assert(ldl_le_p(buf(202) + 4) == 2 && ldq_le_p(buf(202) + 8) == 2);
    assert(ldq_le_p(rec + 16) == 1);
    assert(ldl_le_p(tail + 72 + 4) == 128 && !ldl_le_p(tail + 184));
    stl_le_p(params + 40, 2);
    stl_le_p(params + 44, 128);
    rpc_v2(head, 76, params, sizeof(params), 0);
    assert(!ldq_le_p(buf(202) + 8));
    fifo_error(head, 13, true); /* Wrap record PUT. */
    assert(!ldl_le_p(buf(202) + 4) && ldl_le_p(tail + 184 + 4) == 192);
    fifo_error(head, 14, false); /* Wrap VARDATA with its start flag. */
    assert(ldl_le_p(buf(202) + 4) == 1 && ldl_le_p(rec + 4) == 65);
    assert(!memcmp(buf(205) + 12, "channel=14 ", 11));

    uint8_t release[16] = {1};
    stl_le_p(release + 8, 6);
    rpc_v2(head, 10, release, sizeof(release), 0);
    fifo_error(head, 15, false);
    assert(ldl_le_p(buf(202) + 4) == 1);
    stl_le_p(params + 8, 0x90cd0101);
    stl_le_p(params + 40, 1);
    stl_le_p(params + 44, 1);
    rpc_v2(head, 76, params, sizeof(params), 0x56);
}

static void test_msgq_v2(bool malformed) {
    uint32_t request[215] = {(860u << 16) | 2};
    boot_pages(request, true);
    uint8_t* args = buf(ARGS);
    stl_le_p(args, 0x20505347);
    stw_le_p(args + 4, 200);
    stq_le_p(args + 24, pa(PAGES_TABLE));
    stq_le_p(args + 32, PAGE);
    stq_le_p(args + 40, PAGE * 65);
    stl_le_p(args + 48, 24);
    stl_le_p(args + 52, PAGE);
    stl_le_p(args + 56, 16 * PAGE);
    stl_le_p(args + 60, 4);
    stl_le_p(args + 64, 12);
    stl_le_p(args + 68, 193);
    stl_le_p(buf(CMD), 2);
    stl_le_p(buf(CMD) + 16, PAGE);
    /* An invalid element size must fail before publishing a status ring. */
    stl_le_p(args + 52, 0);
    assert(fsp(0x14, request, 215) == 0xa1 && !ldl_le_p(buf(STAT)));
    stl_le_p(args + 52, PAGE);
    assert(!fsp(0x14, request, 215));
    assert(ldl_le_p(buf(STAT)) == 2 && ldl_le_p(buf(STAT) + 12) == 127);

    uint8_t* init = message(buf(CMD + 1), 0x26, 40 + 64);
    stl_le_p(init, 0x10001);
    stl_le_p(init + 4, 64);
    stq_le_p(init + 8, UINT64_C(0x100000001));
    stl_le_p(init + 16, 48 * 1024);
    uint8_t* kv = init + 40;
    stl_le_p(kv, 0x20001010); /* GPU_PHYS_ADDR and three following keys */
    stl_le_p(kv + 4, 4);
    stq_le_p(kv + 8, regs);
    stq_le_p(kv + 24, inst);
    stl_le_p(kv + 40, 0x30001101); /* KERNEL_DRIVER_VERSION_STRING */
    /* Preserve the protocol while varying the opaque driver build ID. */
    static const char driver[] = "test-build";
    stl_le_p(kv + 44, sizeof(driver) - malformed);
    memcpy(kv + 48, driver, sizeof(driver));
    store(regs + 0x110c00, 1, 4);
    if (malformed) {
        assert(!load(regs + 0x110c04, 4) && !load(regs + 0x110c80, 4));
        return;
    }
    assert(load(regs + 0x110c04, 4) == 1 && load(regs + 0x110c80, 4) == 1);
    uint8_t* reply = buf(STAT + 1) + 24;
    assert(ldl_le_p(reply) == 0x01010001 && !ldl_le_p(reply + 16));
    assert(ldq_le_p(reply + 8) == ldq_le_p(init + 8));
    assert(ldl_le_p(reply + 40) == 0x30002000);
    assert(!strcmp((char*)reply + 48, "NVIDIA B200"));
    store(regs + 0x110c84, 1, 4);

    /* Seven controls wrap both rings. The first record must wait for
     * its continuation. Check the SM count in the third response page. */
    unsigned head = 1;
    for (unsigned id = 1; id < 15; id += 2) {
        submit_record(head, 76, id, 65480, NULL, 0);
        assert(load(regs + 0x110c80, 4) == head);
        submit_record(head + 16, 71, id + 1, 16512, NULL, 0);
        assert(load(regs + 0x110c80, 4) == head + 21);
        uint8_t* first = buf(STAT + 1 + head % 127) + 24;
        uint8_t* next = buf(STAT + 1 + (head + 16) % 127) + 24;
        assert(ldl_le_p(first + 12) == 76 && ldl_le_p(first + 24) == id);
        assert(ldl_le_p(next + 12) == 71 && ldl_le_p(next + 24) == id + 1);
        assert(!ldl_le_p(first + 16) && !ldl_le_p(next + 16));
        /* R620 carries 512 twenty-byte SM records before the counts. */
        const uint8_t* counts = buf(STAT + 1 + (head + 2) % 127) + 96 + 2048;
        assert(lduw_le_p(counts) == 8 && lduw_le_p(counts + 2) == 4);
        for (unsigned i = 0; i < 8; i++) {
            const uint8_t* sm = first + 72 + i * 20;
            assert(lduw_le_p(sm) == 0 && lduw_le_p(sm + 2) == i / 2);
            assert(lduw_le_p(sm + 4) == i % 2 && lduw_le_p(sm + 6) == i / 2);
            assert(lduw_le_p(sm + 12) == i / 2 && lduw_le_p(sm + 18) == i / 2);
        }
        head += 21;
        store(regs + 0x110c84, head, 4);
    }
    test_gr_topology(&head);
    test_event_buffers(&head);
    store(regs + 0x110c00, head + 64, 4);
    assert(load(regs + 0x111388, 4) == 0x10);
}

static void test_ring(void) {
    uint8_t data[40 + 8204] = {0};
    /* The ABI must be negotiated before reading the matching layout. */
    enqueue(65, data, 1792);
    store(regs + 0x110c00, 0, 4);
    response(65, 0x56, 1);
    stl_le_p(data, 45);
    stl_le_p(data + 4, 4);
    enqueue(1, data, 792);
    store(regs + 0x110c00, 0, 4);
    response(1, 0x56, 1);
    stl_le_p(data + 4, 3);
    enqueue(1, data, 792);
    store(regs + 0x110c00, 0, 4);
    response(1, 0, 1);
    enqueue(65, data, 1792);
    store(regs + 0x110c00, 0, 4);
    response(65, 0x56, 1);
    unsigned slot = ldl_le_p(buf(CMD) + 32);
    enqueue(65, data, 1592);
    store(regs + 0x110c00, 0, 4);
    response(65, 0, 1);
    uint8_t* info = buf(STAT + 1 + slot) + 80;
    assert(!ldq_le_p(info) && ldl_le_p(info + 8) == 20);
    assert(!memcmp(info + 12, "AEMU GB100", 10));
    assert(ldq_le_p(info + 24) == 0x41454d5500000008ULL);
    assert(ldl_le_p(info + 320) == 1);
    assert(ldq_le_p(info + 1344) == (256ULL << 30));
    assert(!strcmp((char*)info + 1352, "NVIDIA B200"));
    assert(ldq_le_p(info + 1504) == 4096 && ldq_le_p(info + 1512) == 8192);
    assert((uint32_t)ldl_le_p(info + 1536) == 0xc1000001);
    /* Cross the end of each ring with a three-page message. */
    memset(data, 0, sizeof(data));
    stl_le_p(data + 8, 0x20800a41);
    stl_le_p(data + 16, 8204);
    for (unsigned i = 0; i < 42; i++) {
        enqueue(76, data, sizeof(data));
        store(regs + 0x110c00, 0, 4);
        response(76, 0, 3);
    }
    enqueue(0xffff, data, 0);
    store(regs + 0x110c00, 0, 4);
    response(0xffff, 0x56, 1);
}
