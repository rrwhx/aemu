/* End-to-end compute submissions through the PCI register window. */
/* Deliver QMD 4.1 through the register page mapped by the BAR1 root,
 * then verify actual SASS output independently of the CUDA software kit. */
static void test_compute(void) {
    const uint64_t window = regs + 0x700000;
    store(regs + 0x10fd40, 0, 4);
    store(window + 4096, 0x10002, 8);
    store(regs + 0x10fd40, 1, 4);
    store(window + 0x4000 + 7 * 8, 0x30f8d, 8); /* USERMODE doorbell */
    for (unsigned i = 0; i < 4; i++) {
        store(window + 0x4000 + (i + 3) * 8, pa(145 + i) | 5, 8);
    }

    uint8_t channel[368] = {0};
    stq_le_p(channel + 8, 0x1000);
    stl_le_p(channel + 16, 64);
    stl_le_p(channel + 28, 3);
    stl_le_p(channel + 128, 1);
    stq_le_p(channel + 144, 0x1c000);
    stq_le_p(channel + 168, 0x1f000);
    stl_le_p(channel + 184, 2);
    stq_le_p(channel + 248, pa(149));
    stq_le_p(channel + 256, 16);
    stl_le_p(channel + 264, 1);
    alloc_object(2, 6, 0xc96f, channel);
    alloc_object(6, 7, 0xcdc0, NULL);
    uint8_t schedule[] = {1, 0, 0};
    control(6, 0xa06f0103, schedule, sizeof(schedule));

    uint8_t *qmd = buf(145), *cb = buf(146), *data = buf(148);
    stl_le_p(qmd, 2 << 23);
    stl_le_p(qmd + 40, 3); /* one-word release */
    stl_le_p(qmd + 52, 1);
    stl_le_p(qmd + 72, 0x41);
    stq_le_p(qmd + 80, 0x6300);
    stl_le_p(qmd + 88, 12345);
    stl_le_p(qmd + 128, 2);
    stl_le_p(qmd + 132, 1);
    stl_le_p(qmd + 136, 1);
    stl_le_p(qmd + 144, 16 | (1 << 16));
    stl_le_p(qmd + 148, 1);
    stq_le_p(qmd + 152, 0x5000);
    stq_le_p(qmd + 192, (64ULL << 51) | (0x4000 >> 6));
    stl_le_p(cb + 0x360, 16);
    stq_le_p(cb + 0x380, 0x6000);
    stq_le_p(cb + 0x388, 0x6100);
    stq_le_p(cb + 0x390, 0x6200);
    stl_le_p(cb + 0x398, 31);
    for (unsigned i = 0; i < ARRAY_SIZE(vecadd_code); i++) {
        stq_le_p(buf(147) + i * 8, vecadd_code[i]);
    }
    for (unsigned i = 0; i < 32; i++) {
        stl_le_p(data + 0x100 + i * 4, 0x3f800000);
        stl_le_p(data + 0x200 + i * 4, 0x40000000);
    }
    for (unsigned i = 0; i < 3; i++) {
        stl_le_p(data + 0x450 + 4 * i, 41 + i);
    }
    /* Register a C365 buffer and count system-memory references.
     * One 64 KiB region covers the program and its data. */
    uint8_t access[520] = {0};
    stl_le_p(access + 4, 32 * PAGE);
    for (unsigned i = 0; i < 32; i++) {
        stq_le_p(access + 8 + 8 * i, pa(170 + i));
    }
    control(2, 0x20800a1d, access, sizeof(access));
    store(regs + 0xb83100, 0x80100002, 4);
    store(regs + 0xb83108, 1, 4);
    assert(load(regs + 0xb83110, 4) == 4096);
    /* Adjacent GPU pages with disjoint physical backing. */
    store(window + 0x4040, pa(166) | 5, 8);
    store(window + 0x4048, pa(168) | 5, 8);
    uint32_t push[] = {
        0x20010000,
        0xcdc0,
        0x20010040,
        0xabc,
        0x200105a6,
        0x1000, /* NOP, invalidate shader caches */
        0x20040060,
        5,
        1,
        0,
        0x8fff,
        0x2001006c,
        0x41,
        0x6002006d,
        0x44332211,
        0xaabbcc55,
        0x200100a2,
        0x10041,
        /* Upload macro 2 at instruction 4. Load count and value into
         * R3 and R2, select LOAD_INLINE_DATA, loop, emit R2, then stop. */
        0x20010045,
        4,
        0x600f0046,
        0x00140003,
        0x1d10001b,
        0x71c18300,
        0x00000003,
        0x18c00000,
        0xb03c5f00,
        0x00200003,
        0x18c00000,
        0x302c0300,
        0x00000003,
        0x18c00000,
        0x318c0301,
        0x00000003,
        0x18c00000,
        0x318c0300,
        0x20020047,
        2,
        4,
        0x20040060,
        12,
        1,
        0,
        0x6400,
        0x2001006c,
        0x41,
        0xa0020e04,
        3,
        0xffeeddcc,
        /* Macro 1 receives a source address, then a count in a separate
         * packet. Set the two address words, request FIFO reads, wait and
         * loop over the returned data. The destination is inline DMA. */
        0x20010045,
        12,
        0x60180046,
        0x00000003,
        0x1d180000,
        0x31c10300,
        0x00540003,
        0x02c00455,
        0x31c00300,
        0x2a200003,
        0x00c00056,
        0x303c0300,
        0x00000007,
        0x18c00400,
        0x359c1f00,
        0x001801b7,
        0x18c00000,
        0xb00c5f00,
        0x00600003,
        0x18c00000,
        0x318c0300,
        0x00000003,
        0x18c00000,
        0x318c0301,
        0x00000003,
        0x18c00000,
        0x318c0300,
        0x20020047,
        1,
        12,
        0x20040060,
        12,
        1,
        0,
        0x6420,
        0x2001006c,
        0x41,
        0x20020e02,
        0,
        0x6450,
        0x20010e03,
        3,
        /* Use a start index and instruction address beyond 64. */
        0x20010045,
        100,
        0x601b0046,
        0x00000003,
        0x18c00001,
        0xf3c08300, /* R1 = parameter + 7 */
        0x00000003,
        0x18c00002,
        0x438c7f00, /* RAM[9] = R1 */
        0x00000003,
        0x18c00002,
        0x71817b00, /* R2 = RAM[9] */
        0x00000003,
        0x18c00000,
        0xf2219b00, /* R3 = R2 * 3 */
        0x0000007b,
        0x18c02000,
        0xb43c7700, /* If R3 == 30, skip the overwrite */
        0x00000003,
        0x18c00000,
        0x31818300, /* R3 = 0 */
        0x00340003,
        0x18c00340,
        0xb03c0300, /* SCRATCH[2] = R3 */
        0x00000003,
        0x18c00340,
        0xb1925b01, /* R4 = STATE(SCRATCH[2]) */
        0x00340003,
        0x18c0001b,
        0x704c0300, /* Emit R4 to inline DMA */
        0x20020047,
        64,
        100,
        0x20040060,
        4,
        1,
        0,
        0x6430,
        0x2001006c,
        0x41,
        0x20010e80,
        3,
        0x200100ad,
        0x30,
        0x200100b0,
        8, /* PREFETCH without scheduling */
        0x200100ad,
        0x30,
        0x200100b0,
        10,
    };
    for (unsigned i = 0; i < ARRAY_SIZE(push); i++) {
        store(window + 0x8000 + 4 * i, push[i], 4);
    }
    store(window + 0x9000, ((uint64_t)ARRAY_SIZE(push) << 42) | (1ULL << 41), 8);
    store(window + 0xf08c, 1, 4);
    uint64_t bar1 = load(CFG + PCI_BASE_ADDRESS_1, 4) & ~15u;
    /* R620 uses the same USERMODE PTE through PCI BAR3. */
    store(inst + 0x7090, 2, 4);
    for (unsigned i = 0; i < 10; i++) {
        machine_run_events(&machine, ++now);
    }
    for (unsigned i = 0; i < 3; i++) {
        assert(ldl_le_p(data + 0x400 + 4 * i) == 0xffeeddcc);
        assert(ldl_le_p(data + 0x420 + 4 * i) == 41 + i);
    }
    assert(buf(166)[4095] == 0x11 && ldl_le_p(buf(168)) == 0x55443322);
    assert(!buf(167)[0] && !buf(168)[4]);
    assert(!ldl_le_p(data + 0x40c));
    assert(ldl_le_p(data + 0x430) == 30);
    assert(ldl_le_p(data + 0x300) == 12345);
    for (unsigned i = 0; i < 31; i++) {
        assert(ldl_le_p(data + i * 4) == 0x40400000);
    }
    assert(!ldl_le_p(data + 31 * 4));

    uint8_t* notice = buf(170);
    assert(load(regs + 0xb83118, 4) == 1 && (load(regs + 0xb81008, 4) & 2));
    assert((ldq_le_p(notice) & ~0xfffULL) == 0x1c000 && !ldq_le_p(notice + 8));
    assert(ldl_le_p(notice + 16) && ldl_le_p(notice + 24) == 2);
    assert(ldl_le_p(notice + 28) == 0x98000000u);
    store(regs + 0xb81008, 2, 4);
    store(regs + 0xb83114, 0, 4);
    assert(load(regs + 0xb81008, 4) & 2); /* Reassert an undrained buffer. */
    store(regs + 0xb83114, 1, 4);
    store(regs + 0xb81008, 2, 4);
    uint32_t clear[] = {0x2002000c, ldl_le_p(notice + 20), 0xb0000003};
    copy_push(window, clear, ARRAY_SIZE(clear));
    machine_run_events(&machine, ++now);
    /* Submit a held join followed by two predecessors. Each predecessor
     * adds seven to the same semaphore. Only the last one unlocks the
     * join, which adds another 17 exactly once. */
    for (unsigned i = 1; i <= 3; ++i) {
        uint8_t* q = qmd + 512 * i;
        memcpy(q, qmd, 384);
        stq_le_p(q + 80, 0x6304);
        stl_le_p(q + 88, i == 1 ? 17 : 7);
        stw_le_p(q + 40, 0x13);
        if (i == 1) {
            stl_le_p(q, (1u << 30) | (2 << 23) | 2);
        } else {
            q[46] = 9; /* DECREMENT_DEPENDENCE */
            stl_le_p(q + 56, 0x32);
        }
    }
    uint32_t graph[] = {
        0x200100ad,
        0x32,
        0x200100b0,
        10,
        0x200100ad,
        0x34,
        0x200100b0,
        10,
        0x200100ad,
        0x36,
        0x200100b0,
        10,
    };
    for (unsigned i = 0; i < ARRAY_SIZE(graph); i++) {
        store(window + 0x8000 + 4 * i, graph[i], 4);
    }
    store(window + 0x9008, (uint64_t)ARRAY_SIZE(graph) << 42, 8);
    store(window + 0xf08c, 2, 4);
    store(bar1 + 0x7090, 2, 4);
    machine_run_events(&machine, ++now);
    assert(!ldl_le_p(data + 0x304));
    machine_run_events(&machine, ++now);
    assert(ldl_le_p(data + 0x304) == 7);
    machine_run_events(&machine, ++now);
    assert(ldl_le_p(data + 0x304) == 14);
    machine_run_events(&machine, ++now);
    assert(ldl_le_p(data + 0x304) == 31);
    assert(load(regs + 0xb83118, 4) == 2);
    store(regs + 0xb83114, 2, 4);
    store(regs + 0xb81008, 2, 4);
    control(2, 0x20800a1e, access, 4);

    /* The program and its arrays straddle a 2 MiB boundary but belong
     * to one 16 MiB counter. Do not duplicate a notification on the
     * second buffer just because an address changed bit 21. */
    for (unsigned bank = 0; bank < 2; bank++) {
        stl_le_p(access, bank);
        for (unsigned i = 0; i < 32; i++) {
            stq_le_p(access + 8 + 8 * i, pa(170 + bank * 32 + i));
        }
        control(2, 0x20800a1d, access, sizeof(access));
        store(regs + 0xb83100 + 0x100 * bank, 0x80120001, 4);
        store(regs + 0xb83108 + 0x100 * bank, 1, 4);
    }
    store(window + 0x3018, 0x14002, 8);
    for (unsigned i = 0; i < 3; i++) {
        stq_le_p(cb + 0x380 + 8 * i, 0x206000 + i * 256);
    }

    /* Graph replay may start with a zero-work GRID_CTA. Its release and
     * outgoing edge run exactly once, without fetching a kernel at PC 0. */
    uint8_t* marker = qmd + 4 * 512;
    stl_le_p(marker, 2 << 23);
    stw_le_p(marker + 40, 0x13);
    marker[46] = 3; /* SCHEDULE */
    stl_le_p(marker + 56, 0x30);
    marker[72] = 0x41;
    stq_le_p(marker + 80, 0x6304);
    stl_le_p(marker + 88, 1);
    stl_le_p(marker + 144, 1 | (1 << 16));
    stl_le_p(marker + 148, 1);
    stl_le_p(data + 0x300, 0);
    store(window + 0x8004, 0x38, 4);
    /* Fetch the pushbuffer through the second PDE (VA bit 56). */
    store(window + 0x6008, 0x10002, 8);
    store(window + 0x9010, (4ULL << 32) | (1u << 24), 8); /* SET_PB_SEGMENT_EXTENDED_BASE */
    store(window + 0x9018, 4ULL << 42, 8);
    store(window + 0xf08c, 4, 4);
    store(bar1 + 0x7090, 2, 4);
    for (unsigned i = 0; i < 4; i++) {
        machine_run_events(&machine, ++now);
    }
    assert(ldl_le_p(data + 0x304) == 32);
    assert(ldl_le_p(data + 0x300) == 12345);

    assert(load(regs + 0xb83118, 4) == 1 && !load(regs + 0xb83218, 4));
    for (unsigned bank = 0; bank < 2; bank++) {
        stl_le_p(access, bank);
        control(2, 0x20800a1e, access, 4);
    }
    store(regs + 0xb81008, 2, 4);
    store(window + 0x3018, 0, 8);
    for (unsigned i = 0; i < 3; i++) {
        stq_le_p(cb + 0x380 + 8 * i, 0x6000 + i * 256);
    }

    /* R580 receives the first missing mapping on its C369 replayable
     * fault ring. A read-only leaf permits the two input loads, but the
     * store must not change destination data before the replay command. */
    uint8_t fault_ring[2064] = {0};
    stl_le_p(fault_ring + 8, 16 * PAGE);
    for (int i = 0; i < 16; i++) {
        stq_le_p(fault_ring + 16 + 8 * i, pa(150 + i));
    }
    control(2, 0x20800a9b, fault_ring, sizeof(fault_ring));
    store(regs + 0xb81208, 1, 4);
    store(regs + 0xb81608, 2, 4);
    store(window + 0x4028, 0, 8); /* Code page missing on the first issue. */
    store(window + 0x4030, pa(148) | 0x25, 8);
    stl_le_p(data, 0);
    store(window + 0x8004, 0x30, 4);
    store(window + 0x9020, 4ULL << 42, 8);
    stl_le_p(data + 0x300, 0);
    store(window + 0xf08c, 5, 4);
    store(bar1 + 0x7090, 2, 4);
    /* The fetch faults before any instruction runs. Restore just the
     * executable page, then replay into a second, write-protection fault. */
    uint32_t replay[] = {0x2004000a, 0, 0, 0x84, 0x50000000};
    for (unsigned fault = 0; fault < 2; ++fault) {
        for (unsigned i = 0; i < 4; i++) {
            machine_run_events(&machine, ++now);
        }
        const uint8_t* entry = buf(150) + fault * 32;
        assert(load(regs + 0xb8302c, 4) == fault + 1 && load(regs + 0xb81008, 4) == 1);
        assert(ldq_le_p(entry) == 0x1c000 && ldq_le_p(entry + 8) == (fault ? 0x6000 : 0x5000));
        assert(ldl_le_p(entry + 24) == 384);
        assert(ldl_le_p(entry + 28) == (fault ? 0xc0010086u : 0xc0000082u));
        assert(!ldl_le_p(data) && !ldl_le_p(data + 0x300));
        store(regs + 0xb83028, 0xc0000001u + fault, 4);
        assert(load(regs + 0xb83028, 4) == fault + 1);
        store(regs + 0xb81008, 1, 4);
        store(window + 0x4028 + 8 * fault, pa(147 + fault) | 5, 8);
        machine_run_events(&machine, ++now);
        assert(!ldl_le_p(data));
        copy_push(window, replay, ARRAY_SIZE(replay));
    }
    for (unsigned i = 0; i < 4; i++) {
        machine_run_events(&machine, ++now);
    }
    assert(ldl_le_p(data) == 0x40400000 && ldl_le_p(data + 0x300) == 12345);

    /* A drained queue stays idle on upload. Two completion edges
     * increment PUT before dispatch, so one service CTA sees two items. */
    const uint64_t service[] = {
        0x00006308000c7802,
        0x00000f00, /* MOV R12, 0x6308 */
        0x0000000000077919,
        0x00002900, /* S2R R7, SR_CirQueueIncrMinusOne */
        0x000000070c007986,
        0x0c101906, /* STG.E [R12.64], R7 */
        0x0000000000087919,
        0x00006100, /* S2R R8, SR_CIRCULARQUEUEENTRYINDEX */
        0x000008080c007986,
        0x0c101906, /* STG.E [R12.64+8], R8 */
        0x794d,
        0x03800000,
    };
    for (unsigned i = 0; i < ARRAY_SIZE(service); i++) {
        stq_le_p(buf(147) + 0x200 + i * 8, service[i]);
    }
    uint8_t* queue = qmd + 5 * 512;
    memcpy(queue, qmd, 384);
    stl_le_p(queue, 0);
    stl_le_p(queue + 4, 64);
    stl_le_p(queue + 40, 0);
    stl_le_p(queue + 144, 1 | (1 << 16));
    stq_le_p(queue + 152, 0x5200);
    queue[267] = 1; /* log2(entries per CTA) */
    stl_le_p(queue + 380, 63);
    /* R620 graph markers can retain the block shape with zero CTAs
     * in X. Both completion edges must still be delivered. */
    stl_le_p(marker + 132, 1);
    stl_le_p(marker + 136, 1);
    stl_le_p(marker + 144, 256 | (1 << 16));
    marker[46] = 0x21; /* Two INCREMENT_PUT links, action zero. */
    stl_le_p(marker + 56, 0x3a);
    stl_le_p(marker + 60, 0x3a);
    uint32_t signal[] = {
        0x200100ad,
        0x3a,
        0x200100b0,
        3,
        0x200100ad,
        0x38,
        0x200100b0,
        3,
        0x200106c3,
        3, /* REPORT_SEMAPHORE.TRAP */
    };
    for (unsigned i = 0; i < ARRAY_SIZE(signal); i++) {
        store(window + 0x8000 + 4 * i, signal[i], 4);
    }
    store(window + 0x9028, (uint64_t)ARRAY_SIZE(signal) << 42, 8);
    stl_le_p(data + 0x308, UINT32_MAX);
    store(window + 0xf08c, 6, 4);
    store(bar1 + 0x7090, 2, 4);
    for (unsigned i = 0; i < 6; i++) {
        machine_run_events(&machine, ++now);
    }
    assert(ldl_le_p(data + 0x308) == 1);
    assert(load(regs + 0xb81000, 4) & 4); /* GR non-stall vector 2 */
    store(regs + 0xb81000, 4, 4);
    assert(!(load(regs + 0xb81000, 4) & 4));
    assert(ldl_le_p(data + 0x310) == 0);
    /* A producer adds a third item to a held queue. The consumer
     * must wait for both dependencies even though entries are available. */
    stl_le_p(queue, (1u << 30) | 2);
    stl_le_p(queue + 8, 0x7fffffff);
    stl_le_p(queue + 12, 1);
    uint64_t pb = window + 0x8000;
    store(pb, 0x200100ad, 4);
    store(pb + 4, 0x3a, 4);
    store(pb + 8, 0x200100b0, 4);
    store(pb + 12, 3, 4);          /* COPY */
    store(pb + 16, 0x800600b0, 4); /* INCREMENT_PUT */
    store(pb + 20, 0x800700b0, 4); /* DECREMENT */
    store(window + 0x9030, 6ULL << 42, 8);
    store(window + 0xf08c, 7, 4);
    store(bar1 + 0x7090, 2, 4);
    for (unsigned i = 0; i < 6; i++) {
        machine_run_events(&machine, ++now);
    }
    assert(ldl_le_p(data + 0x308) == 1 && ldl_le_p(data + 0x310) == 0);
    /* The first batch consumes slots 63 and 0. The next sees slot 1. */
    store(pb, 0x800700b0, 4);
    store(window + 0x9038, 1ULL << 42, 8);
    store(window + 0xf08c, 8, 4);
    store(bar1 + 0x7090, 2, 4);
    for (unsigned i = 0; i < 6; i++) {
        machine_run_events(&machine, ++now);
    }
    assert(ldl_le_p(data + 0x308) == 0 && ldl_le_p(data + 0x310) == 1);
    assert(ldl_le_p(queue + 8) == 2 && ldl_le_p(queue + 12) == 2);
    assert(ldl_le_p(queue + 20) == 2 && ldl_le_p(queue + 24) == 2);
    assert(ldl_le_p(queue + 376) == 3 && ldl_le_p(queue + 380) == 68);
    test_pending_nodes(window, bar1);
    test_runlist(window);
    test_queue_edges(window);
    test_mme_dma(window);
    test_latches(window);
    test_command_faults(window);

    /* A rejected opcode must post an error, not a success release. */
    memset(buf(147), 0, 16);
    store(window + 0x8000, 0x200100ad, 4);
    store(window + 0x8004, 0x30, 4);
    store(window + 0x8008, 0x200100b0, 4);
    store(window + 0x800c, 10, 4);
    store(window + 0x9048, 4ULL << 42, 8);
    stl_le_p(data + 0x300, 0);
    store(window + 0xf08c, 10, 4);
    store(bar1 + 0x7090, 2, 4);
    for (unsigned i = 0; i < 4; i++) {
        machine_run_events(&machine, ++now);
    }
    assert(!ldl_le_p(data + 0x300));
    assert(ldl_le_p(buf(149) + 8) == 13);
    assert(lduw_le_p(buf(149) + 12) == 1);
    assert(lduw_le_p(buf(149) + 14) == UINT16_MAX);
}
