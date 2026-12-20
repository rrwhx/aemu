/* Both the engine test and the guest submit these SM100a programs.
 * The caller supplies code placement and the submission path. */
#include "samples.h"

static void direct(void);

#define descriptor(code, blocks, threads) \
    prepare_qmd(code_address(code, sizeof(code)), blocks, threads)

static void prepare_qmd(uint64_t entry, unsigned blocks, unsigned threads) {
    uint64_t code = entry >> 4;
    uint64_t cb = (VA(cb) >> 6) | (64ULL << 51);
    volatile uint32_t* q = buf->qmd;
    for (unsigned i = 0; i < AEMU_B200_QMD_SIZE / 4; i++) {
        q[i] = 0;
    }
    configure(blocks, threads);
    q[4] = 2u << 23; /* GRID_CTA */
    q[9] = 3;        /* one-word semaphore */
    q[14] = 0x50 << 16;
    q[15] = VA(complete);
    q[16] = VA(complete) >> 32;
    q[17] = 0x1234abcd;
    q[32] = code;
    q[33] = code >> 32;
    q[34] = threads | (1u << 16);
    q[35] = 1;
    q[36] = 16;
    q[39] = blocks;
    q[40] = q[41] = 1;
    q[42] = cb;
    q[43] = cb >> 32;
    q[58] = 1;
    buf->complete = 0;
}

static void test_kernels(void) {
    descriptor(vecadd_code, 5, 48);
    set_args(VA(src), VA(other), 205);
    vectors(205, 1, false);
    direct();
    vectors(205, 1, true);

    descriptor(reduce_code, 4, 64);
    set_args(VA(src), 0, 0);
    for (unsigned i = 0; i < 256; ++i) {
        buf->src[i] = i + 1;
    }
    direct();
    for (unsigned i = 0; i < 4; i++) {
        CHECK(buf->result[i] == 2080 + i * 4096);
    }

    descriptor(collect_code, 1, 32);
    set_args(VA(src), 0, 0);
    uint32_t sum = 0, all = UINT32_MAX, parity = 0;
    int32_t largest = INT32_MIN;
    for (unsigned i = 0; i < 32; i++) {
        int32_t v = (int32_t)i - 17;
        buf->src[i] = 0x10000000u + i;
        buf->src[32 + i] = 0x88ff00f0u | (1u << i);
        buf->src[64 + i] = v;
        buf->src[96 + i] = 7u * i * (i + 5);
        sum += buf->src[i];
        all &= buf->src[32 + i];
        largest = v > largest ? v : largest;
        parity ^= buf->src[96 + i];
    }
    direct();
    for (unsigned i = 0; i < 32; i++) {
        for (unsigned j = 0; j < 4; j++) {
            CHECK(buf->result[4 * i + j] == buf->src[32 * j + i]);
        }
        CHECK(buf->result[128 + 4 * i] == sum);
        CHECK(buf->result[129 + 4 * i] == all);
        CHECK(buf->result[130 + 4 * i] == (uint32_t)largest);
        CHECK(buf->result[131 + 4 * i] == parity);
    }

    descriptor(exchange_code, 1, 32);
    set_args(0, 0, 0);
    for (unsigned i = 0; i < 32; i++) {
        buf->result[i] = 100 + i;
    }
    direct();
    for (unsigned i = 0; i < 32; i++) {
        CHECK(buf->result[i] == (i | 1)); /* Only the even lanes matched. */
        CHECK(buf->result[i + 32] == 100 + i);
        CHECK(buf->result[i + 64] == i);
    }

    descriptor(histogram_code, 5, 32);
    for (unsigned i = 0; i < 8; i++) {
        buf->result[i] = 0;
    }
    direct();
    for (unsigned i = 0; i < 8; i++) {
        CHECK(buf->result[i] == 20);
    }
    descriptor(half_tile_code, 1, 32);
    set_args(VA(src), VA(other), 0);
    warp_tile();
    direct();
    verify_tile(16, 16, PLAIN);

    descriptor(mixed_tile_code, 1, 32);
    set_args(VA(src), VA(other), 0);
    for (unsigned lane = 0; lane < 32; ++lane) {
        unsigned row = lane / 4, k = lane % 4;
        for (unsigned i = 0; i < 4; i++) {
            buf->src[lane * 4 + i] = quarters(4 * left(row + (i % 2) * 8, k + (i / 2) * 4));
        }
        for (unsigned i = 0; i < 2; i++) {
            buf->other[lane * 2 + i] = quarters(4 * right(k + 4 * i, row));
        }
    }
    direct();
    verify_tile(16, 8, PLAIN);
    for (unsigned i = 0; i < 128; ++i) {
        CHECK(buf->result[128 + i] == (uint32_t)(-2 * 129 * 32));
        CHECK(buf->result[256 + i] == 0x80000000u);
    }

    descriptor(async_copy_code, 1, 32);
    set_args(VA(src), 0, 0);
    for (unsigned i = 0; i < 128; ++i) {
        buf->src[i] = 42 + i;
    }
    direct();
    for (unsigned i = 0; i < 128; ++i) {
        CHECK(buf->result[i] == (i < 17 * 4 ? i + 42 : 0));
    }

    descriptor(named_barriers_code, 1, 64);
    set_args(0, 0, 0);
    direct();
    for (unsigned i = 0; i < 64; ++i) {
        CHECK(buf->result[i] == (i < 32));
        CHECK(buf->result[64 + i] == (i < 32));
        CHECK(buf->result[128 + i] == (i < 32 ? 32 : 17));
    }

    descriptor(transpose_tile_code, 1, 32);
    set_args(VA(src), 0, 0);
    for (unsigned lane = 0; lane < 32; lane++) {
        for (unsigned tile = 0; tile < 4; tile++) {
            unsigned low = 64 * tile + 2 * lane;
            buf->src[4 * lane + tile] = low | ((low + 1) << 16);
        }
    }
    direct();
    for (unsigned lane = 0; lane < 32; lane++) {
        for (unsigned tile = 0; tile < 4; tile++) {
            unsigned low = 64 * tile + 16 * (lane % 4) + lane / 4;
            unsigned word = 4 * lane + tile;
            CHECK(buf->result[word] == (low | ((low + 8) << 16)));
            CHECK(buf->result[128 + word] == buf->src[word]);
        }
        CHECK(buf->result[256 + 4 * lane] == buf->result[4 * lane]);
    }

    descriptor(peers_code, 2, 32);
    set_args(VA(src), 0, 0);
    for (unsigned i = 0; i < 128; i++) {
        buf->src[i] = quarters(4 * (i + 1));
    }
    buf->qmd[4] = 3u << 23;  /* GRID_GPC_CGA */
    buf->qmd[64] = 0x010102; /* Two CTAs per cluster */
    buf->cb[0x36c / 4] = 1;
    buf->cb[0x370 / 4] = 4;
    buf->qmd[9] |= 0x13u << 16; /* Secondary release, 32-bit atomic add */
    buf->qmd[24] = VA(other);
    buf->qmd[25] = VA(other) >> 32;
    buf->qmd[26] = 13;
    buf->other[0] = 29;
    direct();
    CHECK(buf->other[0] == 42);
    for (unsigned i = 0; i < 128; i++) {
        int value = 4 * (i + 2) + (i ^ 32) + 1;
        CHECK(buf->result[i] == quarters(value > 512 ? -512 : -value));
    }

    descriptor(strides_code, 1, 32);
    set_args(VA(src), VA(other), 0);
    for (unsigned i = 0; i < 32; i++) {
        buf->src[i] = i < 8 ? i : i * 0x9e3779b9u;
        buf->other[i] = i < 8 ? 1 : i * 3 + 1;
    }
    direct();
    for (unsigned i = 0; i < 32; i++) {
        CHECK(buf->result[i] == buf->src[i] / buf->other[i]);
        CHECK(buf->result[i + 32] == buf->src[i] % buf->other[i]);
    }

    descriptor(private_words_code, 1, 32);
    set_args(0, 0, 0);
    uint64_t bank = (VA(other) >> 6) | (1ULL << 51);
    buf->qmd[48] = bank;
    buf->qmd[49] = bank >> 32;
    buf->qmd[58] |= 1 << 12;
    buf->qmd[37] = 1 << 16; /* 16 bytes of local stack per thread */
    buf->cb[0x37c / 4] = 0;
    for (unsigned i = 0; i < 4; i++) {
        buf->other[i] = 3 * i + 100;
    }
    direct();
    for (unsigned i = 0; i < 32; i++) {
        CHECK(buf->result[i] == i + ((i & 4) ? 0 : buf->other[i & 3]));
    }
}
