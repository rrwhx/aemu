/* Submit the same QMDs as the freestanding guests without a bus or a driver. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/accel/b200/dot.h"
#include "hw/accel/b200/sass.h"
#include "../accelerator/engines.h"

#define CHECK(expr) assert(expr)
#include "workload.h"

static Buffers ram;
static AccelDevice* engine;

static uint64_t code_address(const uint64_t* code, size_t bytes) {
    assert(bytes <= sizeof(ram.image));
    memcpy(ram.image, code, bytes);
    return VA(image);
}

#include "qmd.h"

static void run_qmd(void) {
    accel_submit(engine, VA(qmd), 1);
    while (engine->cmd.status == AEMU_ACCEL_BUSY) {
        accel_run(engine);
    }
}

static void direct(void) {
    run_qmd();
    assert(engine->cmd.status == AEMU_ACCEL_DONE);
    assert(engine->cmd.completed == 1 && ram.complete == 0x1234abcd);
}

/* Both halves of a cached SASS instruction must match. Replacing either
 * word at the same PC must fault, and restoring the program must work. */
static void check_code_writes(void) {
    static const uint64_t exit_code[] = {0x794d, 0x03800000};
    descriptor(exit_code, 1, 32);
    direct();
    for (unsigned i = 0; i < 2; i++) {
        ram.image[8 * i] ^= 1;
        ram.complete = 0;
        run_qmd();
        assert(engine->cmd.status == AEMU_ACCEL_FAULT);
        assert(engine->cmd.error == AEMU_ACCEL_BAD_INSN && engine->cmd.fault == VA(image));
        assert(!ram.complete);
        ram.image[8 * i] ^= 1;
        direct();
    }
}

/* Single-step SM100a SASS from ptxas 12.8.93, varying register indices
 * and predicates. Inspect state before any following instruction can
 * overwrite the result or hide an unintended write. */
static Warp* probe(uint64_t lo, uint64_t hi) {
    const uint64_t code[] = {lo, hi, 0x794d, 0x03800000};
    descriptor(code, 1, LANES);
    accel_submit(engine, VA(qmd), 1);
    assert(engine->cmd.status == AEMU_ACCEL_BUSY);
    return &((B200*)engine)->resident[0]->warp[0];
}

static void step(Warp* w) {
    unsigned budget = 1;
    assert(b200_issue((B200*)engine, &budget));
    assert(w->pc == VA(image) + 16 && w->live == UINT32_MAX);
}

/* Share the private QMD fixture and single-step helpers across instruction families. */
#include "engine/arithmetic.c.inc"
#include "engine/warp.c.inc"
#include "engine/memory.c.inc"
#include "engine/transfer.c.inc"
#include "engine/matrix.c.inc"

static void arm_cluster_claim(B200* s, unsigned rank) {
    CTA* cta = b200_cta(s, rank);
    stq_le_p(cta->shared + 16, (UINT64_C(0xfffff) << 43) | (0xfffffu << 1));
    cta->transactions[2] = 0;
    assert(b200_arrive(s, (rank << 24) | 16, 1, 16));
}

static void check_cluster_claims(void) {
    B200* s = (B200*)engine;
    /* ptxas 13.5 reads %cluster_nctaid.x from the selected CB0 table. */
    const uint64_t geometry[] = {
        0x7805,
        0x8a00, /* CS2R.32 R0, SR_CgaSize */
        0xffffff6000007824,
        0x078e02ff, /* IMAD R0, R0, -0xa0, RZ */
        0x0000a80000007b82,
        0x800, /* LDC R0, c[0][R0+0x2a0] */
        0x77919,
        0x8800, /* S2R R7, SR_CgaCtaId */
        0x794d,
        0x03800000,
    };
    ram.cb[0x200 / 4] = 4;
    ram.cb[0x2a0 / 4] = 2;
    /* Four 4x2 clusters. Claim the first tile of the second row, then
     * leave the remaining tile for the next ordinary dispatch. */
    descriptor(geometry, 2, 1);
    ram.qmd[4] = 3u << 23;
    ram.qmd[40] = 2;
    ram.qmd[64] = 0x11010102;
    accel_submit(engine, VA(qmd), 1);
    assert(s->grid.shape.ctas == 8 && s->progress.resident_count == 16);
    for (unsigned i = 0; i < 8; i++) {
        arm_cluster_claim(s, i);
    }
    assert(b200_cancel_cluster(s, 0, 16, true));
    for (unsigned i = 0; i < 8; i++) {
        const uint8_t* p = s->resident[i]->shared;
        assert(ldl_le_p(p) == 0 && ldl_le_p(p + 4) == 2 && ldl_le_p(p + 8) == 1);
        assert(ldq_le_p(p + 16) >> 63);
    }
    while (accel_run(engine)) {
    }
    assert(engine->cmd.status == AEMU_ACCEL_DONE && engine->cmd.steps == 24 * 5);
    assert(s->progress.resident_count == 8);
    for (unsigned i = 0; i < 8; i++) {
        CTA* cta = s->resident[i];
        assert(cta->id[0] == 4 + i % 4 && cta->id[1] == 2 + i / 4);
        assert(cta->warp[0].r[0][0] == 4 && cta->warp[0].r[7][0] == i);
    }

    /* The 4x4 preference exceeds the bound. Issue all 16 blocks as
     * eight regular 2x1 clusters and switch back to the regular table. */
    descriptor(geometry, 1, 1);
    ram.qmd[4] = 3u << 23;
    ram.qmd[64] = 0x31010102;
    direct();
    assert(engine->cmd.steps == 16 * 5 && s->grid.shape.ctas == 2);
    assert(s->grid.shape.dim[0] == 2 && s->grid.shape.dim[1] == 4);
    assert(s->resident[15]->warp[0].r[0][0] == 2 && s->resident[15]->warp[0].r[7][0] == 1);
    ram.qmd[39] = 0x80000000;
    run_qmd();
    assert(engine->cmd.status == AEMU_ACCEL_FAULT && engine->cmd.error == AEMU_ACCEL_BAD_COMMAND);
    ram.cb[0x200 / 4] = ram.cb[0x2a0 / 4] = 0;

    const uint64_t code[] = {0x794d, 0x03800000};
    descriptor(code, MAX_CTAS + 2, 1);
    accel_submit(engine, VA(qmd), 1);
    assert(s->progress.resident_count == MAX_CTAS);
    s->grid.shared_size = 64;
    for (unsigned i = 0; i < 3; i++) {
        CTA* cta = s->cta = s->resident[i];
        arm_cluster_claim(s, 0);
        assert(b200_cancel_cluster(s, 0, 16, false));
        assert(ldl_le_p(cta->shared + 8) == (i < 2));
        assert(ldl_le_p(cta->shared) == (i < 2 ? MAX_CTAS + i : 0));
        assert(ldq_le_p(cta->shared + 16) >> 63);
    }
    while (accel_run(engine)) {
    }
    assert(engine->cmd.status == AEMU_ACCEL_DONE && engine->cmd.steps == MAX_CTAS);
}

static void check_grid_limit(void) {
    GridShape shape = {.dim = {1, 1, 1}, .cluster = {1, 1, 1}, .block = {1, 1, 1}};
    assert(!b200_geometry(&shape, 0));
    unsigned small = b200_grid_limit(&shape);
    /* CUDA 13 simpleAtomicIntrinsics launches 1000 blocks of 1000 threads. */
    shape.dim[0] = 1000;
    shape.block[0] = 1000;
    assert(!b200_geometry(&shape, 0));
    assert(b200_grid_limit(&shape) > small);
    shape.dim[0] = INT32_MAX;
    shape.dim[1] = shape.dim[2] = UINT16_MAX;
    assert(!b200_geometry(&shape, 0));
    assert(b200_grid_limit(&shape) == UINT32_MAX);
}

void check_b200(void) {
    check_grid_limit();
    static MachineState machine;
    buf = &ram;
    gpu_base = TEST_DMA_BASE;
    DMAAddressSpace dma = test_dma(&machine, &ram, sizeof(ram));
    engine = calloc(1, b200_ops.size);
    assert(engine);
    accel_init(engine, &b200_ops, &machine, &dma);
    accel_reset(engine);
    test_kernels();
    check_code_writes();
    check_integer();
    check_special();
    check_warp();
    check_shuffle();
    check_vote();
    check_global();
    check_copy_tail();
    check_cache_hints();
    check_wide_memory();
    check_match();
    check_float();
    check_half_dot();
    check_matrix_store();
    check_atomic();
    check_uniform_reduction();
    check_vector_atomics();
    check_narrow_math();
    check_decode_math();
    check_complete_tx();
    check_packed_tile();
    check_padded_tile();
    check_signals();
    check_float_modifiers();
    check_mixed_ops();
    check_half_comparisons();
    check_packed_math();
    check_half_arithmetic();
    check_shared_words();
    check_shared_atomic();
    check_texture();
    check_local_window();
    check_warp_sync();
    check_warp_progress();
    check_tmem();
    check_image_tile();
    check_wide_tile();
    check_paired_gather();
    check_tile_queue(&dma);
    check_predicated_wait();
    check_bulk_groups();
    check_shared_bulk();
    check_dmma();
    check_sparse();
    check_sparse_bytes();
    check_sparse_bytes_mn();
    check_sparse_mn();
    check_mma_wide_scales();
    check_mma_tf32_mn();
    check_mma_accumulator();
    check_mma_half_output();
    check_paired_mma_mask();
    check_collectors();
    check_async_store();
    check_tensor_copy();
    check_zero_tile();
    check_cluster_claims();

    /* Permission changes must affect the next submission, even after reset. */
    descriptor(vecadd_code, 1, 32);
    set_args(VA(src), VA(other), 29);
    vectors(29, 1, false);
    dma.enabled = false;
    accel_submit(engine, VA(qmd), 1);
    assert(engine->cmd.status == AEMU_ACCEL_FAULT);
    assert(engine->cmd.error == AEMU_ACCEL_DMA_ERROR && engine->cmd.fault == VA(qmd));
    assert(!ram.complete);
    accel_reset(engine);
    dma.enabled = true;
    direct();
    vectors(29, 1, true);
    accel_cleanup(engine);
    free(engine);
}
