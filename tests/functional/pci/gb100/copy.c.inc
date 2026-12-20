/* Copy engine transfers, remapping and completion ordering. */
static void copy_push(uint64_t window, const uint32_t* words, unsigned count) {
    unsigned slot = load(window + 0x708c, 4);
    assert(slot < 63);
    for (unsigned i = 0; i < count; i++) {
        store(window + 0x8000 + i * 4, words[i], 4);
    }
    store(window + 0x9000 + 8 * slot, (uint64_t)count << 42, 8);
    store(window + 0x708c, slot + 1, 4);
    store(regs + 0x810090, 0x10001, 4);
}

static void test_remap(uint64_t window) {
    /* R,G,B -> B,G,R,constant. The first pixel straddles a page,
     * the first destination pixel crosses a GOB column. Z=1 is
     * interleaved with Z=0, Z=2 starts the next depth group. */
    uint32_t transfer[] = {
        0x200381c0,
        0xff,
        0,
        0x03204012,
        0x20078100,
        0,
        0x10fff,
        0,
        0x12000,
        0,
        0,
        2,
        0x200681c3,
        0x1100,
        128,
        8,
        3,
        1,
        62,
        0x200180c0,
        0x482,
        0x200181c7,
        2,
        0x200180c0,
        0x482,
    };
    store(window + 0x30fff, 1, 1);
    store(window + 0x31000, 0x05040302, 4);
    store(window + 0x31004, 6, 1);
    copy_push(window, transfer, ARRAY_SIZE(transfer));
    for (unsigned i = 0; i < 3; i++) {
        machine_run_events(&machine, ++now);
    }
    /* X=62 has a 302-byte GOB offset, X=64 starts column one. */
    for (unsigned z = 512; z <= 2048; z += 1536) {
        assert(load(window + 0x32000 + z + 302, 2) == 0x0203);
        assert(load(window + 0x32000 + z + 1024, 2) == 0xff01);
        assert(load(window + 0x32000 + z + 1026, 2) == 0x0506);
        assert(load(window + 0x32000 + z + 1028, 2) == 0xff04);
    }

    /* Preserve Y, emit two constants, and read the fourth component.
     * Non-incrementing old packet headers have a byte method index. */
    uint32_t inplace[] = {
        0x40048100,
        123,
        0x200381c0,
        0xaa,
        0xbb,
        0x03303564,
        0x20078100,
        0,
        0x2100,
        0,
        0x2100,
        0,
        0,
        1,
        0x200180c0,
        0x582,
        0x20048090,
        0,
        0x2020,
        0xffffffff,
        1,
        0x200180c0,
        0x08000008,
        0x20050017,
        0x2020,
        0,
        2,
        0,
        0xa9000006, /* wide reduction ADD */
        0x20050017,
        0x2020,
        0,
        1,
        2,
        0x01000000, /* wide acquire */
        0x20038090,
        0,
        0x2020,
        1,
        0x200180c0,
        0x00094008,
    };
    store(window + 0xa100, 0x44332211, 4);
    copy_push(window, inplace, ARRAY_SIZE(inplace));
    for (unsigned i = 0; i < 4; i++) {
        machine_run_events(&machine, ++now);
    }
    assert(load(window + 0xa100, 4) == 0x44bb22aa);
    assert(load(window + 0xa020, 8) == UINT64_C(0x200000002));

    /* A blocking CE interrupt suspends the next method until W1C. */
    uint32_t blocking[] = {
        0x200180c0,
        0x20,
        0x20038090,
        0,
        0x2028,
        53,
        0x200180c0,
        8,
    };
    copy_push(window, blocking, ARRAY_SIZE(blocking));
    machine_run_events(&machine, ++now);
    machine_run_events(&machine, ++now);
    assert(!load(window + 0xa028, 4) && (load(regs + 0xb81000, 4) & 8));
    store(regs + 0xb81000, 8, 4);
    machine_run_events(&machine, ++now);
    assert(load(window + 0xa028, 4) == 53);
    uint32_t legacy[] = {
        0x00020010,
        0x00010020, /* Store mask 1 and select a different subdevice. */
        0x20010000,
        0xffffffff, /* Masked invalid class. */
        0x00030000,
        0x00100010,
        0,
        0x202c,
        81,
        0x01000002,
        0x20020006,
        4,
        0x28000010, /* Legacy semaphore ADD */
        0xe0000000,
        0x20010000,
        0xffffffff, /* END_PB_SEGMENT */
    };
    copy_push(window, legacy, ARRAY_SIZE(legacy));
    machine_run_events(&machine, ++now);
    assert(load(window + 0xa02c, 4) == 85);
}

static void test_copy_release(uint64_t window) {
    /* Floating-point semaphore updates use the same release-only
     * command as copies. Exercise both widths and signed comparison. */
    uint32_t reduce[] = {
        0x20038090,
        0,
        0x2080,
        0x40000000,
        0x200180c0,
        0xa8008, /* FADD 2 */
        0x20038090,
        0,
        0x2084,
        0xbf800000,
        0x200180c0,
        0xac008, /* FMIN -1 */
        0x20048090,
        0,
        0x2088,
        0,
        0x3ff80000,
        0x200180c0,
        0x080b0008, /* FMAX 1.5 */
    };
    store(window + 0xa080, 0x3fc00000, 4);
    store(window + 0xa084, 0x40000000, 4);
    store(window + 0xa088, 0xbff0000000000000ULL, 8);
    copy_push(window, reduce, ARRAY_SIZE(reduce));
    machine_run_events(&machine, ++now);
    assert(load(window + 0xa080, 4) == 0x40600000);
    assert(load(window + 0xa084, 4) == 0xbf800000);
    assert(load(window + 0xa088, 8) == 0x3ff8000000000000ULL);

    /* A timestamped structure is 16 bytes for both payload widths.
     * A narrow reduction must not carry into the adjacent word. */
    uint32_t reports[] = {
        0x20038090,
        0,
        0x20c0,
        2,
        0x200180c0,
        0x94010,
        0x20048090,
        0,
        0x20d0,
        2,
        0,
        0x200180c0,
        0x08094010,
        0x20038090,
        0,
        0x20e0,
        0x40000000,
        0x200180c0,
        0xa8010,
        0x20050017,
        0x20f0,
        0,
        2,
        0,
        0x2a000006,
    };
    store(window + 0xa0c0, 0x12345678ffffffffULL, 8);
    store(window + 0xa0d0, 0x12345678ffffffffULL, 8);
    store(window + 0xa0e0, 0xabcdef013fc00000ULL, 8);
    store(window + 0xa0f0, 0x12345678ffffffffULL, 8);
    copy_push(window, reports, ARRAY_SIZE(reports));
    machine_run_events(&machine, ++now);
    assert(load(window + 0xa0c0, 8) == 0x1234567800000001ULL);
    assert(load(window + 0xa0d0, 8) == 0x1234567900000001ULL);
    assert(load(window + 0xa0e0, 8) == 0xabcdef0140600000ULL);
    assert(load(window + 0xa0f0, 8) == 0x1234567800000001ULL);
    for (unsigned off = 0xa0c8; off < 0xa100; off += 16) {
        assert(load(window + off, 8) == now * 1000);
    }

    /* A conditional release always writes the payload. Only a
     * satisfied, armed 64-bit threshold requests an interrupt. */
    uint32_t notify[] = {
        0x20048090,
        0,
        0x20a0,
        0,
        1,
        0x200180c0,
        0x08000018,
    };
    store(regs + 0xb81000, 16, 4);
    for (unsigned i = 1; i <= 3; i++) {
        store(window + 0xa0b0, i == 3 ? UINT64_MAX : 0x100000002ULL, 8);
        notify[3] = i;
        copy_push(window, notify, ARRAY_SIZE(notify));
        machine_run_events(&machine, ++now);
        assert(load(window + 0xa0a0, 8) == 0x100000000ULL + i);
        assert((load(regs + 0xb81000, 4) & 16) == (i == 2 ? 16 : 0));
        store(regs + 0xb81000, 16, 4);
    }
}

static void test_copy_engine(void) {
    const uint64_t window = regs + 0x700000;
    /* Reuse the four directories from test_mapping. USERD lives in FB.
     * The GPFIFO, pushbuffer and completion words use three GPU pages. */
    store(window + 0x6000, 0x10002, 8);
    store(window + 0x4000, 0x18001, 8);
    store(window + 0x4008, 0x19001, 8);
    store(window + 0x4010, 0x1a001, 8);

    alloc_object(0, 0, 0, NULL);
    alloc_object(1, 2, 0x80, NULL);
    /* The older ALLOC_MEMORY wire format places pte_desc at byte 48. */
    uint8_t memory[64] = {1};
    stl_le_p(memory + 4, 2);
    stl_le_p(memory + 8, 0xb0);
    stl_le_p(memory + 12, 0x81);
    stq_le_p(memory + 32, PAGE);
    stl_le_p(memory + 40, 1);
    stl_le_p(memory + 48, 1 << 16);
    stq_le_p(memory + 56, pa(202) >> 12);
    enqueue(4, memory, sizeof(memory));
    store(regs + 0x110c00, 0, 4);
    response(4, 0, 1);
    /* VA objects outlive individual handles. Cross the former embedded
     * pool size and release in a different order from allocation. */
    for (unsigned i = 0; i < 300; i++) {
        alloc_object(2, 0x8000 + i, 0x90f1, NULL);
    }
    for (unsigned i = 0; i < 300; i++) {
        uint8_t release[16] = {1};
        stl_le_p(release + 8, 0x8000 + i);
        enqueue(10, release, sizeof(release));
        store(regs + 0x110c00, 0, 4);
        response(10, 0, 1);
    }
    alloc_object(2, 3, 0x90f1, NULL);
    uint8_t va[184] = {0};
    stl_le_p(va + 32, 1);
    stq_le_p(va + 40, 0x16000);
    va[60] = 56;
    control(3, 0x90f10106, va, sizeof(va));
    uint8_t channel[368] = {0};
    stq_le_p(channel + 8, 0x1000);
    stl_le_p(channel + 16, 64);
    stl_le_p(channel + 28, 3);
    stl_le_p(channel + 128, 9);
    stq_le_p(channel + 144, 0x1d000);
    stq_le_p(channel + 168, 0x17000);
    stl_le_p(channel + 184, 2);
    alloc_object(2, 4, 0xc96f, channel);
    alloc_object(4, 5, 0xc9b5, NULL);
    uint8_t schedule[] = {1, 0, 0};
    control(4, 0xa06f0103, schedule, sizeof(schedule));

    /* Bind a second handle after creating the channel. Only the new
     * directory is usable during the first submission. */
    uint8_t dup[28] = {0}, root[32] = {0};
    stl_le_p(dup, 1);
    stl_le_p(dup + 4, 2);
    stl_le_p(dup + 8, 8);
    stl_le_p(dup + 12, 1);
    stl_le_p(dup + 16, 3);
    enqueue(21, dup, sizeof(dup));
    store(regs + 0x110c00, 0, 4);
    response(21, 0, 1);
    store(window + 0x6000, 0, 8);
    store(window + 0xb000, 0x10002, 8);
    stq_le_p(root, 0x1b000);
    stl_le_p(root + 8, 2);
    stl_le_p(root + 12, 8);
    stl_le_p(root + 16, 8);
    control(2, 0x00801813, root, sizeof(root));

    /* C9B5 scrub with an unaligned destination and two independent
     * completions. Adjacent bytes must survive the discard. */
    uint32_t push[] = {
        0x20010000,
        0xc9b5,
        0x80010040, /* C9B5_NOP with an immediate nonzero payload */
        0x200301c0,
        0,
        0,
        5,
        0x20010099,
        0,
        0x20020102,
        0,
        0x20001,
        0x20010106,
        0x3000,
        0x20030090,
        0,
        0x2004,
        1234,
        0x200100c0,
        0x0480318d,
        /* Four-word timestamped release and CE0 nonblocking interrupt. */
        0x20030090,
        0,
        0x2010,
        4242,
        0x200100c0,
        0x50,
        0x20050017,
        0x2000,
        0,
        5678,
        0,
        1,
    };
    store(window + 0x10000, UINT32_MAX, 4);
    store(window + 0x11000, UINT32_MAX, 4);
    store(window + 0x13000, UINT32_MAX, 4);
    copy_push(window, push, ARRAY_SIZE(push));
    assert(!load(window + 0xa000, 4));
    machine_run_events(&machine, ++now);
    assert(load(window + 0x10000, 4) == 0xff);
    assert(!load(window + 0x11000, 4));
    assert(load(window + 0x13000, 4) == 0xffffff00);
    assert(load(window + 0xa004, 4) == 1234 && load(window + 0xa000, 4) == 5678);
    assert(load(window + 0xa010, 8) == 4242 && load(window + 0xa018, 8));
    assert(load(regs + 0xb81000, 4) & (1 << 4));
    store(regs + 0xb81000, 1 << 4, 4);

    /* Revoke the external directory through the other handle and release
     * the duplicate. The existing channel must use its original root. */
    store(window + 0x6000, 0x10002, 8);
    store(window + 0xb000, 0, 8);
    stq_le_p(root, 3);
    control(2, 0x00801814, root, 8);
    stl_le_p(dup + 12, 0);
    enqueue(10, dup, 16);
    store(regs + 0x110c00, 0, 4);
    response(10, 0, 1);

    /* Span more pages than one copy-engine slice. Put the transfer last
     * in the GPFIFO entry: it must continue even after GET catches PUT. */
    const unsigned pages = 65;
    for (unsigned i = 0; i < pages; i++) {
        store(window + 0x4000 + (16 + i) * 8, 0x40001 + i * PAGE, 8);
    }
    uint32_t fill[] = {
        0x200301c0,
        0xabcdef01,
        0,
        0x30004,
        0x20020102,
        0,
        0x10000,
        0x20010106,
        pages * PAGE / 4,
        0x20030090,
        0,
        0x2008,
        999,
        0x200100c0,
        0x58a,
    };
    copy_push(window, fill, ARRAY_SIZE(fill));
    machine_run_events(&machine, ++now);
    assert(load(window + 0x30000, 4) == 0xabcdef01);
    assert(!load(window + 0xa008, 4));
    machine_run_events(&machine, ++now);
    assert(load(window + 0x30000 + pages * PAGE - 4, 4) == 0xabcdef01);
    assert(load(window + 0xa008, 4) == 999);

    /* Copy through the fixed CE subchannel to physical FB, then back
     * into the VA space, followed by a standalone semaphore release. */
    uint32_t physical[] = {
        0x20048100,
        0,
        0x2008,
        1,
        0,
        0x20018106,
        4,
        0x20018099,
        0,
        0x200180c0,
        0x04002186,
        0x20048100,
        1,
        0,
        0,
        0x200c,
        0x20018098,
        0,
        0x200180c0,
        0x04001186,
        0x20038090,
        0,
        0x2010,
        37,
        0x200180c0,
        0x0400000c,
    };
    copy_push(window, physical, ARRAY_SIZE(physical));
    machine_run_events(&machine, ++now);
    assert(load(window + 0xa00c, 4) == 999);
    assert(load(window + 0xa010, 4) == 37);

    /* Cross a GOB column at byte 64, starting on the ninth row.
     * Upload with separate destination X/Y, read with a packed origin. */
    uint32_t array[] = {
        0x20088100,
        0,
        0x2100,
        0,
        0x10000,
        16,
        0,
        8,
        2,
        0x200581c3,
        0x1010,
        128,
        24,
        1,
        0,
        0x200281d3,
        60,
        8,
        0x200180c0,
        0x282,
        0x20088100,
        0,
        0x10000,
        0,
        0x2200,
        0,
        12,
        8,
        2,
        0x200681ca,
        0x1010,
        128,
        24,
        1,
        0,
        (8 << 16) | 60,
        0x200180c0,
        0x302,
    };
    for (unsigned i = 0; i < 4; i++) {
        store(window + 0xa100 + (i / 2) * 16 + (i % 2) * 4, 41 + i, 4);
    }
    copy_push(window, array, ARRAY_SIZE(array));
    machine_run_events(&machine, ++now);
    machine_run_events(&machine, ++now);
    assert(load(window + 0x30000 + 812, 4) == 41);
    assert(load(window + 0x30000 + 1536, 4) == 42);
    assert(load(window + 0x30000 + 828, 4) == 43);
    assert(load(window + 0x30000 + 1552, 4) == 44);
    for (unsigned i = 0; i < 4; i++) {
        assert(load(window + 0xa200 + (i / 2) * 12 + (i % 2) * 4, 4) == 41 + i);
    }
    test_remap(window);
    test_copy_release(window);
}
