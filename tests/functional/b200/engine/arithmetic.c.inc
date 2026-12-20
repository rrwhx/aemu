/* Integer, floating-point, packed and conversion instructions. */
static void check_integer(void) {
    /* Input bit i encodes minterm i. Check every LOP3 table, including
     * those selected by the quantized matrix kernels. */
    for (unsigned lut = 0; lut < 256; lut++) {
        assert(lop3(0xf0f0f0f0, 0xcccccccc, 0xaaaaaaaa, lut) == lut * 0x01010101u);
    }
    /* I2FP.F32.S32 R2, R2 covers both the exact integer range and
     * the first inexact positive and negative values outside it. */
    for (int wide = 0; wide <= 1; wide++) {
        for (int rz = 0; rz <= 1; rz++) {
            Warp* w = probe(0x0000000200027245, 0x201400 | (rz ? 0xc000 : 0));
            float_status fp = {0};
            set_float_rounding_mode(rz ? float_round_to_zero : float_round_nearest_even, &fp);
            uint32_t expected[LANES];
            for (unsigned i = 0; i < LANES; i++) {
                int32_t n = (1 << 24) - 1 - i;
                if (wide && i >= LANES - 2) {
                    n = (1 << 24) + 3;
                }
                w->r[2][i] = i & 1 ? -n : n;
                expected[i] = int32_to_float32(w->r[2][i], &fp);
            }
            step(w);
            assert(!memcmp(w->r[2], expected, sizeof(expected)));
        }
    }
    /* Maximal byte products fit in 32 bits before adding the accumulator. */
    int16_t x[64], y[64];
    for (unsigned i = 0; i < ARRAY_SIZE(x); ++i) {
        x[i] = y[i] = 255;
    }
    assert(b200_integer_dot(x, y, 64, INT32_MAX, false, 0, true) == INT32_MAX);
    assert(b200_integer_dot(x, y, 64, INT32_MAX, false, 0, false) ==
           (uint32_t)INT32_MAX + 64 * 255 * 255);
    for (unsigned i = 0; i < ARRAY_SIZE(x); ++i) {
        x[i] = -128;
    }
    assert(b200_integer_dot(x, y, 32, (uint32_t)INT32_MIN, true, 0, true) == (uint32_t)INT32_MIN);

    /* ISETP.GT.OR.EX P0, PT, R4, R5, P2, P0. The low-word
     * comparison and the final predicate deliberately alias. */
    Warp* w = probe(0x000000050400720c, 0x01704700);
    uint32_t expected = 0;
    for (unsigned i = 0; i < LANES; i++) {
        int32_t a = i % 3 - 1, b = i % 5 - 2;
        uint32_t x = ~i * 123456789u, y = i * 7654321u;
        w->r[4][i] = a;
        w->r[5][i] = b;
        w->pred[0] |= (uint32_t)(x > y) << i;
        w->pred[2] |= (uint32_t)(i % 7 == 0) << i;
        int64_t left = a * INT64_C(4294967296) + x;
        int64_t right = b * INT64_C(4294967296) + y;
        expected |= (uint32_t)(left > right || i % 7 == 0) << i;
    }
    step(w);
    assert(w->pred[0] == expected && w->pred[7] == UINT32_MAX);

    /* UIMAD.WIDE.U32 UR30, UP0, UR6, UR37, UR30 */
    w = probe(0x00000025061e72a5, 0x0f80001e);
    w->u[6] = w->u[31] = UINT32_MAX;
    w->u[37] = 2;
    w->u[30] = 0xfffffff0;
    step(w);
    assert(w->u[30] == 0xffffffee && w->u[31] == 1 && (w->upred & 1));

    /* UIMAD.WIDE.U32.X UR8, UR11, UR7, UR8, UP1 from INT8 attention. */
    for (unsigned carry = 0; carry < 2; ++carry) {
        w = probe(0x000000070b0872a5, 0x088e0408);
        w->u[11] = 7;
        w->u[7] = 9;
        w->u[8] = UINT32_MAX - 63;
        w->u[9] = 5;
        w->upred |= carry << 1;
        step(w);
        assert(w->u[8] == (carry ? 0 : UINT32_MAX) && w->u[9] == 5 + carry);
    }

    /* PRMT R20, R20, R77, 0xf6eaddcf. The immediate is data, not
     * the selector. The second lane selects bytes from both words. */
    w = probe(0xf6eaddcf14147416, 0x4d);
    w->r[77][0] = 0x7654;
    w->r[77][1] = 0x7124;
    w->r[20][1] = 0x12345678;
    w->r[77][2] = 0xfedc;
    w->r[77][3] = 0x1234ba98;
    w->r[20][3] = 0x807fff01;
    step(w);
    assert(w->r[20][0] == 0xf6eaddcf && w->r[20][1] == 0xf65634cf);
    assert(w->r[20][2] == UINT32_MAX);
    assert(w->r[20][3] == 0xff00ff00);

    /* IMAD.X R15, R15, R6, ~UR6, P0. The two R6 sources come
     * from different register files. Exercise both carry values. */
    w = probe(0x800000060f0f7e24, 0x080e0606);
    w->u[6] = 4;
    w->pred[0] = 1;
    w->r[15][0] = w->r[15][1] = 7;
    w->r[6][0] = w->r[6][1] = 3;
    step(w);
    assert(w->r[15][0] == 17 && w->r[15][1] == 16);

    /* LEA.X R37, R6, R37, 3, P2. */
    w = probe(0x0000002506257211, 0x010e1cff);
    w->pred[2] = 1;
    w->r[37][0] = w->r[37][1] = UINT32_MAX;
    w->r[6][0] = w->r[6][1] = 2;
    step(w);
    assert(w->r[37][0] == 16 && w->r[37][1] == 15);

    /* @UP0 UIMAD.WIDE.U32.X UR20, UR43, 0xaaaaaaaa, UR22, UP4. */
    for (unsigned enable = 0; enable <= 1; enable++) {
        w = probe(0xaaaaaaaa2b1408a5, 0x0a0e0416);
        w->upred = 16 | enable;
        w->u[43] = 3;
        w->u[22] = 1;
        step(w);
        assert(!w->u[20] && w->u[21] == 2 * enable);
    }

    /* VIMNMX.RELU R3, PT, PT, R12, R7, PT. Clamp the signed minimum. */
    w = probe(0x000000070c037248, 0x03fe1100);
    w->r[12][0] = w->r[12][1] = 7;
    w->r[7][0] = -1;
    w->r[7][1] = 5;
    step(w);
    assert(!w->r[3][0] && w->r[3][1] == 5);

    /* HMUL2 R3, R3.H0_H0, UR6.H0_H0 broadcasts the low halves. */
    w = probe(0x2000000603037c32, 0x08000800);
    w->u[6] = 0x7e004000;
    w->r[3][0] = 0x7e003800;
    step(w);
    assert(w->r[3][0] == 0x3c003c00);

    /* SGXT R7, R7, R6. Include zero and widths beyond the word. */
    w = probe(0x000000060707721a, 0x200);
    for (unsigned i = 0; i < LANES; i++) {
        w->r[7][i] = 0xf8918c65;
        w->r[6][i] = i < 30 ? i : i + 2;
    }
    step(w);
    for (unsigned i = 0; i < LANES; i++) {
        unsigned n = MIN(w->r[6][i], 32u);
        int64_t modulus = INT64_C(1) << n;
        int64_t value = 0xf8918c65 % modulus;
        assert(w->r[7][i] == (uint32_t)(value * 2 >= modulus ? value - modulus : value));
    }
}

static void check_half_dot(void) {
    B200* s = (B200*)engine;
    float32 a[16], b[16 * 8], row[8];
    float transposed[16 * 8];
    uint32_t seed = 91;
    const uint32_t sums[] = {0, 0x80000000, 1, 0x80000001, 0x3f800000, 0x7f7fffff, 0x7f800000, 0x7fc00001};
    /* Compare both half-depths with the per-element SoftFloat path.
     * Include signed zeros, tiny products and exceptional accumulators. */
    for (unsigned trial = 0; trial < 4096; ++trial) {
        for (unsigned i = 0; i < ARRAY_SIZE(b); ++i) {
            seed = seed * 1664525u + 1013904223u;
            uint16_t x = seed, y = seed >> 16;
            if (i < ARRAY_SIZE(a)) {
                a[i] = b200_widen_half((x & 0x7c00) == 0x7c00 ? 0x8000 : x, &s->fp);
            }
            b[i] = b200_widen_half((y & 0x7c00) == 0x7c00 ? 0x0001 : y, &s->fp);
        }
        unsigned n = trial & 1 ? 8 : 16;
        float32 c = sums[(trial >> 1) % ARRAY_SIZE(sums)];
        if (!b200_prepare_half(s, transposed, b, n, 8)) {
            continue;
        }
        for (unsigned j = 0; j < 8; j++) {
            row[j] = j == 7 ? c : float32_one;
        }
        bool fast = b200_half_row(row, a, transposed, n, 8, 8, true);
        assert(fast == float32_is_zero_or_normal(c));
        for (unsigned j = 0; j < 8; j++) {
            float32 v = j == 7 ? c : float32_one;
            assert(row[j] == (fast ? b200_dot_product(s, a, b + j * n, n, v, false, 0) : v));
        }
    }
    a[0] = 0x7f800000;
    assert(!b200_finite_tile(a, 16));
    a[0] = 0x7f800001;
    assert(!b200_finite_tile(a, 16));
}

static void check_matrix_store(void) {
    /* The offset is UR6. The data starts at R16, independent of UR16. */
    for (unsigned width = 0; width < 3; width++) {
        Warp* w = probe(0x0000001008007844, 0x08004006 | (width << 8));
        B200* s = (B200*)engine;
        unsigned count = 1u << width;
        w->u[6] = 128;
        w->u[16] = 64;
        for (unsigned i = 0; i < LANES; i++) {
            w->r[8][i] = i * 16;
            for (unsigned j = 0; j < count; j++) {
                unsigned x = 1 + 64 * j + 2 * i;
                w->r[16 + j][i] = x | ((x + 1) << 16);
            }
        }
        step(w);
        for (unsigned i = 0; i < 64 * count; i++) {
            unsigned x = 1 + (i & ~63u) + 8 * (i % 8) + (i % 64) / 8;
            assert(lduw_le_p(s->cta->shared + 128 + 2 * i) == x);
        }
    }
}

static void check_float(void) {
    float_status fp = ((B200*)engine)->fp;
    for (unsigned i = 0; i <= UINT16_MAX; i++) {
        float_status ref = fp;
        uint32_t result = b200_widen_half(i, &fp);
        assert(result == float16_to_float32(i, true, &ref));
        assert(get_float_exception_flags(&fp) == get_float_exception_flags(&ref));
    }

    /* DFMA R4, R4, R6, R8. A rounded multiply followed by an add
     * would give zero instead of -2^-54. */
    Warp* w = probe(0x000000060404722b, 8);
    w->r[4][0] = 0x02000000;
    w->r[5][0] = 0x3ff00000;
    w->r[6][0] = 0xfc000000;
    w->r[7][0] = 0x3fefffff;
    w->r[9][0] = 0xbff00000;
    step(w);
    assert(!w->r[4][0] && w->r[5][0] == 0xbc900000);

    /* MUFU.EX2. Check last subnormal, tie to zero, overflow and
     * non-integral powers on the same path used by softmax. */
    static const struct {
        float arg;
        uint32_t bits;
    } powers[] = {
        {-150, 0},
        {-149, 1},
        {-126, 0x00800000},
        {-0.5f, 0x3f3504f3},
        {0.5f, 0x3fb504f3},
        {127, 0x7f000000},
        {128, 0x7f800000},
    };
    w = probe(0x0000000300057308, 0x0800);
    for (unsigned i = 0; i < ARRAY_SIZE(powers); i++) {
        memcpy(&w->r[3][i], &powers[i].arg, sizeof(float));
    }
    step(w);
    for (unsigned i = 0; i < ARRAY_SIZE(powers); i++) {
        assert(w->r[5][i] == powers[i].bits);
    }

    /* Each narrow MUFU form selects either half of the register.
     * These inputs have exact results, including trigonometric turns. */
    static const struct {
        unsigned opcode;
        float in, out;
    } special[] = {
        {0, 0.5f, -1},
        {1, 0.25f, 1},
        {2, 2, 4},
        {3, 8, 3},
        {4, 4, 0.25f},
        {5, 4, 0.5f},
        {8, 4, 2},
        {9, 0, 0},
    };
    for (unsigned i = 0; i < ARRAY_SIZE(special); i++) {
        uint32_t in, out;
        memcpy(&in, &special[i].in, 4);
        memcpy(&out, &special[i].out, 4);
        for (unsigned kind = 1; kind <= 2; kind++) {
            uint16_t a = kind == 1 ? float32_to_float16(in, true, &fp) : in >> 16;
            uint16_t b = kind == 1 ? float32_to_float16(out, true, &fp) : out >> 16;
            for (unsigned high = 0; high < 2; high++) {
                w = probe(0x0000000300057308 | ((uint64_t)high << 60),
                          (special[i].opcode << 10) | (kind << 8));
                w->r[3][0] = high ? ((uint32_t)a << 16) | 0xffff : 0xffff0000 | a;
                step(w);
                assert(w->r[5][0] == b);
            }
        }
    }

    /* MUFU.RSQ64H R5, R3. The table seed for 3.0 has bit 15 set. */
    w = probe(0x0000000300057308, 0x1c00);
    w->r[3][0] = 0x40080000;
    step(w);
    assert(w->r[5][0] == 0x3fe279a7);

    /* F2I.F16.TRUNC.NTZ R7, R2.H1 */
    w = probe(0x1000000200077305, 0x10f100);
    w->r[2][0] = 0xc3803c00; /* -3.75, +1 */
    w->r[2][1] = 0x7e003c00; /* NaN, +1 */
    step(w);
    assert(w->r[7][0] == (uint32_t)-3 && !w->r[7][1]);

    /* HSETP2.EQ.AND P0, P1, R4, UR6, PT. Each half has its own result. */
    w = probe(0x0000000604007e34, 0x0b902000);
    w->u[6] = 0x40003c00;
    w->r[4][0] = 0x00003c00;
    w->r[4][1] = 0x40000000;
    w->r[4][2] = w->u[6];
    step(w);
    assert(w->pred[0] == 5 && w->pred[1] == 6);

    /* FSETP.GTU.XOR P0, P1, R4, R6, P2. Unordered counts as true. */
    w = probe(0x000000060400720b, 0x0110c800);
    w->r[4][0] = 0x7fc00000;
    w->r[4][1] = 0x3f800000;
    w->pred[2] = 6;
    step(w);
    assert(w->pred[0] == 5 && w->pred[1] == ~5u);
}

static void check_decode_math(void) {
    /* PLOP3.LUT P1, P2, R0.SIGN, R5.SIGN, R6.SIGN, 0x3a, 0xbf.
     * Cover all sign combinations. The second LUT occupies the usual
     * destination field and must leave the corresponding GPR alone. */
    Warp* w = probe(0x0000000500bf721f, 0x00223a06);
    for (unsigned i = 0; i < LANES; i++) {
        w->r[0][i] = (i & 4) << 29;
        w->r[5][i] = (i & 2) << 30;
        w->r[6][i] = (i & 1) << 31;
    }
    w->r[0xbf][0] = 123;
    step(w);
    assert(w->pred[1] == 0x3a3a3a3a && w->pred[2] == 0xbfbfbfbf && w->r[0xbf][0] == 123);

    /* VABSDIFF R7, R0, R7, 0x3fc00000 adds the literal after the difference. */
    w = probe(0x3fc0000000077414, 0x000e0207);
    w->r[0][0] = INT32_MIN;
    w->r[7][0] = INT32_MAX;
    step(w);
    assert(w->r[7][0] == 0x3fbfffff);

    /* Integer division uses IMAD.HI.U32 with a literal multiplier
     * and an output carry. R6 aliases the low accumulator word. */
    w = probe(0x3fc000000b067827, 0x07800006);
    w->r[11][0] = 1;
    w->r[6][0] = 0xf0000000;
    w->r[7][0] = UINT32_MAX;
    w->r[7][1] = 4;
    step(w);
    assert(!w->r[6][0] && w->r[6][1] == 4 && w->pred[0] == 1);

    w = probe(0x0000000800057d08, 0x08002000); /* MUFU.SQRT R5, UR8 */
    w->u[8] = quarters(16);
    step(w);
    assert(w->r[5][0] == quarters(8));

    /* I2I saturates the low field. ptxas extends it with PRMT. */
    w = probe(0x0000000200007238, 0x1000); /* I2I.S8.S32.SAT R0, R2 */
    w->r[2][0] = INT32_MIN;
    w->r[2][1] = INT32_MAX;
    step(w);
    assert((uint8_t)w->r[0][0] == 0x80 && (uint8_t)w->r[0][1] == 0x7f);
    w = probe(0x0000000800057c38, 0x08002000); /* I2I.U16.S32.SAT R5, UR8 */
    w->u[8] = 65536;
    step(w);
    assert((uint16_t)w->r[5][0] == 65535);

    /* FMUL2's multiplier selector is distinct from the FADD2 addend
     * selector. Both broadcast R6, even with an aliased destination. */
    for (unsigned mul = 0; mul < 2; mul++) {
        w = probe(mul ? 0x000000060202724a : 0x000000060202724b,
                  mul ? 0x01000000 : 0x00200000);
        w->r[2][0] = 0x40000000; /* 2 */
        w->r[3][0] = 0x40400000; /* 3 */
        w->r[6][0] = 0x40800000; /* 4 */
        w->r[7][0] = 0x7fc00000;
        step(w);
        assert(w->r[2][0] == quarters(4 * (mul ? 8 : 6)));
        assert(w->r[3][0] == quarters(4 * (mul ? 12 : 7)));
    }

    /* F2FP.RP rounds magnitudes to the next power of two. */
    w = probe(0x000000050405723e, 0x04c160ff);
    w->r[4][0] = 0x3fa00000;
    w->r[5][0] = 0x00400000;
    w->r[4][1] = 0x7fc00000;
    w->r[5][1] = 0xff800000;
    step(w);
    assert(w->r[5][0] == 0x8000 && w->r[5][1] == 0xfffe);

    /* F2FP.F16.E2M1.UNPACK_B selects one byte with two separated
     * selector bits. Each nibble represents one half-precision result. */
    const uint32_t unpacked[] = {0x3c003800, 0x40003e00, 0x44004200, 0x00004600};
    for (unsigned j = 0; j < 4; j++) {
        w = probe(0x00000002ff07723e, 0x020402ff | (j & 1) << 8 | (j >> 1) << 24);
        w->r[2][0] = 0x07654321;
        step(w);
        assert(w->r[7][0] == unpacked[j]);
    }

    /* FFMA2 with a negative immediate and in-place destinations. */
    w = probe(0xc57fd00010107849, 0x0100001e);
    w->r[16][0] = 0x3f800000;
    w->r[17][0] = 0x40000000;
    w->r[30][0] = 0x45800000;
    w->r[31][0] = 0x46000000;
    step(w);
    assert(w->r[16][0] == 0x40400000 && w->r[17][0] == 0x40c00000);

    /* FFMA2 can place the addend in the uniform or literal slot.
     * Both forms alias the first multiplicand and the destination. */
    for (unsigned literal = 0; literal < 2; literal++) {
        w = literal ? probe(0x3fc0000004047449, 0x00200006)
                    : probe(0x0000000604047e49, 0x08000006);
        w->r[4][0] = quarters(8);
        w->r[5][0] = quarters(12);
        w->r[6][0] = quarters(16);
        w->r[7][0] = quarters(20);
        w->u[6] = quarters(1);
        w->u[7] = quarters(-2);
        step(w);
        assert(w->r[4][0] == quarters(literal ? 38 : 33));
        assert(w->r[5][0] == quarters(literal ? 66 : 58));
    }

    /* CUDA 13 negates the low element with -R4.HI_LO.NP. */
    w = probe(0x000000060402724b, 0x00080100);
    w->r[4][0] = w->r[5][0] = quarters(8);
    w->r[6][0] = w->r[7][0] = quarters(20);
    step(w);
    assert(w->r[2][0] == quarters(12) && w->r[3][0] == quarters(28));

    /* FMUL2.RM rounds the positive product down and the negative
     * product away from zero. */
    w = probe(0x3f8000010202784a, 0x01004000);
    w->r[2][0] = 0x3f800001;
    w->r[3][0] = 0xbf800001;
    step(w);
    assert(w->r[2][0] == 0x3f800002 && w->r[3][0] == 0xbf800003);

    /* VIMNMX3 R4, R16, UR5, R43, PT. */
    w = probe(0x0000000510047c0f, 0x0b80012b);
    w->u[5] = -3;
    w->r[16][0] = 5;
    w->r[43][1] = -8;
    step(w);
    assert(w->r[4][0] == (uint32_t)-3 && w->r[4][1] == (uint32_t)-8);

    /* An addition crossing 0x7fff must wrap before the signed max.
     * An unsigned carry must not propagate to the other halfword. */
    w = probe(0x00000009080d7246, 0x0780030a);
    w->r[8][0] = 0xffff7fff;
    w->r[9][0] = 0x00010001;
    w->r[10][0] = 0x8000fff0;
    step(w);
    assert(w->r[13][0] == 0xfff0);
    w = probe(0x00000009080d7246, 0x0780030a);
    w->r[8][0] = 0x0001ffff;
    w->r[9][0] = 0x00010001;
    step(w);
    assert(w->r[13][0] == 0x00020000);

    /* Both immediate source positions of SHF.L.W.U32.HI. */
    w = probe(0x0000000800077819, 0x10e07);
    w->r[0][0] = 0xab000000;
    w->r[7][0] = 0x12345678;
    step(w);
    assert(w->r[7][0] == 0x345678ab);
    w = probe(0xfffffffe00097419, 0x10e09);
    w->r[0][0] = 0xab000000;
    w->r[9][0] = 40;
    step(w);
    assert(w->r[9][0] == 0xfffffeab);
}

static void check_narrow_math(void) {
    /* The uniform halves in the scalar atomicAdd CAS loop broadcast H0. */
    Warp* w = probe(0x2000000605067e30, 0x08000000);
    w->r[5][0] = 0x40003c00;
    w->u[6] = 0x44003c00;
    step(w);
    assert(w->r[6][0] == 0x42004000);
    w = probe(0x2000000605067e30, 0x08200000);
    w->r[5][0] = 0x40003f80;
    w->u[6] = 0x40803f80;
    step(w);
    assert(w->r[6][0] == 0x40404000);

    /* F2FP packs A above B and shifts a previous pair to the high half. */
    w = probe(0x000000090809723e, 0x0480700a);
    w->r[8][0] = 0x3f800000;
    w->r[9][0] = 0xc0000000;
    w->r[10][0] = 0x12345678;
    step(w);
    assert(w->r[9][0] == 0x567838c0);

    /* Exhaust the finite sub-byte inputs, including both zero signs. */
    float_status fp = ((B200*)engine)->fp;
    for (unsigned kind = E2M3; kind <= E2M1; kind++) {
        for (unsigned i = 0; i < (kind == E2M1 ? 16 : 64); i++) {
            float32 value = b200_expand_float(i, kind, &fp);
            assert(b200_quantize_float(value, kind, false, &fp) == i);
        }
    }
}

/* Max over three absolute values is used for the MMQ activation scale.
 * The largest magnitude must also win when it is a negative C operand. */
static void check_float_modifiers(void) {
    Warp* w = probe(0x4000000504007276, 0x07810606); /* FMNMX3.FTZ */
    w->r[4][0] = 0xbf800000;
    w->r[5][0] = 0x40000000;
    w->r[6][0] = 0xc0800000;
    step(w);
    assert(w->r[0][0] == 0x40800000);
}

static void check_mixed_ops(void) {
    /* FHADD.RP R4, R5.H1, R6 with R5.H0 deliberately different. */
    Warp* w = probe(0x0000000605047221, 0xa8000);
    w->r[5][0] = 0x3c00bc00;
    w->r[6][0] = 0x33800000; /* 2^-24 */
    step(w);
    assert(w->r[4][0] == 0x3f800001);

    /* @P1 FHFMA.BF16 R4, R4.H1, R5, R6 with a destination alias. */
    w = probe(0x0000000504041223, 0xe0006);
    w->pred[1] = 1;
    w->r[4][0] = w->r[4][1] = 0x40000000;
    w->r[5][0] = 0xbf80;
    w->r[6][0] = quarters(1);
    step(w);
    assert(w->r[4][0] == quarters(-7) && w->r[4][1] == quarters(8));

    /* VHMNMX selects min or max per lane and handles each half separately. */
    for (unsigned bf = 0; bf <= 1; bf++) {
        for (unsigned nan = 0; nan <= 1; nan++) {
            w = probe(0x0000000605047247, (bf << 21) | (nan << 17) | 7);
            w->pred[0] = 1;
            uint32_t one = bf ? 0x3f80 : 0x3c00;
            for (unsigned i = 0; i < 2; i++) {
                w->r[5][i] = 0x7fff0000 | one;
                w->r[6][i] = one << 16;
                w->r[7][i] = 0x8000 | one;
            }
            step(w);
            assert(w->r[4][0] == ((nan ? 0x7fff0000u : 0) | 0x8000 | one));
            assert(w->r[4][1] == (((nan ? 0x7fff : one) << 16) | one));
        }
    }
    w = probe(0x00000004000572be, 0x08000000); /* UBREV UR5, UR4 */
    w->u[4] = 0x80000006;
    step(w);
    assert(w->u[5] == 0x60000001);
    w = probe(0x000000060404729b, 0x08000000); /* UBMSK UR4, UR4, UR6 */
    w->u[4] = 28;
    w->u[6] = 9;
    step(w);
    assert(w->u[4] == 0xf0000000);
    w = probe(0x000000050405789b, 0x08000000);
    w->u[4] = 3;
    step(w);
    assert(w->u[5] == 0xf8);
}

static void check_half_comparisons(void) {
    /* HMNMX2.BF16_V2 with a uniform low half. A single NaN yields
     * the numeric operand, and negative zero orders before positive zero. */
    Warp* w = probe(0x2000000602007c40, 0x0ba00800);
    w->u[6] = 0x3f800000;
    w->r[2][0] = 0x7f81;
    w->r[2][1] = 0x8000;
    step(w);
    assert(!w->r[0][0] && w->r[0][1] == 0x80008000);

    /* max.NaN.xorsign.abs.bf16x2. Ignore the sign when returning NaN. */
    w = probe(0x4000000700077240, 0x07a60200);
    w->r[0][0] = 0xffffbf80;
    w->r[7][0] = 0x3f804000;
    step(w);
    assert(w->r[7][0] == 0x7fffc000);

    /* HSET2.BF16_V2.BF.LT.XOR uses the BF16 encoding of 1.0 in
     * each true half. Lane zero inverts both comparisons. */
    w = probe(0x0000000700077233, 0x000010c2);
    w->pred[0] = 1;
    w->r[0][0] = w->r[0][1] = 0x4000bf80;
    w->r[7][0] = w->r[7][1] = 0x3f803f80;
    step(w);
    assert(w->r[7][0] == 0x3f800000 && w->r[7][1] == 0x3f80);

    /* HSET2.LE.OR with -1.5 and +1.5 as packed immediates. */
    w = probe(0xbfc03fc002077433, 0x00003022);
    w->pred[0] = 1;
    w->r[2][0] = w->r[2][1] = 0x00003fc0;
    step(w);
    assert(w->r[7][0] == UINT32_MAX && w->r[7][1] == 0xffff);
}

static void check_packed_math(void) {
    /* I2IP.S2.S32.SAT R9, R8, R9, R10.28. The second input aliases
     * the destination. Saturate before masking the signed fields. */
    Warp* w = probe(0x0000000908097239, 0x570a);
    w->r[8][0] = INT32_MIN;
    w->r[9][0] = INT32_MAX;
    w->r[10][0] = 0xdead4321;
    step(w);
    assert(w->r[9][0] == 0xead43219);

    /* @P0 I2IP.U4.S32.SAT R7, R0, UR6, R7.24 */
    w = probe(0x0000000600070c39, 0x08006607);
    w->pred[0] = 1;
    w->u[6] = 31;
    w->r[0][0] = -1;
    w->r[7][0] = w->r[7][1] = 0x12345678;
    step(w);
    assert(w->r[7][0] == 0x3456780f && w->r[7][1] == 0x12345678);

    /* I2IP.U8.S32.SAT R7, R2, -0x610e7, R7.H1 */
    w = probe(0xfff9ef1902077839, 0x0507);
    w->r[2][0] = 256;
    w->r[7][0] = 0x138d789a;
    step(w);
    assert(w->r[7][0] == 0x138dff00);

    /* I2IP.S16.S32.SAT R7, R2, -1, RZ */
    w = probe(0xffffffff02077839, 0x34ff);
    w->r[2][0] = INT32_MIN;
    w->r[2][1] = INT32_MAX;
    step(w);
    assert(w->r[7][0] == 0x8000ffff && w->r[7][1] == 0x7fffffff);

    /* F2I.S8.NTZ saturates after ties-to-even rounding and maps NaN to zero. */
    w = probe(0x0000000600057305, 0x202100);
    w->r[6][0] = 0x7fc00000;
    w->r[6][1] = quarters(-600);
    w->r[6][2] = quarters(600);
    w->r[6][3] = quarters(14);
    step(w);
    assert(!w->r[5][0] && w->r[5][1] == 0xffffff80 && w->r[5][2] == 127 && w->r[5][3] == 4);

    /* F2I.S8.F64 clamps to a signed byte and sign extends it. */
    w = probe(0x0000000600077311, 0x300100);
    w->r[7][0] = 0xc0800000;
    w->r[7][1] = 0x40800000;
    step(w);
    assert(w->r[7][0] == 0xffffff80 && w->r[7][1] == 127);

    /* ptxas selects F2IP for nearest and truncating U8 conversions.
     * The other directions use scalar F2I. Check full 32-bit results. */
    w = probe(0x00000002ff077243, 0x04ff); /* F2IP.U8.F32.NTZ R7, RZ, R2, RZ */
    w->r[2][0] = quarters(510);
    w->r[2][1] = quarters(1018);
    w->r[2][2] = quarters(1024);
    w->r[2][3] = quarters(-4);
    step(w);
    assert(w->r[7][0] == 128 && w->r[7][1] == 254 && w->r[7][2] == 255 && !w->r[7][3]);
    w = probe(0x0000000805057c43, 0x0800c403); /* F2IP.U8.F32.TRUNC.NTZ R5, R5, UR8, R3 */
    w->u[8] = quarters(1019);
    w->r[5][0] = quarters(15);
    w->r[5][1] = 0x7fc00000;
    w->r[3][0] = 0x12345678;
    step(w);
    assert(w->r[5][0] == 0x567803fe && w->r[5][1] == 254);
    w = probe(0x0000000800057d05, 0x08206000); /* F2I.U8.FLOOR.NTZ R5, UR8 */
    w->u[8] = quarters(1018);
    step(w);
    assert(w->r[5][0] == 254);
    w = probe(0x437e800000077905, 0x20a000); /* F2I.U8.CEIL.NTZ R7, 254.5 */
    step(w);
    assert(w->r[7][0] == 255);

    /* The low byte of each immediate is 0xfe, invalid as a register
     * pair. FP64 takes the high word, integers extend the literal. */
    w = probe(0xc05ffffe00027911, 0x30c100); /* F2I.S8.F64.TRUNC R2, -127.9998779296875 */
    step(w);
    assert(w->r[2][0] == 0xffffff81);
    w = probe(0xfffffffe00027912, 0x301c00); /* I2F.F64.S64 R2, -2 */
    step(w);
    assert(pair(w, 2, 0) == UINT64_C(0xc000000000000000));
    w = probe(0xfffffffe00027912, 0x301800); /* I2F.F64.U64 R2, 0xfffffffe */
    step(w);
    assert(pair(w, 2, 0) == UINT64_C(0x41efffffffc00000));

    w = probe(0x1000000800057d05, 0x08402900); /* F2I.S16.BF16.NTZ R5, UR8.H1 */
    w->u[8] = 0xc0604000;
    step(w);
    assert(w->r[5][0] == 0xfffffffc);
    w = probe(0x0000000600077306, 0x20a400); /* I2F.BF16.RP R7, R6 */
    w->r[6][0] = 257;
    step(w);
    assert(w->r[7][0] == 0x4381);

    /* HSET2.BF.EQ.AND with a packed immediate and a lane predicate. */
    w = probe(0xfbfffbffe87c7433, 0x2080);
    w->pred[0] = 3;
    w->r[232][0] = 0xfbff0000;
    w->r[232][1] = w->r[232][2] = 0xfbfffbff;
    step(w);
    assert(w->r[124][0] == 0x3c000000 && w->r[124][1] == 0x3c003c00 && !w->r[124][2]);

    /* HFMA2.OOB.RELU. A regular NaN survives, an OOB NaN clears its half. */
    w = probe(0x000000a484a87231, 0x03819086);
    w->r[132][0] = 0x7e017eff;
    w->r[132][1] = 0xbc003c00;
    w->r[164][0] = w->r[164][1] = 0x40004000;
    w->r[134][0] = w->r[134][1] = 0x3c003c00;
    step(w);
    assert(w->r[168][0] == 0x7fff0000 && w->r[168][1] == 0x4200);
}

static void check_half_arithmetic(void) {
    /* HADD2.FTZ.SAT broadcasts the low halves. A subnormal input
     * vanishes before adding the smallest normal. */
    Warp* w = probe(0x2000000700007230, 0x12800);
    w->r[0][0] = 0x03ff;
    w->r[7][0] = 0x0400;
    w->r[0][1] = 0x7c00;
    w->r[7][1] = 0xfc00;
    step(w);
    assert(w->r[0][0] == 0x04000400 && !w->r[0][1]);

    /* HMUL2.FTZ preserves the sign of a flushed result. */
    w = probe(0x2000000700007232, 0x10800);
    w->r[0][0] = 0x8400;
    w->r[7][0] = 0x3800;
    step(w);
    assert(w->r[0][0] == 0x80008000);

    /* __hadd2_sat uses HFMA2.SAT with a pair of immediate ones.
     * Clamp each half independently and retain ordinary subnormals. */
    w = probe(0x3c003c0000077831, 0x2007);
    w->r[0][0] = 0x7e003c00;
    w->r[7][0] = 0x38003800;
    w->r[0][1] = 0x80010001;
    w->r[7][1] = 0x80010001;
    step(w);
    assert(w->r[7][0] == 0x3c00 && w->r[7][1] == 2);
}
