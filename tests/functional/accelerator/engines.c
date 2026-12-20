/* Host-only workloads using the same programs as the freestanding guests. */
#include "qemu/osdep.h"
#include "hw/accel/ethos-u65/u65.h"
#include "hw/accel/mi300x/engine.h"
#include "hw/accel/wormhole/chip.h"
#include "../device-clock.h"
#include "engines.h"
#include "ethos-u65-kernels.h"
#include "mi300x-kernels.h"
#include "wormhole-kernel.h"

static void drain(AccelDevice* dev) {
    for (unsigned i = 0; i < 10000; i++) {
        if (!accel_run(dev)) {
            return;
        }
    }
    assert(false);
}

static uint8_t* map_shader(void* opaque, uint64_t addr, size_t size, unsigned access) {
    return dma_map(opaque, addr, size, mi_dma_access(access));
}

static void check_mi300x(void) {
    static MachineState machine;
    struct ShaderMemory {
        uint32_t code[64];
        uint64_t args;
        uint32_t result[128];
    } mem = {0};
    DMAAddressSpace dma = test_dma(&machine, &mem, sizeof(mem));
    AccelDevice* dev = mi300x_core_new(&machine, map_shader, NULL, &dma);
    assert(dev);
    /* Two waves exchange data through LDS and synchronize at a barrier. */
    memcpy(mem.code, mi_exchange, sizeof(mi_exchange));
    mem.args = TEST_DMA_BASE + offsetof(struct ShaderMemory, result);
    uint64_t args = TEST_DMA_BASE + offsetof(struct ShaderMemory, args);
    MIProgram program = {
        .entry = TEST_DMA_BASE,
        .grid = {128, 1, 1},
        .group = {128, 1, 1},
        .user = {args, args >> 32},
        .rsrc2 = (1 << 15) | (2 << 1),
    };
    dma.enabled = false;
    mi300x_submit(dev, 0, 0, 0, &program, 512);
    drain(dev);
    assert(dev->cmd.status == AEMU_ACCEL_FAULT && dev->cmd.error == AEMU_ACCEL_DMA_ERROR);
    accel_reset(dev);
    dma.enabled = true;
    mi300x_submit(dev, 0, 0, 0, &program, 512);
    drain(dev);
    assert(dev->cmd.status == AEMU_ACCEL_DONE);
    for (unsigned i = 0; i < ARRAY_SIZE(mem.result); i++) {
        unsigned src = i ^ 64;
        assert(mem.result[i] == src + (src < 32 ? 7 : 0));
    }
    accel_cleanup(dev);
    free(dev);
}

static void check_ethos(void) {
    static MachineState machine;
    EthosU65 npu = {0};
    struct NpuMemory {
        uint32_t words[ARRAY_SIZE(add_pool)];
        uint8_t a[16], b[16], sum[16], pool[16];
    } mem = {0};
    DMAAddressSpace dma = test_dma(&machine, &mem, sizeof(mem));
    accel_init(&npu.parent, &ethos_u65_ops, &machine, &dma);
    accel_reset(&npu.parent);
    npu.qbase = TEST_DMA_BASE;
    npu.qsize = sizeof(add_pool);
    memcpy(mem.words, add_pool, sizeof(add_pool));
    npu.base[0] = TEST_DMA_BASE + offsetof(struct NpuMemory, a);
    npu.base[1] = TEST_DMA_BASE + offsetof(struct NpuMemory, b);
    npu.base[3] = TEST_DMA_BASE + offsetof(struct NpuMemory, sum);
    npu.base[4] = TEST_DMA_BASE + offsetof(struct NpuMemory, pool);
    for (unsigned i = 0; i < 16; i++) {
        mem.a[i] = i + 1;
        mem.b[i] = 77 * i + 13;
    }
    npu.status = ST_RUNNING;
    drain(&npu.parent);
    assert(npu.qread == sizeof(add_pool) && (npu.status & ST_END));
    for (unsigned i = 0; i < 16; i++) {
        assert(mem.sum[i] == MIN(255, mem.a[i] + mem.b[i]));
    }
    const uint8_t expected[] = {148, 248, 255, 160};
    assert(!memcmp(mem.pool, expected, sizeof(expected)));
    accel_reset(&npu.parent);
    assert(!npu.qread && !npu.status);
    accel_cleanup(&npu.parent);
}

static void tile(WhChip* chip, unsigned op, uint64_t addr, void* data, unsigned count) {
    WhRequest req = {.operation = op, .coord = 1 | (1 << 6), .address = addr};
    WhError err = wh_transfer(chip, &req, data, count);
    assert(!err.code);
}

static void check_wormhole(void) {
    WhChip* chip = wh_create((WhDMA){0});
    assert(chip);
    uint32_t code[ARRAY_SIZE(brisc)], reset = 0x47000;
    memcpy(code, brisc, sizeof(code));
    tile(chip, AEMU_WH_TILE_WRITE, 0, code, sizeof(code));
    tile(chip, AEMU_WH_TILE_WRITE, 0xffb121b0, &reset, sizeof(reset));
    tile(chip, AEMU_WH_STEP, 0, NULL, 256);
    uint32_t markers[2] = {0};
    tile(chip, AEMU_WH_TILE_READ, 0x100, markers, sizeof(markers));
    assert(markers[0] == 42 && markers[1] == 43 && wh_clock(chip) == 256);
    uint32_t enable = 1;
    tile(chip, AEMU_WH_TILE_WRITE, 0xffb12060, &enable, 4);
    for (uint32_t row = 8; row < 16; row++) {
        uint32_t select = 0x20000 | row, pair = 0;
        tile(chip, AEMU_WH_TILE_WRITE, 0xffb12064, &select, 4);
        tile(chip, AEMU_WH_TILE_READ, 0xffb1206c, &pair, 4);
        assert(pair == (row < 12 ? 0x00850084 : 0x00860085));
    }
    wh_destroy(chip);
}

int main(void) {
    check_b200();
    puts("SM100a direct QMD execution, DMA faults and recovery passed");
    check_mi300x();
    puts("MI300X wave synchronization, LDS and DMA recovery passed");
    check_ethos();
    puts("Ethos-U65 saturating add and max pooling passed");
    check_wormhole();
    puts("Wormhole BRISC and Tensix matrix-vector multiplication passed");
    return 0;
}
