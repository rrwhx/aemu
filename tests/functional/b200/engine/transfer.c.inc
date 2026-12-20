/* Tensor storage, tiled transfers, barriers and bulk completion. */
static void check_complete_tx(void) {
    /* @P0 SYNCS.ARRIVE.TRANS64.RED.A0TX RZ, [R6+UR9], R7 */
    B200* s = (B200*)engine;
    Warp* w = probe(0x0000000706ff09a7, 0x08400409);
    s->grid.shared_size = 64;
    uint8_t* bar = s->cta->shared + 24;
    stq_le_p(bar, (UINT64_C(0xfffff) << 43) | (0xfffffu << 1));
    s->cta->transactions[3] = 0;
    assert(b200_arrive(s, 24, 1, 32));
    w->u[9] = 16;
    w->r[6][0] = 8;
    w->r[7][0] = 24;
    w->pred[0] = 1;
    step(w);
    assert(s->cta->transactions[3] == 8 && !(ldq_le_p(bar) >> 63));
    assert(b200_arrive(s, 24, 0, -8));
    assert(ldq_le_p(bar) >> 63);
}

static void check_packed_tile(void) {
    Warp* w = probe(0x7918, 0);
    B200* s = (B200*)engine;
    s->grid.shared_size = 256;
    s->hi = 0;
    s->lo = (4ULL << 24) | (8ULL << 32);
    w->u[4] = (uint32_t)VA(src);
    w->u[5] = VA(src) >> 32;
    w->u[9] = 128;
    w->u[10] = 16; /* Nibble coordinate, i.e. byte 8. */
    uint8_t* desc = (uint8_t*)ram.src;
    memset(desc, 0, 64);
    stq_le_p(desc, VA(other));
    stl_le_p(desc + 8, 11 << 7); /* 16U4_ALIGN8B */
    stl_le_p(desc + 32, 47);
    desc[55] = 63;
    uint8_t* input = (uint8_t*)ram.other;
    for (unsigned i = 0; i < 48; i++) {
        input[i] = i + 1;
    }
    CTA* cta = s->cta;
    memset(cta->shared, 0xff, 64);
    stq_le_p(cta->shared + 128, (UINT64_C(0xfffff) << 43) | (0xfffffu << 1));
    cta->transactions[16] = 0;
    assert(b200_arrive(s, 128, 1, 32));
    assert(b200_transfer_tile(s, w, w->live, false) && b200_advance_tile(s));
    assert(ldq_le_p(cta->shared + 128) >> 63);
    for (unsigned i = 0; i < 64; i++) {
        assert(cta->shared[i] == (i < 16 ? input[8 + i] : i < 32 ? 0
                                                                 : 0xff));
    }
}

static void check_padded_tile(void) {
    B200* s = (B200*)engine;
    for (unsigned bits = 4; bits <= 6; bits += 2) {
        Warp* w = probe(0x7918, 0);
        CTA* cta = s->cta;
        s->grid.shared_size = 256;
        s->hi = 0;
        s->lo = (4ULL << 24) | (8ULL << 32);
        w->u[4] = (uint32_t)VA(src);
        w->u[5] = VA(src) >> 32;
        w->u[9] = 128;
        w->u[10] = 128;
        uint8_t* desc = (uint8_t*)ram.src;
        memset(desc, 0, 64);
        stq_le_p(desc, VA(other));
        stl_le_p(desc + 8, (bits == 4 ? 12 : 13) << 7);
        stl_le_p(desc + 32, 255);
        desc[55] = 127;
        uint8_t* input = (uint8_t*)ram.other;
        for (unsigned i = 0; i < 256; i++) {
            input[i] = 37 * i + 1;
        }
        stq_le_p(cta->shared + 128, (UINT64_C(0xfffff) << 43) | (0xfffffu << 1));
        cta->transactions[16] = 0;
        unsigned payload = 16 * bits;
        assert(b200_arrive(s, 128, 1, payload));
        assert(b200_transfer_tile(s, w, w->live, false) && b200_advance_tile(s));
        assert(ldq_le_p(cta->shared + 128) >> 63);
        for (unsigned i = 0; i < 8; i++) {
            assert(!memcmp(cta->shared + i * 16, input + payload + i * 2 * bits, 2 * bits));
        }
        if (bits == 6) {
            for (unsigned i = 0; i < 128; i++) {
                cta->shared[i] = 0xc0 | (i % 64);
            }
            s->lo |= 0x3b5;
            assert(b200_transfer_tile(s, w, w->live, true) && b200_advance_tile(s));
            for (unsigned i = 0; i < 128; i++) {
                unsigned pos = i * 6;
                uint16_t pair = lduw_le_p(input + payload + pos / 8);
                assert(((pair >> (pos % 8)) & 63) == i % 64);
            }
            assert(input[2 * payload] == (uint8_t)(37 * 2 * payload + 1));
        }
    }
}

static void check_tmem(void) {
    /* Word in lane 5 of the register file, and its expected TMEM row
     * and column from the PTX fragment diagrams. */
    static const struct {
        uint32_t shape;
        unsigned lane, reg, row, col;
    } cases[] = {
        {0x140000, 5, 3, 5, 3},  /* 32x32b.x4 */
        {0x160000, 5, 3, 9, 6},  /* 16x64b.x4 */
        {0x080000, 5, 3, 9, 5},  /* 16x128b.x2 */
        {0x020000, 5, 3, 9, 3},  /* 16x256b.x1 */
        {0x900000, 5, 3, 5, 3},  /* 16x32bx2 lower lanes */
        {0x920000, 21, 3, 5, 3}, /* 16x32bx2 upper lanes */
    };
    B200* s = (B200*)engine;
    for (unsigned k = 0; k < ARRAY_SIZE(cases); k++) {
        for (unsigned pack = 0; pack < 2; pack++) {
            uint64_t flags = 0x08000000 | cases[k].shape | (pack << 16);
            Warp* w = probe(0x00000004000079ed, flags | 4); /* STTM */
            CTA* cta = s->cta;
            cta->allocations = 0x10001;
            for (unsigned i = 0; i < LANES; i++) {
                for (unsigned j = 0; j < 4; j++) {
                    w->r[4 + j][i] = 0x13570000 | (i * 4 + j);
                }
            }
            unsigned lane = cases[k].lane, r = cases[k].reg;
            uint32_t value = w->r[4 + r][lane];
            step(w);
            uint32_t* cell = &cta->tm[cases[k].row][cases[k].col << pack];
            assert(cell[0] == (pack ? value & 65535 : value));
            if (pack) {
                assert(cell[1] == value >> 16);
            }
            /* Issue the matching load without a CTA reset. */
            uint64_t load[] = {0x00000004000479ee, flags};
            code_address(load, sizeof(load));
            w->pc = VA(image);
            memset(w->r, 0, sizeof(w->r));
            step(w);
            assert(w->r[4 + r][lane] == value);
        }
    }
}

/* These tiled loads share a two-CTA cluster, a map at UR4 and
 * a barrier at shared offset 256. The destination starts at zero. */
static Warp* cluster_load(uint64_t lo, uint64_t hi) {
    const uint64_t code[] = {lo, hi, 0x794d, 0x03800000};
    descriptor(code, 1, LANES);
    ram.qmd[4] = 3u << 23;
    ram.qmd[64] = 0x010102;
    accel_submit(engine, VA(qmd), 1);
    assert(engine->cmd.status == AEMU_ACCEL_BUSY);
    Warp* w = &((B200*)engine)->resident[0]->warp[0];
    memset(ram.src, 0, 64);
    stq_le_p(ram.src, VA(other));
    w->u[4] = VA(src);
    w->u[5] = VA(src) >> 32;
    return w;
}

static void expect_tile(unsigned rank, unsigned bytes) {
    B200* s = (B200*)engine;
    CTA* cta = s->resident[rank];
    stq_le_p(cta->shared + 256, (UINT64_C(0xfffff) << 43) | (0xfffffu << 1));
    cta->transactions[32] = 0;
    assert(b200_arrive(s, (rank << 24) | 256, 1, bytes));
}

static void check_paired_gather(void) {
    /* UTMALDG.2D.GATHER4.MULTICAST.2CTA with an L2 hint. Only
     * CTA 1 owns a barrier. It receives a credit for each destination. */
    B200* s = (B200*)engine;
    Warp* w = cluster_load(0x00001008040073b4, 0x08309806);
    uint8_t* desc = (uint8_t*)ram.src;
    stl_le_p(desc + 8, 0x110); /* UINT32, two dimensions */
    stl_le_p(desc + 12, 1);
    stl_le_p(desc + 32, 3);
    stl_le_p(desc + 36, 3);
    desc[55] = 3;
    for (unsigned i = 0; i < 16; ++i) {
        ram.other[i] = 10 + i;
    }
    const int rows[] = {2, -1, 0, 3};
    w->u[6] = 3u << 16;
    w->u[9] = (1u << 24) | 256;
    for (unsigned i = 0; i < 4; ++i) {
        w->u[11 + i] = rows[i];
    }
    expect_tile(1, 128);
    step(w);
    for (unsigned rank = 0; rank < 2; ++rank) {
        assert(b200_advance_tile(s));
        assert(s->resident[1]->transactions[32] == (rank ? 0 : 64));
        assert(ldq_le_p(s->resident[1]->shared + 256) >> 63 == rank);
        for (unsigned i = 0; i < 16; ++i) {
            int row = rows[i / 4];
            unsigned expected = row < 0 ? 0 : 10 + 4 * row + i % 4;
            assert(ldl_le_p(s->resident[rank]->shared + 4 * i) == expected);
        }
    }
    assert(!s->tiles.count);
}

static void check_image_tile(void) {
    /* Two CTAs receive the same 3D interleaved IM2COL slice. The final
     * pixel falls outside the image. Check the stored token and the
     * independent completion of both barriers. */
    B200* s = (B200*)engine;
    for (unsigned wide = 0; wide < 2; wide++) {
        Warp* w = cluster_load(0x08040073b4, 0x08050806);
        unsigned bytes = 16 << wide, channels = bytes / 2;
        uint8_t* desc = (uint8_t*)ram.src;
        stl_le_p(desc + 8, 0x8321 | ((wide + 1) << 11) | (wide << 13));
        stl_le_p(desc + 12, 3 * bytes / 16);
        stl_le_p(desc + 16, 6 * bytes / 16);
        stl_le_p(desc + 32, 2 * channels - 1);
        stl_le_p(desc + 36, 2);
        desc[55] = channels - 1;
        stl_le_p(desc + 56, 0xffff);
        stl_le_p(desc + 60, 3);
        uint8_t* in = (uint8_t*)ram.other;
        for (unsigned i = 0; i < 6 * channels; i++) {
            stw_le_p(in + i * 2, i);
        }
        w->u[6] = 0x30001; /* multicast mask 3, filter offset 1 */
        w->u[9] = 256;
        w->u[10] = channels;
        w->u[11] = -1;
        expect_tile(0, 4 * bytes);
        expect_tile(1, 4 * bytes);
        step(w);
        assert(b200_advance_tile(s) && b200_advance_tile(s) && !s->tiles.count);
        for (unsigned i = 0; i < 2; i++) {
            CTA* cta = s->resident[i];
            assert(!cta->transactions[32] && ldq_le_p(cta->shared + 256) >> 63);
            for (unsigned j = 0; j < 4 * channels; j++) {
                unsigned expected = j < 3 * channels ? j + 3 * channels : B200_OOB_F16;
                assert(lduw_le_p(cta->shared + j * 2) == expected);
            }
        }
    }
}

static void check_wide_tile(void) {
    /* A 4x5x2x2x20 tensor. The W corners -2 and -1 plus wOffset 1
     * select W=-1..4 of H=D=1 in each image. Both CTAs must see
     * the same sequence, including the padding past the last image. */
    B200* s = (B200*)engine;
    for (unsigned fixed = 0; fixed < 2; ++fixed) {
        Warp* w = cluster_load(0x08040073b4, fixed ? 0x080a0806 : 0x080e0806);
        s->grid.shared_size = 4096;
        uint8_t* desc = (uint8_t*)ram.src;
        stl_le_p(desc + 8, 0x4141); /* UINT32 IM2COL, rank 5, 64B swizzle */
        const unsigned shape[] = {4, 5, 2, 2, 20};
        unsigned size = 1;
        for (unsigned i = 0; i < 5; ++i) {
            if (i) {
                stl_le_p(desc + 8 + 4 * i, size / 4);
            }
            stl_le_p(desc + 32 + 4 * i, shape[i] - 1);
            size *= shape[i];
        }
        desc[55] = 3;
        stl_le_p(desc + 56, 0xfffffffe);
        stl_le_p(desc + 60, 17);
        for (unsigned i = 0; i < size; ++i) {
            ram.other[i] = i + 1;
        }
        w->u[6] = 0x30802; /* multicast mask 3, wOffset 1, wHalo 2 */
        w->u[8] = 512;
        w->u[9] = 256;
        w->u[11] = -2;
        w->u[12] = w->u[13] = 1;
        unsigned pixels = fixed ? 128 + 4 * 2 : 18 + 2;
        expect_tile(0, 16 * pixels);
        expect_tile(1, 16 * pixels);
        step(w);
        for (unsigned rank = 0; rank < 2; ++rank) {
            CTA* cta = s->resident[rank];
            for (unsigned i = 0; i < pixels; i += 16) {
                assert(cta->transactions[32] == 16 * pixels);
                assert(b200_advance_tile(s));
            }
            assert(!cta->transactions[32] && ldq_le_p(cta->shared + 256) >> 63);
            const unsigned halo[] = {32, 64, 96, 128, 33, 65, 97, 129};
            for (unsigned i = 0; i < 4 * pixels; ++i) {
                unsigned j = i / 4 < 128 ? i / 4 : halo[i / 4 - 128];
                unsigned n = j / 6, x = j % 6;
                unsigned expected = n < 20 && x ? 4 * (20 * n + 14 + x) + i % 4 + 1 : 0;
                unsigned offset = i ^ (i / 32 % 4 * 4);
                assert(ldl_le_p(cta->shared + 512 + offset * 4) == expected);
            }
        }
        assert(!s->tiles.count);
    }
}

static void check_shared_bulk(void) {
    B200* s = (B200*)engine;
    /* UBLKRED.S.S.ADD [UR6], [UR8], UR4. The completion count
     * belongs to the destination even when another warp runs next. */
    Warp* w = probe(0x00000006080073bb, 0x08000604);
    s->grid.shared_size = 2048;
    uint8_t* data = s->cta->shared;
    uint8_t* bar = data + 1024;
    stq_le_p(bar, (UINT64_C(0xfffff) << 43) | (0xfffffu << 1));
    s->cta->transactions[128] = 0;
    assert(b200_arrive(s, 1024, 1, 512));
    w->u[4] = 32;
    w->u[6] = 512;
    w->u[7] = 1024;
    w->u[8] = 0;
    for (unsigned i = 0; i < 128; i++) {
        stl_le_p(data + i * 4, i + 1);
        stl_le_p(data + 512 + i * 4, 17);
    }
    step(w);
    assert(s->tiles.count == 1);
    assert(b200_advance_tile(s) && s->tiles.count == 1);
    assert(s->cta->transactions[128] == 512 && !(ldq_le_p(bar) >> 63));
    assert(ldl_le_p(data + 512) == 18 && ldl_le_p(data + 768) == 17);
    assert(b200_advance_tile(s) && !s->tiles.count);
    assert(s->cta->transactions[128] == 0 && ldq_le_p(bar) >> 63);
    for (unsigned i = 0; i < 128; i++) {
        assert(ldl_le_p(data + 512 + i * 4) == i + 18);
    }

    /* The ViT builder emits SYNCS.CCTL.IVALL without an address. */
    step(probe(0x79b1, 0x010f240000000000));
}

static void check_tile_queue(DMAAddressSpace* dma) {
    Warp* w = probe(0x73c6, 0x100); /* FENCE.VIEW.ASYNC.G */
    B200* s = (B200*)engine;
    s->grid.shared_size = 4096;
    s->hi = 0;
    s->lo = (4ULL << 24) | (8ULL << 32);
    w->u[4] = (uint32_t)VA(src);
    w->u[5] = VA(src) >> 32;
    w->u[9] = 2048;
    uint8_t* desc = (uint8_t*)ram.src;
    memset(desc, 0, 64);
    stq_le_p(desc, VA(other));
    stl_le_p(desc + 8, 2 << 7); /* 1D UINT32, 128 elements per transfer */
    stl_le_p(desc + 32, 255);
    desc[55] = 127;
    for (unsigned i = 0; i < 256; i++) {
        ram.other[i] = i + 73;
    }
    uint8_t* bar = s->cta->shared + 2048;
    stq_le_p(bar, (UINT64_C(0xfffff) << 43) | (0xfffffu << 1));
    s->cta->transactions[2048 / 8] = 0;
    assert(b200_arrive(s, 2048, 1, 1024));
    assert(b200_transfer_tile(s, w, w->live, false));
    w->u[8] = 512;
    w->u[10] = 128;
    assert(b200_transfer_tile(s, w, w->live, false) && s->tiles.count == 2);
    b200_bulk_commit(s, w->live);
    assert(!b200_bulk_pending(s, w->live, 0)); /* Loads use the mbarrier. */
    unsigned budget = 1;
    assert(b200_issue(s, &budget) && w->pc == VA(image));
    memset(desc, 0, 64); /* Both transfers have already snapshotted the map. */
    assert(b200_advance_tile(s) && b200_advance_tile(s) && s->tiles.count == 1);
    assert(s->cta->transactions[256] == 512);
    assert(b200_advance_tile(s));
    ram.other[0] = ram.other[128] = 42;
    dma->enabled = false;
    assert(!b200_advance_tile(s) && engine->cmd.fault == VA(other) + 768);
    assert(s->vm.retry_access == DMA_READ && s->cta->transactions[256] == 512);
    dma->enabled = true;
    assert(b200_advance_tile(s) && !s->tiles.count);
    step(w);
    assert(!s->cta->transactions[256] && (ldq_le_p(bar) >> 63));
    for (unsigned i = 0; i < 256; i++) {
        assert(ldl_le_p(s->cta->shared + 4 * i) == i + 73);
    }
}

static void check_predicated_wait(void) {
    const uint64_t code[] = {
        0x040a0073ba,
        0x0800040c, /* UBLKCP */
        0x094d,
        0x03800000, /* @P0 EXIT */
        0x794d,
        0, /* EXIT P0 */
        0x03c6,
        0x100, /* @P0 FENCE */
        0x040a0003ba,
        0x0800040c, /* @UP0 UBLKCP */
        0x794d,
        0x03800000,
    };
    descriptor(code, 1, 1);
    accel_submit(engine, VA(qmd), 1);
    B200* s = (B200*)engine;
    Warp* w = s->resident[0]->warp;
    s->grid.shared_size = 1024;
    w->u[4] = VA(other);
    w->u[5] = VA(other) >> 32;
    w->u[12] = 16;
    w->pred[0] = 0;
    w->upred &= ~1u;
    unsigned budget = 32;
    unsigned depth = ARRAY_SIZE(s->tiles.entries);
    for (unsigned i = 0; i < depth; i++) {
        w->pc = VA(image);
        assert(b200_issue(s, &budget));
    }
    for (unsigned i = 1; i <= 4; i++) {
        w->pred[0] = i == 4;
        assert(b200_issue(s, &budget));
        assert(w->pc == VA(image) + 16 * (i + 1));
        assert(s->tiles.count == depth && w->live == 1);
    }
    assert(b200_issue(s, &budget) && w->pc == VA(image) + 80);
}

static void check_bulk_groups(void) {
    /* Two stores in group one, a third in group two. Step the warp
     * independently of DMA to observe both wait thresholds. */
    static const uint64_t code[] = {
        0x040a0073ba,
        0x0800040c, /* UBLKCP.G.S [UR4], [UR10], UR12 */
        0x060b0073ba,
        0x0800040c,
        0x79b7,
        0, /* UTMACMDFLUSH */
        0x080d0073ba,
        0x0800040c,
        0x79b7,
        0,
        0x80400000791a,
        0, /* DEPBAR.LE SB0, 1 */
        0xff00798f,
        0x02000000, /* CCTL.IVALL */
        0x80000000791a,
        0, /* DEPBAR.LE SB0, 0 */
        0x794d,
        0x03800000,
    };
    descriptor(code, 1, 1);
    accel_submit(engine, VA(qmd), 1);
    B200* s = (B200*)engine;
    Warp* w = s->resident[0]->warp;
    s->grid.shared_size = 1024;
    for (unsigned i = 0; i < 3; i++) {
        uint64_t addr = VA(other) + 256 * i;
        w->u[4 + 2 * i] = addr;
        w->u[5 + 2 * i] = addr >> 32;
        stl_le_p(s->cta->shared + 256 * i, i + 1);
        ram.other[64 * i] = 0;
    }
    w->u[11] = 256;
    w->u[12] = 16; /* 16-byte chunks */
    w->u[13] = 512;
    unsigned budget = 1;
    for (unsigned i = 0; i < 5; i++) {
        assert(b200_issue(s, &budget));
    }
    assert(s->tiles.count == 3 && !b200_bulk_pending(s, 2, 0));
    for (unsigned i = 0; i < 2; i++) {
        assert(b200_issue(s, &budget) && w->pc == VA(image) + 5 * 16);
        assert(b200_advance_tile(s) && ram.other[64 * i] == i + 1);
    }
    assert(b200_issue(s, &budget) && b200_issue(s, &budget));
    assert(b200_issue(s, &budget) && w->pc == VA(image) + 7 * 16);
    assert(!ram.other[128] && !b200_bulk_pending(s, 1, 1));
    b200_bulk_commit(s, 1); /* An empty group still ages the previous group. */
    assert(b200_bulk_pending(s, 1, 1));
    assert(b200_advance_tile(s) && ram.other[128] == 3);
    assert(b200_issue(s, &budget) && w->pc == VA(image) + 8 * 16);

    /* Dynamic durations for nanosleep and mbarrier.try_wait. */
    step(probe(0x030000735d, 0x03800000));
    w = probe(0x040000935d, 0x03900000); /* @!P1 NANOSLEEP.SYNCS R4 */
    w->pred[1] = 3;
    step(w);
    assert(w->yielded == ~3u);
}

static void check_async_store(void) {
    B200* s = (B200*)engine;
    for (unsigned n = 0; n < 3; n++) {
        unsigned width = 4u << n;
        Warp* w = probe(0x0000000402007dbd, 0x0c0008ff + (n << 9));
        CTA* cta = s->cta;
        s->grid.shared_size = 1024;
        stq_le_p(cta->shared + 512, (UINT64_C(0xfffff) << 43) | (0xfffffu << 1));
        cta->transactions[64] = 0;
        assert(b200_arrive(s, 512, 1, width * LANES));
        for (unsigned i = 0; i < LANES; i++) {
            w->r[2][i] = width * i;
            w->r[3][i] = 512;
            for (unsigned j = 0; j < width / 4; j++) {
                w->r[4 + j][i] = 0x12340000 + width * i + 4 * j;
            }
        }
        step(w);
        assert(!cta->transactions[64] && ldq_le_p(cta->shared + 512) >> 63);
        for (unsigned i = 0; i < LANES * width; i += 4) {
            assert(ldl_le_p(cta->shared + i) == 0x12340000 + i);
        }
    }
}

static void check_zero_tile(void) {
    /* Zero-filled rows can skip finite dot products. A NaN or infinity
     * in B still has to participate, even with all-zero A. */
    B200* s = (B200*)engine;
    Warp* w = probe(0x00ff0408070079ea, 0x0f800306);
    CTA* cta = s->cta;
    s->grid.shared_size = 8192;
    cta->allocations = 1;
    w->u[5] = (8u << 24) | (1u << 17) | (1u << 10) | 0x10;
    w->u[6] = 16;
    w->u[7] = 0;
    w->u[8] = 0x00800000;
    w->u[9] = 0x4008;
    for (unsigned i = 0; i < TM_ROWS; i++) {
        memset(cta->tm[i], i & 1 ? 0x80 : 0, 32);
    }
    memset(cta->shared, 0x3c, s->grid.shared_size);
    cta->shared[0] = 0x7c;
    cta->shared[16] = 0x7f;
    step(w);
    for (unsigned i = 0; i < TM_ROWS; i++) {
        assert(float32_is_any_nan(cta->tm[i][16]));
        assert(float32_is_any_nan(cta->tm[i][17]));
        assert(cta->tm[i][18] == float32_zero);
    }
}

static void check_tensor_copy(void) {
    B200* s = (B200*)engine;
    /* UTCCP.T.S.4x32dp128bit. Four warp groups receive the same 32 rows. */
    Warp* w = probe(0x00000006040079e7, 0x09100000);
    s->grid.shared_size = 4096;
    s->cta->allocations = 0x10001;
    w->u[6] = 0x00200000;
    w->u[7] = 0x4008;
    for (unsigned i = 0; i < 128; i++) {
        stl_le_p(s->cta->shared + i * 4, 0x12340000u + i);
    }
    step(w);
    for (unsigned i = 0; i < TM_ROWS; i++) {
        for (unsigned j = 0; j < 4; j++) {
            assert(s->cta->tm[i][j] == 0x12340000u + i % 32 * 4 + j);
        }
    }

    /* UTCSHIFT.DOWN tmem[UR4-8] only advances the selected partition. */
    w = probe(0xfffff800040079e6, 0x0801ff00);
    s->cta->allocations = 1;
    w->u[4] = (64u << 16) + 8;
    for (unsigned i = 0; i < TM_ROWS; i++) {
        s->cta->tm[i][7] = i;
    }
    step(w);
    for (unsigned i = 0; i < TM_ROWS; i++) {
        assert(s->cta->tm[i][7] == (i >= 64 && i < 95 ? i + 1 : i));
    }

    /* Both FP6 encodings and expanded E2M1 have their sign at bit 5.
     * A is in TMEM and B is in shared memory. */
    static const uint8_t ones[] = {0x38, 0x3c, 0, 8, 12, 8};
    for (unsigned type = 0; type < ARRAY_SIZE(ones); type++) {
        if (type == 2) {
            continue;
        }
        w = probe(0x00ff0408070079ea, 0x0f800306);
        s->grid.shared_size = 8192;
        s->cta->allocations = 0x10001;
        w->u[5] = (8u << 24) | (1u << 17) | (type << 7) | (type << 10) | 0x10;
        w->u[6] = 16;
        w->u[7] = 0;
        w->u[8] = 0x00800000;
        w->u[9] = 0x4008;
        for (unsigned j = 0; j < s->grid.shared_size; j += 16) {
            /* Shared F4/F6 rows have padding after each group of 16.
             * Leave nonzero padding so reading it as data is visible. */
            uint8_t* slot = s->cta->shared + j;
            if (type < 2) {
                memset(slot, ones[type], 16);
            } else if (type == E2M1) {
                memset(slot, 0x22, 8);
                memset(slot + 8, 0xff, 8);
            } else {
                unsigned group = 0x41041u * ones[type]; /* four packed FP6 values */
                for (unsigned k = 0; k < 4; k++) {
                    stw_le_p(slot + k * 3, group);
                    slot[k * 3 + 2] = group >> 16;
                }
                memset(slot + 12, 0xff, 4);
            }
        }
        for (unsigned i = 0; i < TM_ROWS; i++) {
            uint8_t sign = (i & 1) ? (type < 2 ? 128 : 32) : 0;
            memset(s->cta->tm[i], ones[type] | sign, 32);
        }
        step(w);
        for (unsigned i = 0; i < TM_ROWS; i++) {
            for (unsigned j = 0; j < 8; j++) {
                assert(s->cta->tm[i][16 + j] == quarters(i & 1 ? -128 : 128));
            }
        }
    }
}
