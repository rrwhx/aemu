/* Special registers, lane exchange, voting and divergent control flow. */
static void check_special(void) {
    /* Predication selects destinations only. The lane masks still
     * include inactive neighbours at either end of the warp. */
    for (unsigned sr = 0x38; sr <= 0x3c; sr++) {
        Warp* w = probe(0x00050919, sr << 8); /* @P0 S2R R5, SR_*MASK */
        uint32_t active = w->pred[0] = 0xd5555555;
        step(w);
        for (unsigned i = 0; i < LANES; i++) {
            uint32_t expected = 0;
            for (unsigned j = 0; j < LANES; j++) {
                const bool select[] = {j == i, j<i, j <= i, j> i, j >= i};
                expected |= (uint32_t)select[sr - 0x38] << j;
            }
            assert(w->r[5][i] == ((active >> i) & 1 ? expected : 0));
        }
    }
    Warp* w = probe(0x00057919, 0x200); /* SR_VIRTCFG */
    step(w);
    assert((w->r[5][0] >> 8) == THREADS_PER_SM / LANES);
    const uint64_t code[] = {0x00057919, 0x300, 0x794d, 0x03800000}; /* SR_VIRTID */
    descriptor(code, MAX_CTAS, 2 * LANES);
    direct();
    for (unsigned slot = 0; slot < MAX_CTAS; slot++) {
        w = ((B200*)engine)->resident[slot]->warp;
        unsigned first = slot / GB100_SMS * 2;
        assert((w[0].r[5][31] >> 8) == first && (w[1].r[5][0] >> 8) == first + 1);
    }

    w = probe(0x000679c3, 0x3200); /* S2UR UR6, SR_SMEMSZ */
    ((B200*)engine)->grid.shared_size = 8192;
    step(w);
    assert(w->u[6] == 8192);

    /* CS2R takes a single 64-bit sample and broadcasts it. */
    w = probe(0x00027805, 0x15000);
    engine->cmd.steps = UINT64_C(0x12345678abcdef01);
    step(w);
    assert(pair(w, 2, 0) == engine->cmd.steps);
    w = probe(0x00057805, 0x5100);
    engine->cmd.steps = UINT64_C(0x12345678abcdef01);
    step(w);
    assert(w->r[5][0] == 0x12345678);

    w = probe(0x00027805, 0x15200); /* SR_GLOBALTIMERLO, standalone CUDA */
    MachineState* machine = engine->machine;
    engine->machine = NULL;
    uint64_t before = host_monotonic_ns();
    step(w);
    uint64_t after = host_monotonic_ns();
    engine->machine = machine;
    uint64_t sample = pair(w, 2, 0);
    assert(before <= sample && sample <= after && pair(w, 2, 31) == sample);
}

static void check_shuffle(void) {
    /* @P1 SHFL P0, R6, R6, index, clamp. Each group of eight has
     * lanes 0, 3, 4 and 7 active. Every selected source participates. */
    static const unsigned forms[] = {0x389, 0x589, 0x989, 0xf89};
    static const uint8_t source[][8] = {
        {3, 3, 3, 3, 3, 3, 3, 3}, /* IDX 3 */
        {0, 1, 2, 3, 0, 1, 2, 3}, /* UP 4 */
        {4, 5, 6, 7, 4, 5, 6, 7}, /* DOWN 4 */
        {3, 2, 1, 0, 7, 6, 5, 4}, /* BFLY 3 */
    };
    static const uint32_t valid[] = {UINT32_MAX, 0xf0f0f0f0, 0x0f0f0f0f, UINT32_MAX};
    const uint32_t active = 0x99999999, old = 0x55555555;
    for (unsigned mode = 0; mode < ARRAY_SIZE(source); mode++) {
        unsigned index = mode == 1 || mode == 2 ? 4 : 3;
        unsigned clamp = mode == 1 ? 0x1800 : 0x181f;
        for (unsigned f = 0; f < ARRAY_SIZE(forms); f++) {
            uint64_t lo = 0x06061000 | forms[f] | (uint64_t)mode << 58;
            lo |= forms[f] & 0x800 ? (uint64_t)index << 53 : UINT64_C(2) << 32;
            lo |= forms[f] & 0x400 ? (uint64_t)clamp << 40 : 0;
            Warp* w = probe(lo, forms[f] & 0x400 ? 0 : 7);
            w->pred[0] = old;
            w->pred[1] = active;
            for (unsigned i = 0; i < LANES; i++) {
                w->r[2][i] = index;
                w->r[6][i] = 100 + i;
                w->r[7][i] = clamp;
            }
            step(w);
            assert(w->pred[0] == ((old & ~active) | (valid[mode] & active)));
            for (unsigned i = 0; i < LANES; i++) {
                unsigned src = (i & ~7u) + source[mode][i % 8];
                assert(w->r[6][i] == 100 + (active & (1u << i) ? src : i));
            }
        }
    }
}

static void check_vote(void) {
    /* @P1 VOTE[U] R2, P0, !P0. Ballots exclude inactive lanes even
     * when the predicate result aliases the input. */
    static const struct {
        uint32_t input;
        bool pass[3]; /* ALL, ANY, EQ */
    } cases[] = {
        {0, {false, false, true}},
        {UINT32_MAX, {true, true, true}},
        {0x11111111, {false, true, false}},
    };
    const uint32_t active = 0x80500108;
    for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
        uint32_t votes = cases[i].input & active, old = ~cases[i].input;
        for (unsigned mode = 0; mode < ARRAY_SIZE(cases[i].pass); mode++) {
            bool pass = cases[i].pass[mode];
            for (unsigned u = 0; u < 2; u++) {
                Warp* w = probe(u ? 0x021886 : 0x021806, 0x04000000 | mode << 8);
                set_upred(w, 0, !pass);
                w->pred[0] = old;
                w->pred[1] = active;
                step(w);
                if (u) {
                    assert(w->u[2] == votes && upred(w, 0) == pass);
                    assert(w->pred[0] == old);
                } else {
                    assert(w->pred[0] == ((old & ~active) | (pass ? active : 0)));
                    for (unsigned j = 0; j < LANES; j++) {
                        assert(w->r[2][j] == (active & (1u << j) ? votes : 0));
                    }
                }
            }
        }
    }
}

static void check_match(void) {
    const uint32_t active = 0xb51e855a;
    for (unsigned wide = 0; wide <= 1; wide++) {
        /* @P1 MATCH.ANY writes over the low or high half of the key.
         * Low words repeat every four lanes, full keys every eight. */
        unsigned last = 2 + wide;
        Warp* w = probe(wide ? 0x020313a1 : 0x020213a1, 0xe8000 | wide << 9);
        w->pred[1] = active;
        for (unsigned i = 0; i < LANES; i++) {
            w->r[2][i] = i % 4;
            w->r[3][i] = i / 4 % 2;
        }
        step(w);
        assert(w->pred[1] == active);
        for (unsigned i = 0; i < LANES; i++) {
            uint32_t group = wide ? 0x01010101u << (i % 8) : 0x11111111u << (i % 4);
            uint32_t old = wide ? i / 4 % 2 : i % 4;
            assert(w->r[last][i] == (active & (1u << i) ? active & group : old));
        }
        /* @P1 MATCH.ALL P1, R7, R2. Lane zero is inactive, lane 31
         * can break unanimity by changing only the last key word. */
        for (unsigned same = 0; same <= 1; same++) {
            w = probe(0x020713a1, 0x20000 | wide << 9);
            w->pred[1] = active;
            w->r[last][0] = 1;
            w->r[last][31] = !same;
            memset(w->r[7], 0xff, sizeof(w->r[7]));
            step(w);
            uint32_t result = same ? active : 0;
            assert(w->pred[1] == result);
            for (unsigned i = 0; i < LANES; i++) {
                assert(w->r[7][i] == (active & (1u << i) ? result : UINT32_MAX));
            }
        }
    }
}

/* The same instruction with PT and P0 must agree on all participating
 * lanes. Include register aliases, immediates and a changing uniform. */
static void check_warp(void) {
    static const uint64_t ops[][2] = {
        {0x0000000b0a007211, 0x078e28ff}, /* LEA R0, R10, R11, 5 */
        {0x0000ffff00007812, 0x078ec0ff}, /* LOP3.LUT R0, R0, 0xffff, RZ, 0xc0 */
        {0x0000000400007c10, 0x0fffe0ff}, /* IADD3 R0, PT, PT, R0, UR4, RZ */
        {0x0000001005007226, 0x000006ff}, /* IDP.4A.S8.S8 R0, R5, R16, RZ */
        {0x0000000605007224, 0x078e0200}, /* IMAD R0, R5, R6, R0 */
        {0x89abcdef05007424, 0x078e0200}, /* IMAD R0, R5, R0, imm */
        {0x0000000400007c24, 0x0f8e0207}, /* IMAD R0, R0, UR4, R7 */
        {0xf6eaddcf00007416, 0x00000006}, /* PRMT R0, R0, R6, imm */
        {0x0000000605007223, 0x00010000}, /* FFMA.FTZ R0, R5, R6, R0 */
        {0x0000000600007223, 0x00008005}, /* FFMA.RP R0, R0, R6, R5 */
        {0x0000df00ff007b82, 0x00000800}, /* LDC R0, c[0][0x37c] */
        {0x0000000000007919, 0x00002100}, /* S2R R0, SR_TID.X */
    };
    uint32_t seed = 5;
    for (unsigned j = 0; j < ARRAY_SIZE(ops); j++) {
        uint32_t full[LANES];
        for (int pass = 0; pass < 2; pass++) {
            uint64_t lo = ops[j][0];
            Warp* w = probe(pass ? lo & ~UINT64_C(0x7000) : lo, ops[j][1]);
            w->pred[0] = 0x8792ace0;
            w->u[4] = seed;
            for (unsigned i = 0; i < LANES; i++) {
                for (unsigned r = 0; r < 17; r++) {
                    w->r[r][i] = seed + 0xafff1234u * i + r * 0xc23451;
                }
            }
            uint32_t old[LANES];
            memcpy(old, w->r[0], sizeof(old));
            step(w);
            if (!pass) {
                memcpy(full, w->r[0], sizeof(full));
            } else {
                for (unsigned i = 0; i < LANES; i++) {
                    assert(w->r[0][i] == (w->pred[0] & (1u << i) ? full[i] : old[i]));
                }
            }
        }
        seed *= 17857423;
    }

    /* A warp can span multiple rows of a multidimensional block. */
    Warp* w = probe(0x7919, 0x2200); /* S2R R0, SR_TID.Y */
    B200* s = (B200*)engine;
    s->grid.shape.block[0] = 8;
    s->grid.shape.block[1] = 4;
    step(w);
    for (unsigned i = 0; i < LANES; i++) {
        assert(w->r[0][i] == i / 8);
    }
}

/* Split into three paths. A wait for lanes 0 and 1 must leave lanes
 * 2 and 3 free to synchronize at another PC and then join lane 1. */
static void check_warp_sync(void) {
    uint64_t code[] = {
        0x0000000000087348,
        0x03c00000, /* WARPSYNC.COLLECTIVE R0 */
        0x0000000000087348,
        0x03c00000,
        0x794d,
        0x03800000,
    };
    descriptor(code, 1, 4);
    accel_submit(engine, VA(qmd), 1);
    B200* s = (B200*)engine;
    Warp* w = &s->resident[0]->warp[0];
    w->divergent = true;
    w->lane_pc[0] = VA(image);
    w->lane_pc[1] = VA(image) + 32;
    w->lane_pc[2] = w->lane_pc[3] = VA(image) + 16;
    w->r[0][0] = w->r[0][1] = 3;
    w->r[0][2] = w->r[0][3] = 12;
    unsigned budget = 8;
    assert(b200_issue(s, &budget) && w->warp_wait == 1);
    assert(b200_issue(s, &budget) && w->warp_wait == 1);
    assert(b200_issue(s, &budget) && !w->warp_wait && w->live == 1);

    /* An executing lane outside the exclusive mask is invalid. */
    w = probe(0x0c007348, 0x03a00000);
    for (unsigned i = 0; i < LANES; i++) {
        w->r[12][i] = UINT32_MAX ^ (1u << 7);
    }
    assert(!b200_issue(s, &budget));
    assert(engine->cmd.error == AEMU_ACCEL_DEVICE_ERROR && engine->cmd.detail == 7);
}

static void check_warp_progress(void) {
    /* BRA.U in the R620 llama.cpp run. The uniform hint is outside
     * the split PC-relative displacement. */
    Warp* w = probe(0x0000001d004c7947, 0x000fea0003800000);
    unsigned budget = 1;
    assert(b200_issue((B200*)engine, &budget));
    assert(w->pc == VA(image) + 0x1d40 && !w->divergent);

    /* Lane zero takes a uniform branch to a block placed after the
     * other path. Both paths use the same reconvergence register. */
    const uint64_t paths[] = {
        0x005000017945,
        0x03800100, /* BSSY B1, 0x60 */
        0x0001000c7947,
        0x03800000, /* BRA.U 0x50 */
        0x001000017945,
        0x03800100, /* BSSY B1, 0x40 */
        0x000000017941,
        0x03800100, /* BSYNC B1 */
        0x794d,
        0x03800000, /* EXIT */
        0x000000017941,
        0x03800100, /* BSYNC B1 */
        0x794d,
        0x03800000, /* EXIT */
    };
    descriptor(paths, 1, 2);
    accel_submit(engine, VA(qmd), 1);
    w = &((B200*)engine)->resident[0]->warp[0];
    w->divergent = true;
    w->lane_pc[0] = VA(image);
    w->lane_pc[1] = VA(image) + 32;
    for (unsigned i = 0; i < 7; i++) {
        assert(b200_issue((B200*)engine, &budget));
    }
    assert(!w->live && !w->join[1] && !w->sync_wait);

    /* Two lower paths spin independently. The third path must be
     * allowed to issue and terminate before either loop runs twice. */
    const uint64_t loop[] = {
        0xfffffffc00fc7947,
        0x0383ffff, /* BRA to self */
        0xfffffffc00fc7947,
        0x0383ffff,
        0x794d,
        0x03800000, /* EXIT */
    };
    descriptor(loop, 1, 3);
    accel_submit(engine, VA(qmd), 1);
    B200* s = (B200*)engine;
    w = &s->resident[0]->warp[0];
    w->divergent = true;
    budget = 4;
    for (unsigned i = 0; i < 3; i++) {
        w->lane_pc[i] = VA(image) + 16 * i;
    }
    for (unsigned i = 0; i < 4; i++) {
        assert(b200_issue(s, &budget) && s->pc == VA(image) + (i % 3) * 16);
    }
    assert(w->live == 3);
}
