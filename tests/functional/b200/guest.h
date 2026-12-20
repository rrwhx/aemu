static void hex(unsigned value) {
    for (unsigned i = 0; i < 8; i++) {
        char digit[] = {"0123456789abcdef"[value >> 28], 0};
        print(digit);
        value <<= 4;
    }
}

#include "commands.h"
#include "workload.h"

static void diagnose(void) {
    print("B200 error ");
    hex(read32(control, AEMU_ACCEL_ERROR));
    print(" detail ");
    hex(read32(control, AEMU_ACCEL_DETAIL));
    print(" pc ");
    hex(read32(control, AEMU_B200_PC_LO));
    print(" fault ");
    hex(read32(control, AEMU_ACCEL_FAULT_LO));
    print("\n");
}

static _Alignas(256) Buffers ram;
static _Alignas(16) uint64_t bad_code[2];

static uint64_t code_address(const uint64_t* code, size_t bytes) {
    return (uintptr_t)code;
}

#include "qmd.h"

static void direct(void) {
    command(VA(qmd), AEMU_B200_QMD, 1, 0);
    CHECK(buf->complete == 0x1234abcd);
    CHECK(read32(control, AEMU_B200_DISPATCHES) == 1);
}

static void test_bridge(void) {
    CHECK(read32(control, AEMU_ACCEL_ID) == AEMU_B200_ID);
    test_kernels();

    descriptor(bad_code, 1, 32);
    command(VA(qmd), AEMU_B200_QMD, 1, AEMU_ACCEL_BAD_INSN);
    CHECK(!buf->complete);
    CHECK(read32(control, AEMU_B200_PC_LO) == (uint32_t)(uintptr_t)bad_code);
    descriptor(vecadd_code, 1, 32);
    write32(control, AEMU_B200_LIMIT, 2);
    command(VA(qmd), AEMU_B200_QMD, 1, AEMU_ACCEL_LIMIT);
    CHECK(!buf->complete && read32(control, AEMU_ACCEL_STEPS_LO) == 2);
    write32(control, AEMU_ACCEL_CMD, AEMU_ACCEL_RESET);
    CHECK(read32(control, AEMU_B200_LIMIT) == AEMU_B200_DEFAULT_LIMIT);
    buf->qmd[10] = 1u << 16; /* dependent QMD */
    command(VA(qmd), AEMU_B200_QMD, 1, AEMU_ACCEL_UNSUPPORTED);
    buf->qmd[10] = 0;
    buf->qmd[4] = 1u << 23; /* Only native channels handle null grids. */
    command(VA(qmd), AEMU_B200_QMD, 1, AEMU_ACCEL_BAD_COMMAND);
    buf->qmd[4] = 2u << 23;
    buf->qmd[14] = 0;
    command(VA(qmd), AEMU_B200_QMD, 1, AEMU_ACCEL_BAD_COMMAND);
    descriptor(vecadd_code, 1, 32);
    set_args(UINT64_MAX - 1, VA(other), 1);
    command(VA(qmd), AEMU_B200_QMD, 1, AEMU_ACCEL_DMA_ERROR);
    CHECK(!buf->complete);
}

static void fifo_tests(uintptr_t vram) {
    /* Copy the code into BAR2 via the Blackwell DMA class on subchannel 1.
     * Submit a v5 QMD using compute class CDC0 on subchannel 0. */
    descriptor(vecadd_code, 1, 32);
    set_args(VA(src), VA(other), 29);
    vectors(29, 1, false);
    uint64_t src = (uintptr_t)vecadd_code, dst = AEMU_B200_VRAM_BASE;
    volatile uint32_t* p = buf->push;
    p[0] = 0x20012000;
    p[1] = 0xc9b5;
    p[2] = 0x20082100; /* OFFSET_IN_UPPER .. LINE_COUNT */
    p[3] = src >> 32;
    p[4] = src;
    p[5] = dst >> 32;
    p[6] = dst;
    p[7] = p[8] = 0;
    p[9] = sizeof(vecadd_code);
    p[10] = 1;
    p[11] = 0x200120c0;
    p[12] = 0x182;
    p[13] = 0x20010000;
    p[14] = 0xcdc0;
    p[15] = 0x200100ad;
    p[16] = VA(qmd) >> 8;
    p[17] = 0x200100b0;
    p[18] = 2;
    buf->qmd[32] = dst >> 4;
    buf->qmd[33] = dst >> 36;
    buf->fifo[0] = VA(push) | (13ULL << 42);
    buf->fifo[1] = (VA(push) + 52) | (6ULL << 42);
    command(VA(fifo), AEMU_B200_GPFIFO, 2, 0);
    CHECK(buf->complete == 0x1234abcd);
    CHECK(read32(vram, 0) == (uint32_t)vecadd_code[0]);
    vectors(29, 1, true);

    /* Pitched transfer with padding and different source/destination pitches. */
    src = VA(src);
    dst += 0x1000;
    p[3] = src >> 32;
    p[4] = src;
    p[5] = dst >> 32;
    p[6] = dst;
    p[7] = 16;
    p[8] = 12;
    p[9] = 8;
    p[10] = 3;
    p[12] = 0x382;
    command(VA(fifo), AEMU_B200_GPFIFO, 1, 0);
    for (unsigned i = 0; i < 3; i++) {
        CHECK(read32(vram, 0x1000 + i * 12) == buf->src[i * 4]);
        CHECK(read32(vram, 0x1004 + i * 12) == buf->src[i * 4 + 1]);
        CHECK(read32(vram, 0x1008 + i * 12) == 0);
    }
    p[6] = AEMU_B200_VRAM_SIZE - 4;
    command(VA(fifo), AEMU_B200_GPFIFO, 1, AEMU_ACCEL_DMA_ERROR);
    CHECK(read32(vram, AEMU_B200_VRAM_SIZE - 4) == 0);
    buf->fifo[0] = VA(push) | (1ULL << 42);
    command(VA(fifo), AEMU_B200_GPFIFO, 1, AEMU_ACCEL_BAD_COMMAND);
}

#ifdef B200_CUBIN
extern const uint8_t module_begin[], module_end[];

static void check_cubin(void) {
    unsigned size = (uintptr_t)module_end - (uintptr_t)module_begin;
    CHECK(size && size <= sizeof(buf->image));
    for (unsigned i = 0; i < size; i++) {
        buf->image[i] = module_begin[i];
    }
    test_module(size);
}
#endif

extern const uint8_t direct_begin[], direct_end[];

static void check_module_state(void) {
    /* The module has two relocated pointers, one to initialized data
     * and one to BSS. A second launch must see both previous writes. */
    uint64_t output = VA(result);
    buf->src[0] = 7;
    buf->src[2] = output;
    buf->src[3] = output >> 32;
    volatile AemuB200Launch* launch = &buf->launch;
    launch->image = (uintptr_t)direct_begin;
    launch->image_bytes = (uintptr_t)direct_end - (uintptr_t)direct_begin;
    launch->params = VA(src);
    launch->param_bytes = 16;
    launch->dynamic_shared = 0;
    for (unsigned i = 0; i < 3; i++) {
        launch->grid[i] = launch->block[i] = 1;
    }
    launch->module.section = GLOBALS_SECTION;
    launch->module.initialize = 1;
    launch->module.storage_lo = VA(qmd);
    launch->module.storage_hi = VA(qmd) >> 32;
    launch->module.storage_bytes = sizeof(buf->qmd);
    for (unsigned i = 1; i <= 2; i++) {
        command(VA(launch), AEMU_B200_MODULE, 1, 0);
        CHECK(buf->result[0] == 42 + i * 7 && !buf->result[1] && buf->result[2] == i * 7);
        buf->launch.module.initialize = 0;
    }
    /* Two launches in the same context, with a new ID for each grid
     * and a single ID across all its CTAs, including later batches. */
    launch->module.section = LAUNCH_INFO_SECTION;
    launch->param_bytes = 8;
    buf->src[0] = output;
    buf->src[1] = output >> 32;
    launch->grid[0] = 17;
    uint32_t previous = 0;
    for (unsigned i = 0; i < 2; i++) {
        command(VA(launch), AEMU_B200_MODULE, 1, 0);
        uint32_t id = buf->result[6];
        CHECK(id != previous);
        for (unsigned j = 0; j < 17; j++) {
            CHECK(buf->result[8 * j + 6] == id && !buf->result[8 * j + 7]);
        }
        previous = id;
    }
    buf->launch.module.storage_bytes = 1;
    command(VA(launch), AEMU_B200_MODULE, 1, AEMU_ACCEL_BAD_COMMAND);
}

static void test_b200(void) {
    uintptr_t cfg = PCI_ECAM + 0x8000;
    CHECK(read32(cfg, 0) == AEMU_B200_ID);
    uintptr_t regs = pci_bar(cfg, 0, 4096, false);
    uintptr_t vram = pci_bar(cfg, 2, AEMU_B200_VRAM_SIZE, true);
    write32(cfg, 4, 6);
    buf = &ram;
    gpu_base = (uintptr_t)buf;
    control = PLATFORM_BASE;
    test_bridge();
    check_module_state();
#ifdef B200_CUBIN
    check_cubin();
#endif
    control = regs;
    test_bridge();
    check_module_state();
    fifo_tests(vram);
    write32(cfg, 4, 2);
    command(VA(qmd), AEMU_B200_QMD, 1, AEMU_ACCEL_DMA_ERROR);
    write32(cfg, 4, 6);
    pci_power(cfg, 3);
    CHECK(read32(control, AEMU_ACCEL_ID) == UINT32_MAX);
    pci_power(cfg, 0);
    CHECK(read32(control, AEMU_ACCEL_ID) == AEMU_B200_ID);
    pci_flr(cfg);
    CHECK(read32(vram, 0) == 0);

    pci_enable_msi(cfg);
    write32(control, AEMU_ACCEL_IRQ_ENABLE, 1);
    descriptor(half_tile_code, 1, 32);
    set_args(VA(src), VA(other), 0);
    warp_tile();
    direct();
    CHECK(msi_pending());
    verify_tile(16, 16, PLAIN);
#ifdef B200_CUBIN
    buf = (volatile Buffers*)vram;
    gpu_base = AEMU_B200_VRAM_BASE;
    check_cubin();
    print("AEMU_B200_CUBIN_OK\n");
#endif
}
