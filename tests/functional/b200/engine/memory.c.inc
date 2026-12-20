/* Global, shared, local and texture access, including atomic effects. */
/* A full, ordered span and an interior lane outside the span can have
 * identical endpoints. Both the low and high address words matter. */
static void check_global(void) {
    B200* s = (B200*)engine;
    for (int shuffle = 0; shuffle <= 1; shuffle++) {
        Warp* w = probe(0x0000000402027981, 0x0c1e1900); /* LDG.E R2, [R2.64] */
        s->vm.data[DMA_READ] = (GpuMapping){VA(src), (uint8_t*)ram.src, LANES * 4};
        for (unsigned i = 0; i < LANES; i++) {
            ram.src[i] = 777 + i;
            w->r[2][i] = (uint32_t)VA(src) + 4 * (shuffle && i == 5 ? 17 : i);
            w->r[3][i] = VA(src) >> 32;
        }
        step(w);
        for (unsigned i = 0; i < LANES; i++) {
            assert(w->r[2][i] == ram.src[shuffle && i == 5 ? 17 : i]);
        }
    }
    /* Gather within a cached page. The last lane crosses its upper
     * bound in the failing case. The destination aliases the base. */
    for (unsigned bad = 0; bad <= 1; bad++) {
        Warp* w = probe(0x0000000402027981, 0x0c1e9500); /* LDG.E.U16.CONSTANT */
        s->vm.data[DMA_READ] = (GpuMapping){VA(src), (uint8_t*)ram.src, LANES * 4};
        uint32_t address[LANES];
        for (unsigned i = 0; i < LANES; i++) {
            ram.src[i] = 0x80001234u + (i << 16);
            address[i] = VA(src) + 4 * (LANES - 1 - i) + 2;
            w->r[2][i] = address[i];
            w->r[3][i] = (VA(src) >> 32) + (bad && i == LANES - 1);
        }
        if (bad) {
            unsigned budget = 1;
            assert(!b200_issue(s, &budget) && engine->cmd.fault == VA(src) + 2 + (1ULL << 32));
            assert(w->pc == VA(image) && !memcmp(w->r[2], address, sizeof(address)));
        } else {
            step(w);
            for (unsigned i = 0; i < LANES; i++) {
                assert(w->r[2][i] == 0x8000 + LANES - 1 - i);
            }
        }
    }
    /* A contiguous STG.U8 or STG.U16 only writes the indicated
     * bytes, even if the cached range ends exactly at lane 31. */
    for (unsigned size = 1; size <= 2; size++) {
        Warp* w = probe(0x000000070c007986, size == 1 ? 0x0c101106 : 0x0c101506);
        uint8_t* data = (uint8_t*)ram.other;
        unsigned bytes = LANES * size;
        memset(data, 0x5a, bytes + 4);
        s->vm.data[DMA_WRITE] = (GpuMapping){VA(other), data, bytes};
        for (unsigned i = 0; i < LANES; i++) {
            w->r[7][i] = 0xdeadbe00 | i;
            w->r[12][i] = (uint32_t)VA(other) + i * size;
            w->r[13][i] = VA(other) >> 32;
        }
        step(w);
        for (unsigned i = 0; i < LANES; i++) {
            assert(ldn_le_p(data + i * size, size) == (size == 1 ? i : 0xbe00 | i));
        }
        assert(ldl_le_p(data + bytes) == 0x5a5a5a5a);
    }
    for (int bad = 0; bad <= 1; bad++) {
        Warp* w = probe(0x000000070c007986, 0x0c101906); /* STG.E [R12.64], R7 */
        s->vm.data[DMA_WRITE] = (GpuMapping){VA(other), (uint8_t*)ram.other, LANES * 4};
        for (unsigned i = 0; i < LANES; i++) {
            ram.other[i] = 11;
            w->r[7][i] = 31 + i;
            w->r[12][i] = (uint32_t)VA(other) + 4 * i;
            w->r[13][i] = (VA(other) >> 32) + (bad && i == 15);
        }
        if (bad) {
            unsigned budget = 1;
            assert(!b200_issue(s, &budget) && engine->cmd.fault == VA(other) + 60 + (1ULL << 32));
            assert(s->vm.retry_access == DMA_WRITE && w->pc == VA(image));
        } else {
            step(w);
        }
        for (unsigned i = 0; i < LANES; i++) {
            assert(ram.other[i] == (bad ? 11 : 31 + i));
        }
    }
}

static void check_copy_tail(void) {
    /* LDGSTS.E.128.ZFILL [R7], desc[UR6][R2.64+0x20], P0.
     * Each lane copies i % 16 bytes. A zero-length lane has no source. */
    B200* s = (B200*)engine;
    Warp* w = probe(0x0000002002077fae, 0x081e1806);
    w->u[7] = 0x14700000; /* createpolicy.fractional.L2::evict_last 0.5 */
    unsigned bytes = LANES * 16;
    uint8_t *src = (uint8_t*)ram.src, *dst = s->cta->shared;
    for (unsigned i = 0; i < bytes; i++) {
        src[i] = i | 1;
    }
    memset(dst, 0x5a, bytes);
    s->grid.shared_size = bytes;
    for (unsigned i = 0; i < LANES; i++) {
        unsigned n = i % 16;
        w->r[7][i] = i * 16;
        if (n) {
            w->pred[0] |= 1u << i;
            w->r[2][i] = 0x1000 + i * 16 + (16 - n) - 0x20;
        }
    }
    /* The final source byte is initially missing. No writes, including
     * zero fills, can become visible before the whole warp succeeds. */
    GpuMapping* map = &s->vm.data[DMA_READ];
    *map = (GpuMapping){0x1000, src, bytes - 2};
    unsigned budget = 1;
    assert(!b200_issue(s, &budget) && s->vm.retry_access == DMA_READ);
    assert(w->pc == VA(image) && engine->cmd.fault == 0x1000 + bytes - 16);
    for (unsigned i = 0; i < bytes; i++) {
        assert(dst[i] == 0x5a);
    }
    map->size = bytes - 1;
    engine->cmd.status = AEMU_ACCEL_BUSY;
    engine->cmd.error = engine->cmd.detail = engine->cmd.fault = 0;
    s->vm.retry_access = 0;
    step(w);
    for (unsigned i = 0; i < bytes; i++) {
        assert(dst[i] == (i % 16 < (i / 16) % 16 ? src[i] : 0));
    }
}

static void check_cache_hints(void) {
    /* LDG.E.LU.LTC64B, LDG.E.EL.LTC256B and LDG.E.NA. L2 prefetch
     * size is independent of both the displacement and the data width. */
    const uint32_t load[] = {0x0c3e1910, 0x0c2e1930, 0x0c5e1900};
    for (unsigned i = 0; i < ARRAY_SIZE(load); ++i) {
        Warp* w = probe(0x0000100402030981, load[i]);
        w->u[5] = 0x14700000;
        w->pred[0] = 1;
        w->r[2][0] = (uint32_t)VA(src);
        w->r[3][0] = VA(src) >> 32;
        ram.src[4] = 0x314159 + i;
        step(w);
        assert(w->r[3][0] == ram.src[4]);
    }
    const uint32_t store[] = {0x0c201906, 0x0c501906};
    for (unsigned i = 0; i < ARRAY_SIZE(store); ++i) {
        Warp* w = probe(0x0000040304000986, store[i]);
        w->u[7] = 0x1d00a020; /* createpolicy.range */
        w->pred[0] = 1;
        w->r[4][0] = (uint32_t)VA(other);
        w->r[5][0] = VA(other) >> 32;
        w->r[3][0] = 0x271828 + i;
        step(w);
        assert(ram.other[1] == w->r[3][0]);
    }
    /* @P0 ATOMG.E.ADD.STRONG.GPU PT, R5, desc[UR4][R4.64-4], R11.
     * A policy leaves the address intact. An unknown tag must fail
     * before the second increment. */
    ram.src[0] = 29;
    for (unsigned tag = 1; tag <= 2; tag++) {
        Warp* w = probe(0xfffffc0b040509a8, 0x081ef104);
        w->pred[0] = 1;
        w->u[5] = (tag << 28) | 0x04700000;
        w->r[4][0] = (uint32_t)VA(src) + 4;
        w->r[5][0] = VA(src) >> 32;
        w->r[11][0] = 17;
        if (tag == 1) {
            step(w);
            assert(w->r[5][0] == 29);
        } else {
            unsigned budget = 1;
            assert(!b200_issue((B200*)engine, &budget) && engine->cmd.error == AEMU_ACCEL_UNSUPPORTED);
        }
        assert(ram.src[0] == 46);
    }
    /* CCTL.E.PF1, PF2 and PML2 require no backing mapping. */
    const uint32_t prefetch[] = {0x100, 0x800100, 0x4800100};
    for (unsigned i = 0; i < ARRAY_SIZE(prefetch); ++i) {
        Warp* w = probe(0x0200798f, prefetch[i]);
        w->r[3][0] = UINT32_MAX;
        step(w);
    }
}

static void check_wide_memory(void) {
    /* ptxas 13.5.79 emits separate low and high quad registers for
     * each 256-bit access. The store exchanges their positions. */
    for (unsigned store = 0; store < 2; store++) {
        Warp* w = store ? probe(0xf800020c0408797f, 0x0f121804) : probe(0xfe0001040208797e, 0x0812190c);
        uint64_t addr = store ? VA(other) : VA(src);
        unsigned base = store ? 4 : 2;
        for (unsigned i = 0; i < LANES; i++) {
            w->r[base][i] = addr + 32 * i;
            w->r[base + 1][i] = addr >> 32;
            for (unsigned j = 0; j < 8; j++) {
                ram.src[8 + i * 8 + j] = 100 * i + j;
                w->r[8 + j][i] = store ? 100 * i + j : UINT32_MAX;
            }
        }
        step(w);
        for (unsigned i = 0; i < LANES; i++) {
            for (unsigned j = 0; j < 8; j++) {
                if (store) {
                    assert(ram.other[16 + i * 8 + j] == 100 * i + (j ^ 4));
                } else {
                    assert(w->r[8 + j][i] == 100 * i + j);
                }
            }
        }
    }

    /* A fault in the last lane must leave the first half of every
     * earlier lane untouched too. */
    Warp* w = probe(0xf800020c0408797f, 0x0f121804);
    for (unsigned i = 0; i < LANES; i++) {
        w->r[4][i] = VA(other) + 32 * i;
        w->r[5][i] = (VA(other) >> 32) + (i == LANES - 1);
    }
    memset(ram.other, 0x55, sizeof(ram.other));
    unsigned budget = 1;
    assert(!b200_issue((B200*)engine, &budget));
    assert(engine->cmd.error == AEMU_ACCEL_DMA_ERROR && w->pc == VA(image));
    for (unsigned i = 0; i < LANES * 8; i++) {
        assert(ram.other[16 + i] == 0x55555555);
    }
}

static bool is_signal(void* opaque, uint64_t addr) {
    return addr == 0x1000;
}

static bool count_signal(void* opaque, uint64_t payload) {
    assert(payload == 0x302040000ULL);
    ram.other[0]++;
    return true;
}

static void check_signals(void) {
    /* A signal in lane zero must not escape before the last lane faults. */
    B200* s = (B200*)engine;
    s->is_doorbell = is_signal;
    s->ring_doorbell = count_signal;
    for (unsigned bad = 0; bad < 2; bad++) {
        Warp* w = probe(0x000000020600798e, 0x0c12e524);
        memset(ram.other, 0, 16);
        for (unsigned i = 0; i < LANES; i++) {
            uint64_t addr = i ? VA(other) + 8 : 0x1000;
            w->r[6][i] = addr;
            w->r[7][i] = addr >> 32;
            w->r[2][i] = i ? 1 : 0x2040000;
            w->r[3][i] = i ? 0 : 3;
        }
        if (bad) {
            unsigned budget = 1;
            w->r[7][31]++;
            assert(!b200_issue(s, &budget) && s->vm.retry_access == DMA_RW);
            assert(!ram.other[0] && !ram.other[2]);
        } else {
            step(w);
            assert(ram.other[0] == 1 && ram.other[2] == LANES - 1);
        }
    }
    s->is_doorbell = NULL;
    s->ring_doorbell = NULL;
}

static void check_atomic(void) {
    /* ATOMG.E.ADD.STRONG.GPU PT, R8, desc[URZ][R4.64], R6 */
    for (unsigned bad = 0; bad <= 1; bad++) {
        Warp* w = probe(0x80000006040879a8, 0x081ef1ff);
        ram.other[0] = 3;
        for (unsigned i = 0; i < LANES; i++) {
            w->r[4][i] = VA(other) & UINT32_MAX;
            w->r[5][i] = VA(other) >> 32;
            w->r[6][i] = i + 1;
        }
        if (bad) {
            w->r[4][31] += sizeof(ram);
            unsigned budget = 1;
            assert(!b200_issue((B200*)engine, &budget));
            assert(engine->cmd.status == AEMU_ACCEL_FAULT && ram.other[0] == 3);
            assert(!w->r[8][0]);
        } else {
            step(w);
            uint32_t sum = 3;
            for (unsigned i = 0; i < LANES; i++) {
                assert(w->r[8][i] == sum);
                sum += i + 1;
            }
            assert(ram.other[0] == sum);
        }
    }

    /* ATOMG.E.CAS.STRONG.GPU PT, R5, [R2], R4, R5. R5 is both the
     * replacement and the returned value. Only the first lane succeeds. */
    for (unsigned bad = 0; bad <= 1; bad++) {
        Warp* w = probe(0x00000004020573a9, 0x001ee105);
        ram.other[0] = 3;
        for (unsigned i = 0; i < LANES; i++) {
            w->r[2][i] = VA(other) & UINT32_MAX;
            w->r[3][i] = VA(other) >> 32;
            w->r[4][i] = 3;
            w->r[5][i] = 100 + i;
        }
        if (bad) {
            w->r[2][LANES - 1] += sizeof(ram);
            unsigned budget = 1;
            assert(!b200_issue((B200*)engine, &budget));
            assert(engine->cmd.status == AEMU_ACCEL_FAULT && ram.other[0] == 3);
            assert(w->r[5][0] == 100);
        } else {
            step(w);
            assert(ram.other[0] == 100 && w->r[5][0] == 3);
            for (unsigned i = 1; i < LANES; i++) {
                assert(w->r[5][i] == 100);
            }
        }
    }

    /* CAS.128 with the comparison and returned value in R8..R11. */
    Warp* w = probe(0x00000008040873a9, 0x1ee90c);
    for (unsigned i = 0; i < LANES; i++) {
        w->r[4][i] = VA(other) & UINT32_MAX;
        w->r[5][i] = VA(other) >> 32;
        for (unsigned j = 0; j < 4; j++) {
            ram.other[j] = w->r[8 + j][i] = j;
            w->r[12 + j][i] = 100 + i + j;
        }
    }
    step(w);
    for (unsigned j = 0; j < 4; j++) {
        assert(ram.other[j] == 100 + j);
        assert(w->r[8 + j][0] == j && w->r[8 + j][31] == 100 + j);
    }
}

static void check_uniform_reduction(void) {
    /* @UP0 UREDGR.E.ADD.NA [UR8+8], UR4. The election loop in
     * ptxas issues one operation per source thread. Never multiply
     * a single contribution by the number of lanes in the warp. */
    B200* s = (B200*)engine;
    const uint32_t forms[] = {0x0808e000, 0x0808e200, 0x08094400};
    for (unsigned i = 0; i < ARRAY_SIZE(forms); ++i) {
        Warp* w = probe(0x0000080408000378, forms[i]);
        w->upred |= 1;
        w->u[8] = (uint32_t)VA(other);
        w->u[9] = (VA(other) >> 32) + 1;
        w->u[4] = 5;
        w->u[5] = 4;
        ram.other[2] = UINT32_MAX;
        ram.other[3] = 2;
        unsigned budget = 1;
        assert(!b200_issue(s, &budget) && s->vm.retry_access == DMA_RW);
        assert(w->pc == VA(image) && ram.other[2] == UINT32_MAX && ram.other[3] == 2);
        w->u[9]--;
        step(w);
        assert(ram.other[2] == 4 && ram.other[3] == (i == 2 ? 7 : 2));
    }
}

static void check_vector_atomics(void) {
    /* ATOMG.ADD.F32x4 with both source and destination in R8..R11.
     * The first two elements have tiny inputs and the last two cancel
     * to subnormal results. Both zero signs must survive FTZ. */
    static const uint32_t old[] = {1, 0x80000001, 0x00800001, 0x80800001};
    static const uint32_t value[] = {1, 0x80000001, 0x80800000, 0x00800000};
    static const uint32_t sum[] = {2, 0x80000002, 1, 0x80000001};
    for (unsigned test = 0; test < 3; ++test) {
        bool bad = test == 0, ftz = test == 1;
        Warp* w = probe(0x80000008040809a3, ftz ? 0x0c1ef704 : 0x0c1efd04);
        w->pred[0] = bad ? 0x80000001 : 1;
        w->r[4][0] = VA(other) & UINT32_MAX;
        w->r[5][0] = VA(other) >> 32;
        w->r[5][31] = w->r[5][0] + 1;
        for (unsigned j = 0; j < 4; ++j) {
            ram.other[j] = old[j];
            w->r[8 + j][0] = value[j];
        }
        if (bad) {
            unsigned budget = 1;
            assert(!b200_issue((B200*)engine, &budget));
            assert(engine->cmd.status == AEMU_ACCEL_FAULT);
        } else {
            step(w);
        }
        for (unsigned j = 0; j < 4; ++j) {
            uint32_t result = ftz ? (sum[j] & 0x80000000) : sum[j];
            assert(ram.other[j] == (bad ? old[j] : result));
            assert(w->r[8 + j][0] == (bad ? value[j] : old[j]));
        }
    }

    /* REDG.MIN.F16x2 ignores a quiet NaN and selects negative zero. */
    Warp* w = probe(0x00000008040009a6, 0x0d12a104);
    w->pred[0] = 1;
    w->r[4][0] = VA(other) & UINT32_MAX;
    w->r[5][0] = VA(other) >> 32;
    w->r[8][0] = 0x3c008000;
    ram.other[0] = 0x7e000000;
    step(w);
    assert(ram.other[0] == 0x3c008000);
}

static void check_shared_words(void) {
    B200* s = (B200*)engine;
    for (unsigned fault = 0; fault < 2; fault++) {
        Warp* w = probe(0x0000000804007388, 0xc00); /* STS.128 [R4], R8 */
        s->grid.shared_size = LANES * 16;
        memset(s->cta->shared, 0, s->grid.shared_size);
        for (unsigned i = 0; i < LANES; i++) {
            w->r[4][i] = (LANES - 1 - i) * 16;
            for (unsigned j = 0; j < 4; j++) {
                w->r[8 + j][i] = 1 + i * 4 + j;
            }
        }
        if (fault) {
            /* A fault in the last lane must leave all earlier stores pending. */
            w->r[4][LANES - 1] = s->grid.shared_size;
            unsigned budget = 1;
            assert(!b200_issue(s, &budget) && engine->cmd.error == AEMU_ACCEL_DEVICE_ERROR);
            for (unsigned i = 0; i < s->grid.shared_size; i++) {
                assert(!s->cta->shared[i]);
            }
            continue;
        }
        step(w);
        /* LDS.128 overwrites its own address register on the first word. */
        const uint64_t load[] = {0x04047984, 0xc00};
        w->pc = code_address(load, sizeof(load));
        step(w);
        for (unsigned i = 0; i < LANES; i++) {
            for (unsigned j = 0; j < 4; j++) {
                assert(w->r[4 + j][i] == 1 + i * 4 + j);
            }
        }
    }
}

static void check_shared_atomic(void) {
    B200* s = (B200*)engine;
    /* QSPC.E.S P2, RZ, [R20]. */
    Warp* w = probe(0x14ff73aa, 0x40500);
    for (unsigned i = 0; i < LANES; i++) {
        uint64_t addr = i & 1 ? s->context.shared_window + 4 : VA(other);
        w->r[20][i] = addr;
        w->r[21][i] = addr >> 32;
    }
    step(w);
    assert(w->pred[2] == 0xaaaaaaaa);

    /* Generic half2 addition to shared and global memory in the same warp. */
    w = probe(0x8000000814ff79a2, 0x0c14e126);
    ram.other[0] = 0;
    for (unsigned i = 0; i < LANES; i++) {
        uint64_t addr = i & 1 ? s->context.shared_window + 4 : VA(other);
        w->r[20][i] = addr;
        w->r[21][i] = addr >> 32;
        w->r[8][i] = 0x40003c00;
    }
    step(w);
    assert(w->pred[2] == UINT32_MAX && ram.other[0] == 0x50004c00);
    assert(ldl_le_p(s->cta->shared + 4) == 0x50004c00);

    /* @P0 ATOMS.POPC.INC.32 RZ, [R4+URZ] from CUB BlockHistogram.
     * Count only participating lanes, independently for each bin. */
    w = probe(0x04ff0f8c, 0x0d8000ff);
    uint32_t active = w->pred[0] = 0xd504be63;
    uint8_t* bins = s->resident[0]->shared;
    for (unsigned i = 0; i < 4; i++) {
        stl_le_p(bins + 4 * i, 17 + i);
    }
    for (unsigned i = 0; i < LANES; i++) {
        w->r[4][i] = (active >> i) & 1 ? 4 * (i % 4) : UINT32_MAX;
    }
    step(w);
    for (unsigned i = 0; i < 4; i++) {
        assert(ldl_le_p(bins + 4 * i) == 17 + i + ctpop32(active & (0x11111111u << i)));
    }

    /* A uniform address still receives one increment per lane. */
    w = probe(0x00000400ffff7f8c, 0x0d800004); /* RZ, [UR4+4] */
    w->u[4] = 12;
    bins = s->resident[0]->shared;
    stl_le_p(bins + 16, UINT32_MAX);
    step(w);
    assert(ldl_le_p(bins + 16) == LANES - 1);

    /* ATOMS.CAST.SPIN.64 P1, [R21-0x18], R12, R14. Only lane 0 succeeds. */
    w = probe(0xffffe80c1500758d, 0x0182040e);
    for (unsigned i = 0; i < LANES; i++) {
        w->r[21][i] = 0x18;
        w->r[14][i] = 1 + i;
        w->r[15][i] = 2;
    }
    step(w);
    assert(w->pred[1] == 1 && !w->pred[0] && ldq_le_p(s->cta->shared) == 0x200000001);
}

static void check_texture(void) {
    B200* s = (B200*)engine;
    /* TLD.LZ with the destination aliasing the index register. */
    Warp* w = probe(0x00ff04ff06067f66, 0x081e01ff);
    s->context.image_pool = VA(src);
    s->context.image_limit = 1;
    w->u[4] = 1;
    uint32_t* header = ram.src + 8;
    memset(header, 0, 32);
    stq_le_p(header, VA(other));
    header[2] = 30;
    header[3] = 0x501d7002; /* linear R8 signed */
    for (unsigned i = 0; i < LANES; i++) {
        ((uint8_t*)ram.other)[i] = i - 16;
        w->r[6][i] = i;
    }
    step(w);
    for (unsigned i = 0; i < LANES; i++) {
        assert(w->r[6][i] == (i < 31 ? i - 16 : 0));
    }

    /* TEX.LL, linked sampler, normalized coordinates, mirror and bilinear. */
    w = probe(0x28ff040604077f60, 0x089e01ff);
    w->u[4] = 1;
    s->grid.linked_sampler = true;
    s->context.sampler_pool = VA(result);
    header[2] = 1; /* 32-byte pitch */
    header[3] = 0x200f2002;
    header[4] = (1 << 22) | (1 << 17) | 1;
    header[5] = 1;
    ram.result[8] = 1 | (2 << 3);
    ram.result[9] = 2;
    ram.other[0] = quarters(4);
    ram.other[1] = quarters(8);
    ram.other[8] = quarters(12);
    ram.other[9] = quarters(16);
    w->r[4][0] = w->r[5][0] = quarters(2);
    w->r[4][1] = quarters(5);
    w->r[5][1] = quarters(1);
    step(w);
    assert(w->r[7][0] == quarters(10) && w->r[7][1] == quarters(8));

    /* Independently fixed offsets cross a sector, GOB and block boundary. */
    assert(b200_block_offset(128, 1, 16, 0) == 32);
    assert(b200_block_offset(128, 1, 32, 0) == 256);
    assert(b200_block_offset(128, 1, 0, 8) == 512);
    assert(b200_block_offset(128, 1, 64, 0) == 1024);
    assert(b200_block_offset(128, 1, 0, 16) == 2048);
    uint64_t base = ROUND_UP(VA(other), 512);
    uint8_t* data = (uint8_t*)ram.other + (base - VA(other));
    stq_le_p(header, base);
    header[2] = 1 << 3;
    header[3] = 0x300f2002;
    header[4] = (1 << 22) | 31;
    header[5] = 23;
    /* An out-of-bounds last lane must trap before any store commits. */
    for (unsigned bad = 0; bad <= 1; bad++) {
        w = probe(0x70ff040006007f9d, 0x0810a900);
        w->u[4] = 1;
        for (unsigned i = 0; i < LANES; i++) {
            w->r[6][i] = 4 * i;
            w->r[7][i] = 8;
            w->r[0][i] = i + 1;
        }
        if (bad) {
            w->r[7][31] = 24;
            w->r[0][0] = 0;
            unsigned budget = 1;
            assert(!b200_issue(s, &budget) && engine->cmd.error == AEMU_ACCEL_DEVICE_ERROR);
            accel_reset(engine);
        } else {
            step(w);
        }
        assert(ldl_le_p(data + 512) == 1 && ldl_le_p(data + 1536) == 17);
    }
}

static void check_local_window(void) {
    /* ST.E.U16 [R4.64+0x10], R59. A local window can start in the
     * middle of the same 4 GiB region as a global allocation. */
    Warp* w = probe(0x0000103b04007985, 0x0c101508);
    B200* s = (B200*)engine;
    s->grid.local_high = 64;
    s->context.local_window = (VA(other) & ~UINT64_C(0xffffffff)) + 0x99000000;
    for (unsigned i = 0; i < LANES; i++) {
        uint64_t address = i ? s->context.local_window + 0xffffe0 : VA(other);
        w->r[4][i] = address;
        w->r[5][i] = address >> 32;
        w->r[59][i] = 1234 + i;
    }
    step(w);
    assert(lduw_le_p(&ram.other[4]) == 1234);
    for (unsigned i = 1; i < LANES; i++) {
        assert(lduw_le_p(s->cta->local + 64 * i + 48) == 1234 + i);
    }
    s->context.local_window = UINT64_C(0x10001) << 32;

    /* STL.64 [UR10+0x100], R22 and LDL.64 R74, [UR10]. */
    const uint64_t code[] = {
        0x00010016ff007987,
        0x08100a0a,
        0x0000000aff4a7983,
        0x08100a00,
        0x794d,
        0x03800000,
    };
    descriptor(code, 1, LANES);
    accel_submit(engine, VA(qmd), 1);
    w = &s->resident[0]->warp[0];
    s->grid.local_low = 512;
    w->u[10] = 16;
    for (unsigned i = 0; i < LANES; i++) {
        w->r[22][i] = i;
        w->r[23][i] = ~i;
    }
    step(w);
    w->u[10] += 256;
    unsigned budget = 1;
    assert(b200_issue(s, &budget));
    for (unsigned i = 0; i < LANES; i++) {
        assert(w->r[74][i] == i && w->r[75][i] == ~i);
    }
}
