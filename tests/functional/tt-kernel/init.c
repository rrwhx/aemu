/* Run two TT-Metalium examples on one Wormhole worker via guest tt-kmd. */
#include "../wormhole-linux/driver.h"

struct kernel {
    unsigned size;
    const uint32_t* data;
};

#include "kernels.h"

enum {
    GO = 0x4a0,
    BANK_TABLE = 0xd280,
    CONFIG = 0x10000,
    CB = 0x100,
    TILE_BYTES = 32 * 32 * 2,
    DRAM = 0x100000,
    CHANNELS = 6,
    BANKS = 2 * CHANNELS,
    BANK_STRIDE = 0x20000,
    DIM = 640,
    NT = DIM / 32, /* compile-time arguments of matmul_single_core */
};

struct program {
    const struct kernel* kernels;
    unsigned tiles;
    unsigned a, b, c; /* offsets in each DRAM window */
};

static const struct program add = {eltwise_binary, CHANNELS, 0xc0000, 0xc1000, 0xc2000};
static const struct program mm = {matmul_single_core, NT* NT, 0, 0x40000, 0x80000};

static const struct {
    unsigned x, y;
} channels[CHANNELS] = {
    {0, 0},
    {0, 5},
    {5, 0},
    {5, 2},
    {5, 3},
    {5, 5},
};

static void upload(volatile uint32_t* dst, const uint32_t* data, unsigned bytes) {
    for (unsigned i = 0; i < bytes / 4; i++) {
        dst[i] = data[i];
    }
}

static void bank_table(volatile uint32_t* l1) {
    for (unsigned noc = 0; noc < 2; noc++) {
        for (unsigned i = 0; i < BANKS; i += 2) {
            uint32_t pair = 0;
            for (unsigned j = 0; j < 2; j++) {
                unsigned b = (i + j) % CHANNELS;
                unsigned xy = channels[b].x | (channels[b].y << 6);
                if (noc) {
                    xy = (9 | (11 << 6)) - xy;
                }
                /* 36 address bits precede a 12-bit NoC coordinate. */
                pair |= xy << (4 + 16 * j);
            }
            l1[BANK_TABLE / 4 + noc * CHANNELS + i / 2] = pair;
        }
    }
    /* The 12 DRAM and 72 L1 bank coordinates (two NoCs, 16 bits each)
     * precede the DRAM byte offsets. Map two banks per physical channel. */
    for (unsigned i = 0; i < BANKS; i++) {
        l1[BANK_TABLE / 4 + BANKS + 72 + i] = (i / CHANNELS) * BANK_STRIDE;
    }
}

static int wait_done(volatile uint32_t* l1) {
    for (unsigned i = 0; l1[GO / 4]; i++) {
        CHECK(i < 1000);
        usleep(1000);
    }
    return 0;
}

static void circular_buffer(volatile uint32_t* cfg, unsigned id, unsigned addr) {
    const uint32_t desc[] = {addr, 2 * TILE_BYTES, 2, TILE_BYTES};
    upload(cfg + CB / 4 + 4 * id, desc, sizeof(desc));
}

static int launch(volatile uint32_t* l1, const struct program* p) {
    const struct kernel* kernels = p->kernels;
    volatile uint32_t* cfg = l1 + CONFIG / 4;
    if (p == &add) {
        const uint32_t reader[] = {DRAM + p->a, DRAM + p->b, p->tiles};
        const uint32_t writer[] = {DRAM + p->c, p->tiles};
        upload(cfg, reader, sizeof(reader));
        upload(cfg + 0x40 / 4, writer, sizeof(writer));
        cfg[0x80 / 4] = p->tiles;
    } else {
        /* The matmul example swaps the two data-movement processors. */
        const uint32_t writer[] = {DRAM + p->c, NT, NT};
        const uint32_t reader[] = {DRAM + p->a, DRAM + p->b, NT, NT, NT};
        upload(cfg, writer, sizeof(writer));
        upload(cfg + 0x40 / 4, reader, sizeof(reader));
    }
    circular_buffer(cfg, 0, 0x30000);
    circular_buffer(cfg, 1, 0x32000);
    circular_buffer(cfg, 16, 0x34000);

    /* dev_msgs.h, launch[0].kernel_config at 0x20 in the worker mailbox.
     * Use aligned BAR writes, including for adjacent 16-bit fields. */
    l1[0x20 / 4] = CONFIG;
    l1[0x38 / 4] = (0x400 << 16) | CB; /* remote and local CB config */
    for (unsigned i = 0; i < 5; i++) {
        unsigned offset = 0x1000 + i * 0x4000;
        upload(cfg + offset / 4, kernels[i].data, kernels[i].size);
        l1[0x3c / 4 + i] = i < 2 ? i * 0x40 : 0x80;
        l1[0x54 / 4 + i] = offset;
        l1[0x68 / 4 + i] = kernels[i].size;
    }
    l1[0x50 / 4] = 0xffff0001; /* no cross-node buffers, host dispatch */
    l1[0x80 / 4] = (1 << 16) | (1 << 1) | 1;
    l1[0x88 / 4] = 32 << 16; /* no remote CBs, BRISC on NoC 0 */
    l1[0x90 / 4] = 0x1f;     /* enable all five processors */
    l1[0xa0 / 4] = ((kernels[1].size + 15) / 16) << 16;
    l1[0xa4 / 4] = 0xffff0000; /* no prefetcher */
    l1[GO / 4] = 0x80000000;
    return wait_done(l1);
}

/* Every operand and sum is an exactly representable small BF16 integer. */
static uint32_t bf16(int n) {
    union {
        float f;
        uint32_t u;
    } value = {.f = n};
    return value.u >> 16;
}

static int matrix_b(unsigned row, unsigned col) {
    return (row * 5 + col * 7) % 61 + 1;
}

/* A row of A selects two rows of B with weights 1 and 2. This exercises
 * accumulation across K tiles with an independent exact CPU reference. */
static void matrix_values(unsigned tile, unsigned index, int* a, int* b, int* sum) {
    /* A 32x32 tile contains four row-major 16x16 faces. */
    unsigned face = index / 256;
    unsigned row = tile / NT * 32 + face / 2 * 16 + index / 16 % 16;
    unsigned col = tile % NT * 32 + face % 2 * 16 + index % 16;
    unsigned next = (row + 32) % DIM;
    *a = row == col ? 1 : next == col ? 2
                                      : 0;
    *b = matrix_b(row, col);
    *sum = *b + 2 * matrix_b(next, col);
}

enum transfer { PREPARE,
                VERIFY };

static int tiles(const struct window* dram, const struct program* p, enum transfer direction) {
    for (unsigned tile = 0; tile < p->tiles; tile++) {
        unsigned offset = (tile / CHANNELS % 2) * BANK_STRIDE + (tile / BANKS) * TILE_BYTES;
        volatile uint32_t* base = dram[tile % CHANNELS].mmio + offset / 4;
        for (unsigned i = 0; i < TILE_BYTES / 4; i++) {
            uint32_t a = 0, b = 0, sum = 0;
            for (unsigned j = 0; j < 2; j++) {
                int index = 2 * i + j;
                int x, y, z;
                if (p == &mm) {
                    matrix_values(tile, index, &x, &y, &z);
                } else {
                    x = index % 127 + 1;
                    y = (index + (int)tile * 5) % 31 - 15;
                    z = x + y;
                }
                a |= bf16(x) << (16 * j);
                b |= bf16(y) << (16 * j);
                sum |= bf16(z) << (16 * j);
            }
            if (direction == VERIFY) {
                uint32_t got = base[p->c / 4 + i];
                if (got != sum) {
                    printf("tile %u word %u: expected %08x, got %08x\n", tile, i, sum, got);
                    return -1;
                }
            } else {
                base[p->a / 4 + i] = a;
                base[p->b / 4 + i] = b;
                base[p->c / 4 + i] = 0xdeadbeef;
            }
        }
    }
    return 0;
}

static int test(const struct endpoint* dev) {
    struct window worker, debug, dram[CHANNELS];
    CHECK(!map_window(dev, &worker, CORE_X, CORE_Y, 0));
    CHECK(!map_window(dev, &debug, CORE_X, CORE_Y, 0xffb00000));
    volatile uint32_t* reset = debug.mmio + 0x121b0 / 4;
    volatile uint32_t* l1 = worker.mmio;
    CHECK(*reset == 0x47800);
    for (unsigned i = 0; i < CHANNELS; i++) {
        CHECK(!map_window(dev, &dram[i], channels[i].x, channels[i].y, DRAM));
    }
    CHECK(!tiles(dram, &add, PREPARE));
    CHECK(!tiles(dram, &mm, PREPARE));

    upload(l1, firmware, sizeof(firmware));
    bank_table(l1);
    l1[GO / 4] = 0x40000000; /* INIT */
    *reset = 0x47000;
    CHECK(!wait_done(l1));
    puts("AEMU_WH_FIRMWARE_OK");
    CHECK(!launch(l1, &add));
    CHECK(!launch(l1, &mm));
    *reset = 0x47800;

    CHECK(!tiles(dram, &add, VERIFY));
    puts("AEMU_WH_ELTWISE_OK");
    CHECK(!tiles(dram, &mm, VERIFY));
    puts("AEMU_WH_MATMUL_OK");
    for (unsigned i = 0; i < CHANNELS; i++) {
        CHECK(!unmap_window(dev->fd, &dram[i]));
    }
    CHECK(!unmap_window(dev->fd, &debug));
    CHECK(!unmap_window(dev->fd, &worker));
    return 0;
}

int main(void) {
    return run_test(test);
}
