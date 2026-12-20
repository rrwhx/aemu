/* Runlists, command submission, MME and channel faults. */
static void append_pcas(uint64_t* pb, unsigned page, unsigned action) {
    store(*pb, 0x200100ad, 4);
    store(*pb + 4, page * (PAGE >> 8), 4);
    store(*pb + 8, 0x200100b0, 4);
    store(*pb + 12, action, 4);
    *pb += 16;
}

/* Alias a held, zero-work QMD at distinct GPU addresses. Force queue
 * growth, invalidate the first slot and reuse it for a new address.
 * Each remaining node must add one to the semaphore exactly once. */
static void test_pending_nodes(uint64_t window, uint64_t bar1) {
    enum { NODES = 65,
           FIRST = 32 };
    uint8_t* held = buf(169);
    stl_le_p(held, (1u << 30) | (1 << 23)); /* Held NULL_GRID */
    stw_le_p(held + 40, 0x13);
    held[72] = 0x41;
    stq_le_p(held + 80, 0x630c);
    stl_le_p(held + 88, 1);
    /* Pair addresses that collide throughout table growth. Invalidate
     * one, reuse its slot and schedule the remaining aliases in reverse. */
    unsigned pages[NODES + 1];
    for (unsigned i = 0; i <= NODES; i++) {
        pages[i] = FIRST + i / 2 + (i % 2) * 128;
        store(window + 0x4000 + pages[i] * 8, pa(169) | 5, 8);
    }
    uint64_t pb = window + 0x8000;
    for (unsigned i = 0; i < NODES; i++) {
        append_pcas(&pb, pages[i], 3); /* COPY */
    }
    append_pcas(&pb, pages[0], 1); /* INVALIDATE */
    append_pcas(&pb, pages[NODES], 3);
    for (unsigned i = NODES; i; i--) {
        append_pcas(&pb, pages[i], 2); /* SCHEDULE */
    }
    store(window + 0x9040, ((pb - window - 0x8000) / 4) << 42, 8);
    store(window + 0xf08c, 9, 4);
    store(bar1 + 0x7090, 2, 4);
    for (unsigned i = 0; i < NODES + 8; i++) {
        machine_run_events(&machine, ++now);
    }
    assert(ldl_le_p(buf(148) + 0x30c) == NODES);
}

/* Each channel has its own USERD and GPFIFO. Its first RAM page holds
 * both the eight ring entries and the pushbuffer. All share VA handle 3. */
static unsigned group_id(unsigned index) {
    return 0x100 + index * 3;
}

static uint64_t userd_offset(unsigned index) {
    return 0x80000 + index * PAGE;
}

static unsigned channel_xid(unsigned index) {
    return ldl_le_p(buf(149) + 16 * (index + 1) + 8);
}

static void make_channel(uint64_t window, unsigned index) {
    uint8_t args[368] = {0}, schedule[] = {1, 0, 0};
    unsigned group = group_id(index);
    store(window + 0x4000 + (96 + index) * 8, pa(202 + index) | 5, 8);
    store(window + 0x4000 + (104 + index) * 8, pa(210 + index) | 5, 8);
    stq_le_p(args + 8, (96 + index) * PAGE);
    stl_le_p(args + 16, 8);
    stl_le_p(args + 28, 3);
    stl_le_p(args + 128, 1);
    stq_le_p(args + 144, 0x20000 + index * PAGE);
    stq_le_p(args + 168, userd_offset(index) + 0x10000);
    stl_le_p(args + 184, 2);
    stq_le_p(args + 248, pa(149) + 16 * (index + 1));
    stq_le_p(args + 256, 16);
    stl_le_p(args + 264, 1);
    alloc_object(2, group, 0xa06c, NULL);
    alloc_object(group, group + 1, 0xc96f, args);
    alloc_object(group + 1, group + 2, 0xcdc0, NULL);
    control(group, 0xa06c0101, schedule, sizeof(schedule));
}

static void submit_channel(uint64_t window, unsigned index, const uint32_t* words, unsigned count) {
    uint8_t* ring = buf(202 + index);
    uint64_t userd = window + userd_offset(index) + 0x8c;
    unsigned put = load(userd, 4);
    for (unsigned i = 0; i < count; i++) {
        stl_le_p(ring + 256 + i * 4, words[i]);
    }
    stq_le_p(ring + put * 8, ((uint64_t)count << 42) | ((96 + index) * PAGE + 256));
    store(userd, (put + 1) % 8, 4);
    store(regs + 0x810090, 20 + index, 4);
}

static void kick_grid(uint64_t window, unsigned index, unsigned action) {
    uint32_t push[] = {0x20010000, 0xcdc0, 0x200100ad, (104 + index) << 4, 0x200100b0, action};
    submit_channel(window, index, push, ARRAY_SIZE(push));
}

static void advance(unsigned ticks) {
    while (ticks--) {
        machine_run_events(&machine, ++now);
    }
}

static void test_runlist(uint64_t window) {
    const uint32_t replay[] = {0x2004000a, 0, 0, 0x84, 0x50000000};
    uint8_t* done = buf(148) + 0x380;
    /* Five stalled grids cannot exclude a sixth. First fill the fault
     * ring artificially, then make room for the five deferred records. */
    store(regs + 0xb83028, 3, 4);
    for (unsigned i = 0; i < 6; i++) {
        make_channel(window, i);
        uint8_t* grid = buf(210 + i);
        memcpy(grid, buf(145), 384);
        stq_le_p(grid + 80, 0x6380 + 4 * i);
        stl_le_p(grid + 88, 101 + i);
        stl_le_p(grid + 128, 1);
        stq_le_p(grid + 152, i == 5 ? 0x5250 : 0xc000);
        kick_grid(window, i, 3);
    }
    advance(20);
    assert(ldl_le_p(done + 20) == 106 && load(regs + 0xb8302c, 4) == 2);
    /* The GPU timestamp is sampled in nanoseconds at publication,
     * after the guest frees the blocked entries. */
    store(regs + 0x118df4, 0x1001, 4);
    store(regs + 0xb83028, 2, 4);
    assert(load(regs + 0xb8302c, 4) == 7);
    for (unsigned i = 0; i < 5; i++) {
        assert(!ldl_le_p(done + i * 4));
        const uint8_t* entry = buf(150) + (i + 2) * 32;
        assert(ldq_le_p(entry + 8) == 0xc000);
        assert(ldq_le_p(entry + 16) == now * 1000 + 0x1000);
    }
    store(regs + 0x118df4, 1, 4);
    store(regs + 0xb83028, 7, 4);
    store(window + 0x4060, pa(218) | 5, 8);
    memcpy(buf(218), buf(147) + 0x250, 16); /* EXIT */
    copy_push(window, replay, ARRAY_SIZE(replay));
    advance(16);
    for (unsigned i = 0; i < 5; i++) {
        assert(ldl_le_p(done + i * 4) == 101 + i);
    }

    /* Only the executable mapping permits access counting. With bit 56
     * set, the reported GVA must retain the directory selector. */
    uint8_t config[520] = {1};
    stl_le_p(config + 4, 32 * PAGE);
    for (unsigned i = 0; i < 32; i++) {
        stq_le_p(config + 8 + i * 8, pa(220 + i));
    }
    control(2, 0x20800a1d, config, sizeof(config));
    store(regs + 0xb83200, 0x80100001, 4);
    store(regs + 0xb83208, 1, 4);
    store(window + 0x4000 + 109 * 8, pa(215) | 0x85, 8);
    stq_le_p(buf(215) + 152, (1ULL << 56) | 0x5250);
    store(window + 0x4020, pa(146) | 0x85, 8);
    stl_le_p(buf(215) + 40, 0);
    kick_grid(window, 5, 3);
    advance(4);
    assert(load(regs + 0xb83218, 4) == 1);
    assert(ldq_le_p(buf(220) + 8) == (1ULL << 56));
    assert((ldl_le_p(buf(220)) & 0x3f) == 5);
    store(regs + 0xb83214, 1, 4);
    store(regs + 0xb81008, 2, 4);
    control(2, 0x20800a1e, config, 4);

    /* A paused group retains a running grid. A larger timeslice and
     * higher interleave level allow the other group to finish first. */
    uint8_t slice[8] = {0}, level[4] = {2}, preempt[8] = {1}, schedule[3] = {0};
    stq_le_p(slice, 4096);
    control(group_id(1), 0xa06c0103, slice, sizeof(slice));
    control(group_id(1), 0xa06c0107, level, sizeof(level));
    memset(done, 0, 8);
    for (unsigned i = 0; i < 2; i++) {
        stl_le_p(buf(210 + i) + 128, 2048);
        kick_grid(window, i, 3);
    }
    advance(4);
    control(group_id(0), 0xa06c0105, preempt, sizeof(preempt));
    unsigned ticks = 0;
    while (!ldl_le_p(done + 4) && ++ticks < 128) {
        advance(1);
    }
    assert(!ldl_le_p(done) && ldl_le_p(done + 4) == 102);
    control(group_id(0), 0xa06c0101, schedule, sizeof(schedule));
    advance(80);
    assert(!ldl_le_p(done));
    schedule[0] = 1;
    control(group_id(0), 0xa06c0101, schedule, sizeof(schedule));
    advance(80);
    assert(ldl_le_p(done) == 101);

    /* CE copy crosses a missing source mapping. Mutating the first
     * word before replay proves that the completed prefix stays put. */
    uint32_t copy[] = {
        0x20048100,
        0,
        0xcffc,
        0,
        0x63a0,
        0x20018106,
        8,
        0x20038090,
        0,
        0x63a8,
        99,
        0x200180c0,
        0x18a,
    };
    stl_le_p(buf(218) + 4092, 23);
    copy_push(window, copy, ARRAY_SIZE(copy));
    advance(4);
    assert(ldl_le_p(done + 32) == 23 && !ldl_le_p(done + 40));
    assert(load(regs + 0xb8302c, 4) == 8);
    const uint8_t* entry = buf(150) + 7 * 32;
    assert(ldq_le_p(entry + 8) == 0xd000 && ldl_le_p(entry + 24) == 65);
    store(regs + 0xb83028, 8, 4);
    stl_le_p(buf(218) + 4092, 0);
    stl_le_p(buf(219), 24);
    store(window + 0x4068, pa(219) | 5, 8);
    submit_channel(window, 5, replay, ARRAY_SIZE(replay));
    advance(6);
    assert(ldl_le_p(done + 32) == 23 && ldl_le_p(done + 36) == 24 && ldl_le_p(done + 40) == 99);

    /* The copy engine may use privileged mappings. A privileged read-only
     * destination faults on the write, then replays with PRIV still set. */
    store(window + 0x4030, pa(148) | 0x35, 8);
    stl_le_p(done + 40, 0);
    copy_push(window, copy, ARRAY_SIZE(copy));
    advance(4);
    entry = buf(150) + 8 * 32;
    assert(load(regs + 0xb8302c, 4) == 9 && !ldl_le_p(done + 40));
    assert(ldq_le_p(entry + 8) == 0x6000 && ldl_le_p(entry + 24) == 65);
    assert(ldl_le_p(entry + 28) == 0xc0010086u);
    store(regs + 0xb83028, 9, 4);
    store(window + 0x4030, pa(148) | 0x15, 8);
    submit_channel(window, 5, replay, ARRAY_SIZE(replay));
    advance(6);
    assert(ldl_le_p(done + 32) == 0 && ldl_le_p(done + 40) == 99);
    store(window + 0x4030, pa(148) | 5, 8);
}

static void test_queue_edges(uint64_t window) {
    /* A queue owned by channel 2 releases a semaphore and decrements
     * the join cached by channel 3. A full producer does not overwrite
     * an unconsumed slot, and after a drain the queue can run again. */
    uint8_t *queue = buf(212), *join = buf(213);
    uint8_t* done = buf(148) + 0x3c0;
    stl_le_p(join, (1u << 23) | 1);
    stw_le_p(join + 40, 0x13);
    stq_le_p(join + 80, 0x63c4);
    stl_le_p(join + 88, 1);
    kick_grid(window, 3, 11); /* force held */
    advance(3);
    memcpy(queue, buf(145) + 5 * 512, 384);
    stl_le_p(queue, 1);
    stl_le_p(queue + 4, 2);
    stl_le_p(queue + 8, 0);
    stl_le_p(queue + 12, 2);
    stw_le_p(queue + 40, 0x13);
    stq_le_p(queue + 80, 0x63c0);
    stl_le_p(queue + 88, 1);
    queue[46] = 9; /* DECREMENT */
    stl_le_p(queue + 56, 107 << 4);
    stl_le_p(queue + 376, 0);
    stl_le_p(queue + 380, 1);
    kick_grid(window, 2, 3);
    advance(2);
    kick_grid(window, 2, 6);
    advance(2);
    assert(ldl_le_p(queue + 8) == 0x80000000u && ldl_le_p(queue + 12) == 0x80000002u);
    kick_grid(window, 2, 7);
    advance(8);
    assert(ldl_le_p(done) == 1 && ldl_le_p(done + 4) == 1);
    assert(ldl_le_p(queue + 8) == 2 && ldl_le_p(queue + 12) == 0x80000002u);
    assert(ldl_le_p(queue + 380) == 0x80000003u);
    kick_grid(window, 3, 11);
    advance(3);
    kick_grid(window, 2, 6);
    advance(8);
    assert(ldl_le_p(done) == 2 && ldl_le_p(done + 4) == 2);
    assert(ldl_le_p(queue + 8) == 3 && ldl_le_p(queue + 12) == 0x80000003u);
}

/* Read STATE[parameter] with a two-instruction MME program and
 * publish the ALU output via inline DMA. */
static unsigned read_state(uint64_t window, unsigned method) {
    uint32_t read[] = {
        0x20010000,
        0xcdc0,
        0x20010045,
        12,
        0x60060046,
        0x00340003,
        0x18c0001b,
        0x71cc5b01, /* STATE LOAD0, emit to 0x1b4 */
        0x00000003,
        0x18c00000,
        0x318c0300, /* end delay slot */
        0x20020047,
        0,
        12,
        0x20040060,
        4,
        1,
        0,
        0x6510,
        0x2001006c,
        1,
        0x20010e00,
        method / 4,
    };
    stl_le_p(buf(148) + 0x510, UINT32_MAX);
    submit_channel(window, 6, read, ARRAY_SIZE(read));
    advance(3);
    return ldl_le_p(buf(148) + 0x510);
}

static void test_mme_dma(uint64_t window) {
    make_channel(window, 6);
    make_channel(window, 7);
    uint8_t* output = buf(148) + 0x500;
    stl_le_p(buf(166) + PAGE - 4, 17);
    stl_le_p(buf(168), 1);
    stl_le_p(buf(168) + 4, 19);
    uint32_t transfer[] = {
        0x20010000,
        0xcdc0,
        0x20040154,
        0,
        0x8ffc,
        6,
        3, /* READ across the disjoint pages */
        0x20010156,
        9,
        0x2001015c,
        20, /* SYNC sentinel */
        0x20030154,
        0,
        0x6500,
        6,
        0x20010159,
        4, /* WRITE */
        0x20010155,
        0x6520,
        0x2001015a,
        0x100, /* 64-bit ADD */
        0x20050056,
        4,
        1,
        0x6528,
        0,
        0x1010, /* 64-bit GR release */
        0x20050056,
        3,
        0,
        0x6528,
        0,
        0x1054, /* reduction and awaken */
    };
    stq_le_p(output + 32, 2);
    submit_channel(window, 6, transfer, ARRAY_SIZE(transfer));
    advance(4);
    assert(ldl_le_p(output) == 17 && ldl_le_p(output + 4) == 1);
    assert(ldl_le_p(output + 8) == 19 && ldl_le_p(output + 12) == 20);
    assert(ldq_le_p(output + 32) == 0x100000013ULL);
    assert(ldq_le_p(output + 40) == 0x100000007ULL);
    assert(load(regs + 0xb81000, 4) & 4);
    store(regs + 0xb81000, 4, 4);
    uint32_t scratch[] = {
        0x20010049,
        1,
        0x20010d02,
        123, /* TRACK_WITH_FILTER */
        0x20010049,
        2,
        0x20010d02,
        456, /* PASSTHROUGH */
    };
    submit_channel(window, 6, scratch, ARRAY_SIZE(scratch));
    advance(2);
    assert(read_state(window, 0x3408) == 456);
    uint32_t replay[] = {0x20010049, 3, 0x20010d02, 0, 0x20010049, 0};
    submit_channel(window, 6, replay, ARRAY_SIZE(replay));
    advance(2);
    assert(read_state(window, 0x3408) == 123);
}

static void test_latches(uint64_t window) {
    /* A QMD 4.1 NULL_GRID waits on a QMD 5.0 queue in the same VA.
     * Exercise both arrival orders and consume each signal once. */
    uint8_t *wait = buf(216), *queue = buf(217), *done = buf(148) + 0x540;
    uint32_t setup[] = {0x20010092, (7 << 8) | 3, 0x200100b0, (4 << 14) | (3 << 8) | 13};
    submit_channel(window, 6, setup, ARRAY_SIZE(setup));
    advance(2);
    assert(read_state(window, 0x248) == (12 << 8) + 3);
    stl_le_p(wait, (1 << 23) | (1u << 29));
    stw_le_p(wait + 40, 0x13);
    wait[72] = 0x41;
    stq_le_p(wait + 80, 0x6540);
    stl_le_p(wait + 88, 1);
    stw_le_p(wait + 140, 0x8301); /* decrement counter 3 by two */
    stl_le_p(wait + 188, 0xabcdef01);
    stl_le_p(queue + 12, 1);
    stl_le_p(queue + 20, 4);
    stw_le_p(queue + 36, 0x13);
    queue[58] = 0x50;
    stq_le_p(queue + 60, 0x6544);
    stl_le_p(queue + 68, 1);
    stl_le_p(queue + 80, 0xabcdef01);
    queue[91] = 4;                /* ARRIVE_AT_LATCH_VALID */
    stq_le_p(queue + 128, 0x525); /* address shifted right four, EXIT */
    stl_le_p(queue + 136, 1 | (1 << 16));
    queue[140] = 1;
    stq_le_p(queue + 168, (64ULL << 51) | (0x4000 >> 6));
    stl_le_p(queue + 232, 1);
    stl_le_p(queue + 380, 3);
    kick_grid(window, 6, 3);
    advance(4);
    assert(!ldl_le_p(done));
    kick_grid(window, 7, 3);
    advance(5);
    assert(ldl_le_p(done) == 1 && ldl_le_p(done + 4) == 1);
    assert(ldl_le_p(queue + 328) == 1 && ldl_le_p(queue + 332) == 1);
    assert(read_state(window, 0x248) == (10 << 8) + 3);

    kick_grid(window, 7, 6);
    advance(4);
    assert(ldl_le_p(done) == 1 && ldl_le_p(done + 4) == 2);
    stw_le_p(wait + 140, 0x4303); /* increment counter 3 by four */
    kick_grid(window, 6, 3);
    advance(4);
    assert(ldl_le_p(done) == 2 && read_state(window, 0x248) == (14 << 8) + 3);
    kick_grid(window, 6, 3);
    advance(4);
    assert(ldl_le_p(done) == 2);
    kick_grid(window, 7, 6);
    advance(4);
    assert(ldl_le_p(done) == 3 && ldl_le_p(done + 4) == 3);

    /* A 384-byte QMD on the last 256-byte slot of a page. The queue
     * mirrors and outer counters live on a discontiguous second page. */
    store(window + 0x4000 + 115 * 8, pa(248) | 5, 8);
    store(window + 0x4000 + 116 * 8, pa(251) | 5, 8);
    uint8_t* start = buf(248) + 0xf00;
    memcpy(start, queue, 256);
    memcpy(buf(251), queue + 256, 128);
    stl_le_p(start + 8, 0);
    stl_le_p(start + 12, 2);
    start[91] = 0;
    stl_le_p(buf(251) + 376 - 256, 2);
    stl_le_p(buf(251) + 380 - 256, 0);
    uint32_t split[] = {0x200100ad, 0x73f, 0x200100b0, 3};
    submit_channel(window, 7, split, ARRAY_SIZE(split));
    advance(8);
    assert(ldl_le_p(done + 4) == 5 && ldl_le_p(start + 8) == 2);
    assert(ldl_le_p(buf(251) + 328 - 256) == 2 && ldl_le_p(buf(251) + 380 - 256) == 2);
    assert(!ldl_le_p(buf(249) + 328 - 256));
}

static void test_command_faults(uint64_t window) {
    unsigned put = load(regs + 0xb8302c, 4);
    /* Channel 7 owns the drained, page-straddling queue from test_latches.
     * A missing second page rejects COPY. A read-only second page rejects
     * a producer update without changing the consumer's cached count. */
    uint64_t pte = window + 0x4000 + 116 * 8;
    uint32_t signal[] = {0x200100ad, 0x73f, 0x200100b0, 3};
    store(pte, 0, 8);
    submit_channel(window, 0, signal, ARRAY_SIZE(signal));
    advance(3);
    assert(channel_xid(0) == 31);
    store(pte, pa(251) | 0x25, 8);
    signal[3] = 6; /* INCREMENT_PUT */
    submit_channel(window, 1, signal, ARRAY_SIZE(signal));
    advance(3);
    assert(channel_xid(1) == 31 && !channel_xid(7));
    assert(ldl_le_p(buf(248) + 0xf00 + 12) == 2);
    store(pte, pa(251) | 5, 8);

    /* The first ADD has already committed when the second release fails.
     * Neither a subsequent release nor an outgoing edge may then run.
     * Cover synchronous NULL_GRID completion and an ordinary EXIT. */
    uint8_t* done = buf(148) + 0x550;
    for (unsigned i = 0; i < 2; ++i) {
        uint8_t* grid = buf(212 + i);
        memcpy(grid, buf(145), 384);
        stl_le_p(grid, (1 + i) << 23);
        stq_le_p(grid + 152, 0x5250);
        grid[46] = 1; /* INCREMENT_PUT */
        stl_le_p(grid + 56, 0x73f);
        for (unsigned j = 0; j < 3; ++j) {
            stw_le_p(grid + 40 + 2 * j, 0x13);
            stq_le_p(grid + 80 + 16 * j, j == 1 ? 0xe000 : 0x6550 + 4 * i);
            stl_le_p(grid + 88 + 16 * j, 1);
        }
        kick_grid(window, 2 + i, 3);
    }
    kick_grid(window, 4, 5); /* An invalid action is still a method error. */
    advance(10);
    assert(channel_xid(2) == 31 && channel_xid(3) == 31 && channel_xid(4) == 69);
    assert(load(regs + 0xb8302c, 4) == put);
    assert(ldl_le_p(buf(248) + 0xf00 + 12) == 2);

    /* The same missing page on an SM instruction fetch goes to C369.
     * Cancel before the EXIT so none of its releases are published. */
    memcpy(buf(216), buf(213), 384);
    stq_le_p(buf(216) + 152, 0xe000);
    kick_grid(window, 6, 3);
    advance(4);
    assert(load(regs + 0xb8302c, 4) == put + 1 && !channel_xid(6));
    assert(ldq_le_p(buf(150) + put * 32 + 8) == 0xe000);
    store(regs + 0xb83028, put + 1, 4);
    const uint32_t cancel[] = {0x2004000a, 0, 0, 0x90, 0x50000000};
    submit_channel(window, 5, cancel, ARRAY_SIZE(cancel));
    advance(4);
    assert(channel_xid(6) == 31);

    /* A global replay cannot restart a terminal command fault. Another
     * producer can still submit exactly one item to the unaffected queue. */
    const uint32_t replay[] = {0x2004000a, 0, 0, 0x84, 0x50000000};
    store(window + 0x4070, pa(249) | 5, 8);
    submit_channel(window, 5, replay, ARRAY_SIZE(replay));
    advance(3);
    submit_channel(window, 5, signal, ARRAY_SIZE(signal));
    advance(8);
    assert(ldl_le_p(done) == 1 && ldl_le_p(done + 4) == 1 && !ldl_le_p(buf(249)));
    assert(ldl_le_p(buf(248) + 0xf00 + 8) == 3 && ldl_le_p(buf(148) + 0x544) == 6);

    /* DECREMENT with a zero count fails at grid completion. NULL_GRID and
     * ordinary EXIT must agree even though only one runs on the SM. */
    for (unsigned i = 0; i < 2; i++) {
        unsigned channel = i ? 7 : 5;
        uint8_t* grid = buf(210 + channel);
        memcpy(grid, buf(145), 384);
        stl_le_p(grid, (1 + i) << 23);
        stq_le_p(grid + 152, 0x5250);
        memset(grid + 40, 0, 6);
        grid[46] = 9;
        stl_le_p(grid + 56, 0x73f);
        kick_grid(window, channel, 3);
    }
    advance(10);
    assert(channel_xid(5) == 13 && channel_xid(7) == 13);
}
