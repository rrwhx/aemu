/* Dense and sparse matrix operations, scaling and accumulator layout. */
static void check_dmma(void) {
    /* DMMA.8x8x4 R8, R4, R6, R8. The destination aliases C. */
    Warp* w = probe(0x000000060408723f, 8);
    for (unsigned i = 0; i < LANES; i++) {
        w->r[5][i] = i & 1 ? 0x40000000 : 0x3ff00000;  /* 2 or 1 */
        w->r[7][i] = i < 16 ? 0x40080000 : 0x40100000; /* 3 or 4 */
        w->r[9][i] = 0x3ff00000;
        w->r[11][i] = 0xbff00000;
    }
    step(w);
    for (unsigned i = 0; i < LANES; i++) {
        /* 6 * 3 +/- 1 or 6 * 4 +/- 1. */
        assert(!w->r[8][i] && !w->r[10][i]);
        assert(w->r[9][i] == (i & 2 ? 0x40390000 : 0x40330000));
        assert(w->r[11][i] == (i & 2 ? 0x40370000 : 0x40310000));
    }
}

static void check_sparse(void) {
    /* HMMA.SP.16816 / .16832.F32. The short form reads only two
     * registers from each operand and takes metadata from lane 3.
     * The long form uses the second lane pair. D aliases A. */
    for (unsigned wide = 0; wide < 2; ++wide) {
        Warp* w = probe(wide ? 0x0001080c0404723c : 0x0003080c0404723c,
                        wide ? 0x5a10 : 0x1a10);
        for (unsigned i = 0; i < LANES; i++) {
            for (unsigned j = 0; j < (2u << wide); j++) {
                w->r[4 + j][i] = 0x40003c00;
                w->r[12 + j][i] = i & 1 ? 0x44004200 : 0x40003c00;
            }
            /* A stores 1 and 2. Rows 0..7 select positions 0 and 2,
             * rows 8..15 select 1 and 3. B repeats 1..4. */
            w->r[8][i] = i % 4 >= 3 - wide ? 0xdddd8888 : 0;
        }
        step(w);
        for (unsigned i = 0; i < LANES; i++) {
            for (unsigned j = 0; j < 4; j++) {
                assert(w->r[4 + j][i] == quarters((16 << wide) * (j < 2 ? 7 : 10)));
            }
        }
    }

    /* HMMA.SP.1688.F32.TF32. Keep one of each pair in B = 1..8. */
    Warp* w = probe(0x0002080c0404723c, 0x81210);
    for (unsigned i = 0; i < LANES; i++) {
        w->r[4][i] = w->r[5][i] = quarters(4);
        w->r[12][i] = quarters(4 * (1 + i % 4));
        w->r[13][i] = quarters(4 * (5 + i % 4));
        w->r[8][i] = i % 4 == 2 ? 0xeeee4444 : 0;
    }
    step(w);
    for (unsigned i = 0; i < LANES; i++) {
        for (unsigned j = 0; j < 4; j++) {
            assert(w->r[4 + j][i] == quarters(4 * (j < 2 ? 16 : 20)));
        }
    }
}

static void check_sparse_bytes(void) {
    /* IMMA.SP.16832 / .16864. Low and high K metadata come from
     * different lanes. The K32 case selects the second pair. */
    for (unsigned wide = 0; wide < 2; wide++) {
        Warp* w = probe(wide ? 0x0000080c04047237 : 0x0001080c04047237,
                        wide ? 0x605510 : 0x405d10);
        for (unsigned i = 0; i < LANES; i++) {
            for (unsigned j = 0; j < 4; j++) {
                w->r[4 + j][i] = 0x02ff02ff; /* -1, 2 */
                w->r[12 + j][i] = 0x04030201;
                w->r[16 + j][i] = j;
            }
            static const uint32_t indices[] = {0x88888888, 0xdddddddd, 0x44444444, 0xeeeeeeee};
            w->r[8][i] = indices[i % 4];
        }
        step(w);
        for (unsigned i = 0; i < LANES; i++) {
            for (unsigned j = 0; j < 4; j++) {
                unsigned sum = j < 2 ? 3 : 5;
                if (wide) {
                    sum += j < 2 ? 5 : 6;
                }
                assert(w->r[4 + j][i] == 8 * sum + j);
            }
        }
    }

    B200* s = (B200*)engine;
    /* Sparse UTCIMMA and UTCQMMA. B occupies 64 bytes per column.
     * The first and second groups of 32 use different selectors. */
    for (unsigned fp8 = 0; fp8 < 2; fp8++) {
        Warp* w = probe(0x00ff0408070079ea, fp8 ? 0x0f800306 : 0x0f800106);
        s->grid.shared_size = 1024;
        CTA* cta = s->cta;
        cta->allocations = 1;
        w->u[4] = 8;
        w->u[5] = (8u << 24) | (1u << 17) | (fp8 ? 0x14 : 0x24);
        w->u[6] = 16;
        w->u[7] = 0;
        w->u[8] = 0x00080000;
        w->u[9] = 0x4008;
        for (unsigned i = 0; i < 512; i += 4) {
            stl_le_p(cta->shared + i, fp8 ? 0x48444038 : 0x04030201);
        }
        for (unsigned i = 0; i < TM_ROWS; i++) {
            memset(cta->tm[i], fp8 ? 0x38 : 1, 32);
            cta->tm[i][8] = 0x88888888;
            cta->tm[i][9] = i & 1 ? 0xdddddddd : 0x44444444;
        }
        step(w);
        for (unsigned i = 0; i < TM_ROWS; i++) {
            unsigned sum = 8 * (4 + (i & 1 ? 6 : 3));
            for (unsigned j = 0; j < 8; j++) {
                assert(cta->tm[i][16 + j] == (fp8 ? quarters(4 * sum) : sum));
            }
        }
    }
}

static void check_sparse_bytes_mn(void) {
    /* MN-major 128x16x64. Compressed A is U8 or E4M3, dense B is
     * S8 or E5M2. The third case also scales odd output columns. */
    B200* s = (B200*)engine;
    static const uint8_t e5m2[] = {0x3c, 0x40, 0x42, 0x44}; /* 1..4 */
    for (unsigned mode = 0; mode < 3; mode++) {
        bool fp8 = mode != 0, scaled = mode == 2;
        Warp* w = probe(scaled ? 0x000c040a08007dea : 0x00ff040a080075ea,
                        fp8 ? 0x0f800306 : 0x0f800106);
        CTA* cta = s->cta;
        cta->allocations = 1;
        s->grid.shared_size = 4096 + 1024;
        w->u[4] = 16;
        w->u[5] = 0x08058404 | (scaled ? 0x800000 : fp8 ? 0x10
                                                        : 0x20);
        w->u[8] = 0x00080000;
        w->u[9] = 0x4020;
        w->u[10] = 0x00080100;
        w->u[11] = 0x4040;
        w->u[12] = 20;
        w->u[13] = 24;
        for (unsigned i = 0; i < TM_ROWS; i++) {
            cta->tm[i][16] = 0x88888888; /* 0,2 in the first half of K */
            cta->tm[i][17] = i & 1 ? 0xdddddddd : 0x44444444;
            memset(&cta->tm[i][20], 127, 16);
            cta->tm[i][24] = 127 + (i & 1);
            unsigned a = i & 2 ? 2 : 1;
            for (unsigned k = 0; k < 32; k++) {
                unsigned index = i / 16 * 512 + k * 16 + i % 16;
                cta->shared[index] = fp8 ? 0x30 + 8 * a : a;
            }
        }
        for (unsigned k = 0; k < 64; k++) {
            unsigned b = fp8 ? e5m2[k % 4] : 1 + k % 4;
            for (unsigned j = 0; j < 16; j++) {
                cta->shared[4096 + k * 16 + j] = j & 1 ? (fp8 ? b | 0x80 : -b) : b;
            }
        }
        step(w);
        for (unsigned i = 0; i < TM_ROWS; i++) {
            int sum = 8 * (i & 2 ? 2 : 1) * (4 + (i & 1 ? 6 : 3));
            for (unsigned j = 0; j < 16; j++) {
                int expected = j & 1 ? -sum * (scaled ? 2 : 1) : sum;
                assert(cta->tm[i][j] == (fp8 ? quarters(4 * expected) : (uint32_t)expected));
            }
        }
        /* Reject 32-byte swizzle atoms for INT8 and sub-byte B
         * in the sparse MN-major FP8 path. */
        if (fp8) {
            w->u[5] |= 2 << 10;
        } else {
            w->u[11] |= 1 << 29;
        }
        w->pc = VA(image);
        unsigned budget = 1;
        assert(!b200_issue(s, &budget) && engine->cmd.error == AEMU_ACCEL_UNSUPPORTED);
    }
}

static void check_sparse_mn(void) {
    /* UTCHMMA 128x8x32. Both operands are MN-major. Each group of
     * eight A rows stores 16 compressed values per row, B has all 32. */
    B200* s = (B200*)engine;
    static const uint16_t values[][4] = {
        {0x3c00, 0x4000, 0x4200, 0x4400}, /* FP16 1..4 */
        {0x3f80, 0x4000, 0x4040, 0x4080}, /* BF16 1..4 */
    };
    for (unsigned bf16 = 0; bf16 < 2; bf16++) {
        Warp* w = probe(0x00ff040a080075ea, 0x0f800006);
        CTA* cta = s->cta;
        cta->allocations = 1;
        s->grid.shared_size = 4096 + 512;
        w->u[4] = 8;
        w->u[5] = 0x08038014 | (bf16 ? 0x480 : 0);
        w->u[8] = 0x00080000;
        w->u[9] = 0x4010;
        w->u[10] = 0x00080100;
        w->u[11] = 0x4020;
        for (unsigned i = 0; i < 128; i++) {
            cta->tm[i][8] = 0xdddd8888; /* Select positions 0,2 or 1,3. */
            for (unsigned k = 0; k < 16; k++) {
                unsigned index = i / 8 * 128 + k * 8 + i % 8;
                stw_le_p(cta->shared + 2 * index, values[bf16][k % 2]);
            }
        }
        for (unsigned k = 0; k < 32; k++) {
            for (unsigned j = 0; j < 8; j++) {
                stw_le_p(cta->shared + 4096 + k * 16 + j * 2, values[bf16][(k + j) % 4]);
            }
        }
        step(w);
        for (unsigned i = 0; i < 128; i++) {
            for (unsigned j = 0; j < 8; j++) {
                unsigned pos = j + ((i >> 3) & 1);
                unsigned sum = 8 * (1 + pos % 4 + 2 * (1 + (pos + 2) % 4));
                assert(cta->tm[i][j] == quarters(4 * sum));
            }
        }
    }
}

static void check_mma_wide_scales(void) {
    /* UTCOMMA.4X with packed NVFP4 ones. Odd N=192 tiles skip the
     * first 64 columns in the same B scale block used by N=256. */
    B200* s = (B200*)engine;
    for (unsigned n = 192; n <= 256; n += 64) {
        Warp* w = probe(0x800c040a080075ea, 0x0f800006);
        CTA* cta = s->cta;
        s->grid.shared_size = 12288;
        memset(cta->shared, 0x22, s->grid.shared_size);
        cta->allocations = 0x1ff;
        w->u[5] = 0x08000480 | ((n / 8) << 17);
        w->u[8] = 0x00800000;
        w->u[10] = 0x01000100;
        w->u[9] = w->u[11] = 0x4008;
        w->u[12] = 256;
        w->u[13] = 260 + (256 - n) / 32;
        for (unsigned row = 0; row < TM_ROWS; row++) {
            memset(&cta->tm[row][256], 0x38, 16); /* A scales = 1 */
            for (unsigned col = 0; col < 8; col++) {
                /* Vary B's first 16-element K block across all eight words. */
                cta->tm[row][260 + col] = 0x38383838 + 8 * ((col + row) % 8);
            }
        }
        step(w);
        for (unsigned i = 0; i < TM_ROWS; i++) {
            for (unsigned j = 0; j < n; j++) {
                unsigned column = 256 - n + j;
                unsigned scale = 1u << ((column / 32 + column) % 8);
                assert(cta->tm[i][j] == quarters(4 * 16 * (scale + 3)));
            }
        }
    }
}

static void check_mma_tf32_mn(void) {
    /* UTMALDG.2D loads 32x4 TF32 tiles with CUTLASS's Swizzle<2,5,2>.
     * Each dense K group contains four A tiles and one B tile. The
     * sparse product reuses A with four additional B tiles. */
    B200* s = (B200*)engine;
    Warp* w = probe(0x00000008040075b4, 0x08008000);
    s->grid.shared_size = 8192;
    uint8_t* desc = (uint8_t*)ram.src;
    memset(desc, 0, 64);
    stq_le_p(desc, VA(other));
    stl_le_p(desc + 8, 0x96390); /* TF32, 128B swizzle, 32B atomicity */
    stl_le_p(desc + 12, 8);
    desc[55] = 31;
    desc[56] = 55;
    stl_le_p(desc + 32, desc[55]);
    stl_le_p(desc + 36, desc[56]);
    for (unsigned k = 0; k < 8; k++) {
        for (unsigned i = 0; i < 160; i++) {
            unsigned tile = k / 4 * 5 + i / 32;
            int value = i < 128 ? 2 * left(i, k) + 1 : right(k, i - 128);
            ram.other[tile * 128 + k % 4 * 32 + i % 32] = quarters(4 * value);
        }
    }
    for (unsigned k = 0; k < 16; k++) {
        for (unsigned j = 0; j < 32; j++) {
            ram.other[1280 + k * 32 + j] = quarters(4 * right(k, j));
        }
    }
    w->u[4] = VA(src);
    w->u[5] = VA(src) >> 32;
    w->u[8] = 1024;
    w->u[9] = 256;
    expect_tile(0, 7168);
    step(w);
    while (s->tiles.count) {
        assert(b200_advance_tile(s));
    }

    /* UTCHMMA, 128x32x8 dense or 128x32x16 sparse. Both operands are
     * MN-major. Rows eight apart share the low and high metadata halves. */
    const uint64_t mma[] = {0x00ff040a080075ea, 0x0f800006};
    code_address(mma, sizeof(mma));
    s->cta->allocations = 3;
    w->u[8] = 0x00200040; /* A starts at 1024, tile stride 512 */
    w->u[9] = 0x200040a0; /* Layout 1, K group stride 2560 */
    for (unsigned i = 0; i < TM_ROWS; i++) {
        s->cta->tm[i][32] = 0xeeee4444;
        s->cta->tm[i][33] = 0x4444eeee;
    }
    for (unsigned mode = 0; mode < 3; mode++) {
        bool sparse = mode != 0;
        unsigned selector = mode == 2;
        w->pc = VA(image);
        w->u[4] = sparse ? 32 : 0;
        w->u[5] = sparse ? 0x08098914 | selector : 0x08098910;
        w->u[10] = sparse ? 0x00200180 : 0x002000c0;
        w->u[11] = sparse ? 0x20004020 : 0x200040a0;
        step(w);
        for (unsigned i = 0; i < TM_ROWS; i++) {
            unsigned odd = ((i >> 3) ^ selector) & 1;
            for (unsigned j = 0; j < 32; j++) {
                int sum = 0;
                for (unsigned k = 0; k < 8; k++) {
                    sum += (2 * left(i, k) + 1) * right(sparse ? 2 * k + odd : k, j);
                }
                assert(s->cta->tm[i][j] == quarters(4 * sum));
            }
        }
    }

    /* The same 128-byte swizzle with 16-byte atoms is invalid for TF32. */
    w->u[11] = 0x40004020;
    w->pc = VA(image);
    unsigned budget = 1;
    assert(!b200_issue(s, &budget) && engine->cmd.error == AEMU_ACCEL_UNSUPPORTED);
}

static void check_mma_accumulator(void) {
    /* Fill A from TMEM. Each of the 128 x 8 outputs starts at 16. */
    B200* s = (B200*)engine;
    uint64_t insn[] = {0x00ff040a080079ea, 0x0f900006};
    Warp* w = probe(insn[0], insn[1]);
    CTA* cta = s->cta;
    s->grid.shared_size = 256;
    cta->allocations = 1;
    w->u[5] = 0x08020010;
    w->u[8] = 16;
    w->u[10] = 0x00080000;
    w->u[11] = 0x4008;
    for (unsigned i = 0; i < TM_ROWS; i++) {
        for (unsigned j = 0; j < 8; j++) {
            cta->tm[i][16 + j] = 0x3c003c00;
        }
    }
    for (unsigned j = 0; j < 256; j += 2) {
        stw_le_p(cta->shared + j, 0x3c00);
    }
    step(w);

    /* Keep the snapshot of A while doubling B. D scales by 2^-2
     * only on lanes enabled for writeback. */
    for (unsigned i = 0; i < TM_ROWS; i++) {
        memset(&cta->tm[i][16], i, 32);
    }
    for (unsigned j = 0; j < 256; j += 2) {
        stw_le_p(cta->shared + j, 0x4000);
    }
    w->u[12] = 0x80000001;
    w->u[13] = 1;
    w->u[14] = 1 << 4;
    w->u[15] = 0x80000000;
    insn[0] = 0x000c040a080079ea;
    insn[1] = 0x0bd01006;
    code_address(insn, sizeof(insn));
    w->pc = VA(image);
    step(w);
    for (unsigned i = 0; i < TM_ROWS; i++) {
        bool disabled = i == 0 || i == 31 || i == 32 || i == 68 || i == 127;
        for (unsigned j = 0; j < 8; j++) {
            assert(cta->tm[i][j] == quarters(4 * (disabled ? 16 : 36)));
        }
    }

    /* Last use negates the snapshot. ASHIFT advances the actual TMEM
     * tile one row per partition and leaves every last row alone. */
    w->u[5] |= 1 << 13;
    insn[0] = 0x00ff040a080079ea;
    insn[1] = 0x0fc00406;
    code_address(insn, sizeof(insn));
    w->pc = VA(image);
    step(w);
    for (unsigned i = 0; i < TM_ROWS; i++) {
        unsigned next = i % 32 == 31 ? i : i + 1;
        for (unsigned j = 0; j < 8; j++) {
            assert(cta->tm[i][j] == quarters(-128));
            assert(cta->tm[i][16 + j] == next * 0x01010101u);
        }
    }
    w->pc = VA(image);
    unsigned budget = 1;
    assert(!b200_issue(s, &budget) && engine->cmd.error == AEMU_ACCEL_UNSUPPORTED);
}

static void check_mma_half_output(void) {
    /* UTCQMMA, 128x16x32. A is ±(1, 2^-5) in E4M3. B starts with
     * (1 + j%4 / 4, 2^-6) in E5M2. Each dot falls exactly halfway
     * between two FP16 values and rounds toward the even significand. */
    B200* s = (B200*)engine;
    uint64_t mma[] = {0x00ff040a080075ea, 0x0f800306};
    Warp* w = probe(mma[0], mma[1]);
    CTA* cta = s->cta;
    s->grid.shared_size = 4608;
    memset(cta->shared, 0, s->grid.shared_size);
    cta->allocations = 1;
    w->u[5] = 0x08040400;
    w->u[8] = 0x00800000;
    w->u[10] = 0x00100100;
    w->u[9] = w->u[11] = 0x4008;
    for (unsigned i = 0; i < TM_ROWS; i++) {
        stw_le_p(cta->shared + i * 16, i & 1 ? 0x90b8 : 0x1038);
    }
    for (unsigned j = 0; j < 16; j++) {
        stw_le_p(cta->shared + 4096 + j * 16, 0x243c + j % 4);
    }
    step(w);
    for (unsigned i = 0; i < TM_ROWS; i++) {
        for (unsigned j = 0; j < 16; j++) {
            assert(cta->tm[i][j] == ((i & 1) << 15 | 0x3c00 | (j % 4) << 8));
        }
    }

    /* Subtract the unrounded product. The residual is ±2^-11. */
    w->u[5] |= 1 << 13;
    mma[1] = 0x0b800306;
    w->pc = code_address(mma, sizeof(mma));
    step(w);
    for (unsigned i = 0; i < TM_ROWS; i++) {
        for (unsigned j = 0; j < 16; j++) {
            assert(cta->tm[i][j] == (i & 1 ? 0x1000 : 0x9000));
        }
    }
}

static void check_paired_mma_mask(void) {
    /* Layout B splits 16 columns over two 64-lane stripes in each
     * CTA. Each of the eight mask words suppresses a different lane. */
    B200* s = (B200*)engine;
    Warp* w = cluster_load(0x00080412100075ea, 0x0fa00006);
    w->u[4] = 0;
    w->u[5] = 0x08040010;
    w->u[16] = 0x00400000;
    w->u[17] = 0x4008;
    w->u[18] = 0x00080080;
    w->u[19] = 0x4008;
    for (unsigned j = 0; j < 8; j++) {
        w->u[8 + j] = 1u << j;
    }
    s->grid.shared_size = 2304;
    for (unsigned c = 0; c < 2; c++) {
        CTA* cta = s->resident[c];
        cta->allocations = 1;
        memset(cta->tm, 0, sizeof(cta->tm));
        for (unsigned j = 0; j < 2048; j += 2) {
            stw_le_p(cta->shared + j, c ? 0x4000 : 0x3c00);
        }
        for (unsigned j = 2048; j < 2304; j += 2) {
            stw_le_p(cta->shared + j, c ? 0x4400 : 0x3c00);
        }
    }
    step(w);
    for (unsigned i = 0; i < 2 * TM_ROWS; i++) {
        unsigned rank = i / TM_ROWS, row = i % TM_ROWS;
        uint32_t expected = i % 32 == i / 32 ? 0 : quarters(64 << (rank + 2 * (row / 64)));
        for (unsigned j = 0; j < 8; j++) {
            assert(s->resident[rank]->tm[row][j] == expected);
        }
    }
}

static void check_collectors(void) {
    B200* s = (B200*)engine;
    /* UTCHMMA.WS. Fill buffer 1, overwrite shared B, then reuse the
     * original tile. Layout G stripes columns over four warp groups. */
    uint64_t insn[] = {0x00ff040a080075ea, 0x0f8a8006};
    Warp* w = probe(insn[0], insn[1]);
    s->grid.shared_size = 6144;
    CTA* cta = s->cta;
    cta->allocations = 1;
    w->u[5] = (2u << 24) | (16u << 17) | 0x10;
    w->u[6] = 0;
    w->u[8] = 0x00200000;
    w->u[9] = 0x4008;
    w->u[10] = 0x00800080;
    w->u[11] = 0x4008;
    for (unsigned i = 0; i < 1024; i += 2) {
        stw_le_p(cta->shared + i, 0x3c00);
    }
    for (unsigned k = 0; k < 2; k++) {
        for (unsigned col = 0; col < 128; col++) {
            for (unsigned j = 0; j < 8; j++) {
                stw_le_p(cta->shared + 2048 + 2048 * k + 16 * col + 2 * j,
                         0x3c00 + (col / 16) * 0x400);
            }
        }
    }
    step(w);
    memset(cta->shared + 2048, 0, 4096);
    /* PTX zero-column mask example 4. Skip the first two source
     * columns and use four distinct local patterns within a 64-wide view. */
    w->u[5] = (2u << 24) | (8u << 17) | 0x10;
    insn[0] = 0x000c040a080075ea;
    insn[1] = 0x0f8e8006;
    w->u[12] = 0x01020100;
    w->u[13] = 0x02030283;
    code_address(insn, sizeof(insn));
    w->pc = VA(image);
    step(w);
    const unsigned patterns[] = {0x07, 0x43, 0x1c, 0x38};
    for (unsigned j = 0; j < 64; ++j) {
        unsigned stripe = j / 16;
        bool zero = patterns[stripe] & (1u << ((j % 16) % 7));
        assert(cta->tm[stripe * 32][j % 16] == (zero ? 0 : quarters(64 << ((j + 2) / 16))));
    }
    /* A mask never changes the saved B values. */
    insn[0] = 0x00ff040a080075ea;
    for (unsigned last = 0; last < 2; last++) {
        insn[1] = last ? 0x0f8c8006 : 0x0f8e8006;
        code_address(insn, sizeof(insn));
        w->pc = VA(image);
        memset(cta->tm, 0, sizeof(cta->tm));
        step(w);
        for (unsigned i = 0; i < TM_ROWS; i++) {
            for (unsigned j = 0; j < 16; j++) {
                assert(cta->tm[i][j] == quarters(64 << (i / 32)));
            }
        }
        assert(!!cta->collector_key[1] == !last);
    }
}
