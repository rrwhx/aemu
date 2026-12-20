/* Functional SM100 compute queue. Field numbering follows NVIDIA's
 * open-gpu-doc classes/compute/clcdc0{,qmd}.h, host/clc76f.h and
 * dma-copy/clc9b5.h. The control registers belong to AEMU. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "cubin.h"
#include "capture.h"
#include "qmd.h"

enum { CLASS_COMPUTE = 0xcdc0,
       CLASS_COPY = 0xc9b5 };

uint8_t* b200_map_range(B200* s, uint64_t addr, unsigned size, DMAAccess access, GpuMapping* range) {
    uint8_t* p = s->map_gpu ? s->map_gpu(s->opaque, addr, size, access, range)
                            : accel_dma(&s->parent, addr, size, access);
    if (!p) {
        fault(s, AEMU_ACCEL_DMA_ERROR, size, addr);
    } else if (unlikely(s->capture)) {
        b200_capture_access(s, addr, size, access, p, range);
    }
    return p;
}

uint8_t* b200_shared(B200* s, uint32_t addr, unsigned bytes) {
    unsigned rank = addr >> 24;
    addr &= 0xffffff;
    if (rank >= s->grid.shape.ctas || addr > s->grid.shared_size ||
        bytes > s->grid.shared_size - addr) {
        fault(s, AEMU_ACCEL_DEVICE_ERROR, bytes, (rank << 24) | addr);
        return NULL;
    }
    return b200_cta(s, rank)->shared + addr;
}

static void advance_cluster(B200* s) {
    const Grid* g = &s->grid;
    for (unsigned i = 0; i < 3; i++) {
        if (++s->progress.next[i] < g->shape.dim[i]) {
            return;
        }
        s->progress.next[i] = 0;
    }
    s->progress.exhausted = true;
}

/* The unissued tail is also the cluster launch control work queue.
 * A successful request removes exactly one cluster from that tail.
 * SM100 query_cancel reads X, packed Y/Z and a success bit. */
bool b200_cancel_cluster(B200* s, uint32_t result, uint32_t barrier, bool multicast) {
    Grid* g = &s->grid;
    unsigned start = multicast ? 0 : s->cta->rank;
    unsigned end = multicast ? g->shape.ctas : start + 1;
    uint8_t response[16] = {0};
    if ((result & 15) || (barrier & 7)) {
        return unsupported(s);
    }
    bool grant = !s->progress.exhausted && !g->shape.cooperative &&
                 (multicast || g->shape.ctas == 1) &&
                 s->progress.next[1] * g->shape.cluster[1] <= UINT16_MAX &&
                 s->progress.next[2] * g->shape.cluster[2] <= UINT16_MAX;
    if (grant) {
        stl_le_p(response, s->progress.next[0] * g->shape.cluster[0]);
        stw_le_p(response + 4, s->progress.next[1] * g->shape.cluster[1]);
        stw_le_p(response + 6, s->progress.next[2] * g->shape.cluster[2]);
        stl_le_p(response + 8, 1);
    }
    for (unsigned j = start; j < end; j++) {
        uint32_t addr = (j << 24) | (result & 0xffffff);
        uint32_t bar = (j << 24) | (barrier & 0xffffff);
        uint8_t* p = b200_shared(s, addr, sizeof(response));
        if (!p) {
            return false;
        }
        memcpy(p, response, sizeof(response));
        if (!b200_arrive(s, bar, 0, -16)) {
            return false;
        }
    }
    if (grant) {
        advance_cluster(s);
    }
    return true;
}

/* Fill the bounded resident set with whole clusters. Independent CTAs
 * are one-CTA clusters, so the same scheduler also runs cooperative
 * grids whose blocks must make progress before any one block exits. */
static bool begin_batch(B200* s) {
    Grid* g = &s->grid;
    s->progress.live = s->progress.resident_count = 0;
    s->progress.next_cta = s->progress.next_warp = 0;
    unsigned capacity = MAX(g->shape.ctas, b200_residency(g->shape.threads, g->shared_size));
    while (!s->progress.exhausted && s->progress.resident_count + g->shape.ctas <= capacity) {
        for (unsigned rank = 0; rank < g->shape.ctas; rank++) {
            unsigned slot = s->progress.resident_count++;
            if (!s->resident[slot]) {
                s->resident[slot] = calloc(1, sizeof(CTA));
                if (!s->resident[slot]) {
                    return fault(s, AEMU_ACCEL_NO_MEMORY, slot, 0);
                }
            }
            CTA* cta = s->resident[slot];
            cta->slot = slot;
            cta->runnable = UINT32_MAX >> (MAX_WARPS - g->shape.warps);
            cta->arrivals = cta->phase = 0;
            /* Local storage is private to this CTA. A new block may never
             * use it, even if the preceding kernel had a large stack. */
            free(cta->local);
            cta->local = NULL;
            cta->rank = rank;
            unsigned r = rank;
            for (unsigned i = 0; i < 3; i++) {
                cta->id[i] = s->progress.next[i] * g->shape.cluster[i] + r % g->shape.cluster[i];
                r /= g->shape.cluster[i];
            }
            cta->allocations = cta->peer_alloc = 0;
            memset(cta->collector_key, 0, sizeof(cta->collector_key));
            memset(cta->barriers, 0, sizeof(cta->barriers));
            memset(cta->shared, 0, g->shared_size);
            /* R580 prepends a prologue for clustered CUBINs. Paired
             * TMEM allocation uses a one-arrival barrier and opposite
             * phase bits in the ABI-reserved shared memory. Native
             * channels execute the prologue themselves. */
            if (g->code_size && g->shape.ctas >= 2 && g->shared_size >= 0x64) {
                stq_le_p(cta->shared + 0x58, (UINT64_C(0xfffff) << 43) | (0xfffffu << 1));
                cta->transactions[0x58 / 8] = 0;
                stl_le_p(cta->shared + 0x60, !(rank & 1));
            }
            memset(cta->warp, 0, g->shape.warps * sizeof(Warp));
            for (unsigned i = 0; i < g->shape.warps; ++i) {
                Warp* w = &cta->warp[i];
                unsigned n = MIN(g->shape.threads - i * LANES, LANES);
                w->live = UINT32_MAX >> (LANES - n);
                w->pred[SASS_PT] = UINT32_MAX;
                w->upred = 1u << SASS_PT;
                w->pc = g->entry;
            }
        }
        s->progress.live += g->shape.ctas * g->shape.threads;
        advance_cluster(s);
    }
    s->cta = s->resident[0];
    return true;
}

/* Every frontend hands off cluster counts, CTA shape and thread
 * shape. A cooperative grid must fit without starting a second wave. */
unsigned b200_geometry(GridShape* shape, unsigned shared) {
    unsigned threads = 1, ctas = 1;
    for (unsigned i = 0; i < 3; i++) {
        if (!shape->block[i] || shape->block[i] > MAX_WARPS * LANES / threads ||
            !shape->cluster[i] || shape->cluster[i] > MAX_CLUSTER_CTAS / ctas ||
            !shape->dim[i] || shape->dim[i] > (i ? UINT16_MAX : INT32_MAX) ||
            shape->dim[i] > UINT32_MAX / shape->cluster[i]) {
            return AEMU_ACCEL_BAD_COMMAND;
        }
        threads *= shape->block[i];
        ctas *= shape->cluster[i];
    }
    if (shape->block[2] > 64 || shared > AEMU_B200_MAX_SHARED) {
        return AEMU_ACCEL_BAD_COMMAND;
    }
    if (shape->cooperative) {
        unsigned limit = b200_residency(threads, shared) / ctas;
        for (unsigned i = 0; i < 3; i++) {
            if (shape->dim[i] > limit) {
                return AEMU_ACCEL_UNSUPPORTED;
            }
            limit /= shape->dim[i];
        }
    }
    shape->ctas = ctas;
    shape->threads = threads;
    shape->warps = DIV_ROUND_UP(threads, LANES);
    return 0;
}

/* The watchdog bounds an entire grid. Keep small launches bounded as
 * before and give large grids time for per-warp work (including CAS
 * retries). Saturate at the width of the recorded step limit. */
uint32_t b200_grid_limit(const GridShape* shape) {
    enum { MIN_GRID_STEPS = 1u << 28,
           STEPS_PER_WARP = 1u << 15 };
    uint64_t limit = (uint64_t)shape->ctas * shape->warps * STEPS_PER_WARP;
    for (unsigned i = 0; i < ARRAY_SIZE(shape->dim); i++) {
        limit *= shape->dim[i];
        if (limit >= UINT32_MAX) {
            return UINT32_MAX;
        }
    }
    return MAX(limit, MIN_GRID_STEPS);
}

/* The host drains slices synchronously. GB100 yields between slices so
 * other channels and replayable faults can make progress. Explicit test
 * device limits and snapshot replay retain their supplied budgets. */
void b200_native_begin(B200* s) {
    s->limit = b200_grid_limit(&s->grid.shape);
    b200_capture_begin(s);
}

bool b200_native_step(B200* s, bool* saved) {
    if (s->parent.cmd.status == AEMU_ACCEL_BUSY && accel_run(&s->parent)) {
        return true;
    }
    if (s->capture) {
        bool written = b200_capture_end(s);
        if (saved) {
            *saved = written;
        }
    }
    return false;
}

static bool release_grid(B200* s);

static bool start_grid(B200* s, uint64_t addr, bool replay) {
    Grid* g = &s->grid;
    if (g->null_grid) {
        if (!release_grid(s)) {
            return false;
        }
        s->parent.cmd.completed++;
        accel_complete(&s->parent);
        return true;
    }
    if (!g->bank[0].size) {
        return fault(s, AEMU_ACCEL_BAD_COMMAND, 0, addr);
    }
    unsigned error = b200_geometry(&g->shape, g->shared_size);
    if (error) {
        return fault(s, error, g->shared_size, addr);
    }
    if (g->code_size && !replay) {
        b200_cubin_geometry(s);
    }
    s->progress = (GridProgress){0};
    return begin_batch(s);
}

static bool launch(B200* s, uint64_t addr) {
    bool cubin = s->mode == AEMU_B200_CUBIN || s->mode == AEMU_B200_MODULE;
    return (cubin ? b200_load_cubin(s, addr) : b200_read_qmd(s, addr)) && start_grid(s, addr, false);
}

static bool advance_grid(B200* s) {
    return s->progress.exhausted ? release_grid(s) : begin_batch(s);
}

static bool release_grid(B200* s) {
    Grid* g = &s->grid;
    /* Completion stores and interrupts belong to the command processor.
     * Record the grid output before a release can change the same page. */
    if (s->capture) {
        b200_capture_snapshot(s);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(g->release); i++) {
        const Release* r = &g->release[i];
        if (!r->size) {
            continue;
        }
        if (s->release) {
            if (!s->release(s->opaque, r)) {
                return fault(s, AEMU_ACCEL_DMA_ERROR, r->size, r->address);
            }
            continue;
        }
        uint8_t* p = b200_map(s, r->address, r->size, r->op == EXCHANGE ? DMA_WRITE : DMA_RW);
        if (!p) {
            return false;
        }
        uint64_t timestamp = r->size == 16 ? b200_elapsed_ns(s->parent.machine) : 0;
        b200_release_store(p, r, timestamp);
    }
    ++s->dispatched;
    return true;
}

static bool method(B200* s, unsigned m, uint32_t data) {
    uint16_t* cls = &s->classes[s->push.subchannel];
    if (m == 0 && ((uint16_t)data == CLASS_COMPUTE || (uint16_t)data == CLASS_COPY)) {
        *cls = data;
        return true;
    }
    if (push_nop(*cls, m)) {
        return true;
    }
    if (*cls == CLASS_COMPUTE) {
        switch (m) {
        case 0x2b4: /* SEND_PCAS_A */
            s->qmd = (uint64_t)data << 8;
            return true;
        case 0x2bc: /* SEND_SIGNALING_PCAS_B */
        case 0x2c0: /* SEND_SIGNALING_PCAS2_B */
            if (data == 2 || data == 3) {
                return launch(s, s->qmd);
            }
            break;
        }
    } else if (*cls == CLASS_COPY) {
        if (m >= 0x400 && m <= 0x41c) {
            s->copy[(m - 0x400) / 4] = data;
            return true;
        }
        if (m == 0x300 && (data & ~0x203u) == 0x180 && (data & 3) && (data & 3) != 3) {
            s->src = ((uint64_t)s->copy[0] << 32) | s->copy[1];
            s->dst = ((uint64_t)s->copy[2] << 32) | s->copy[3];
            s->lines = data & 0x200 ? s->copy[7] : 1;
            if (s->lines && s->copy[6] && s->copy[6] <= (1u << 24)) {
                return true;
            }
        }
    }
    return fault(s, AEMU_ACCEL_UNSUPPORTED, m, s->push.addr - 4);
}

/* Fetch one packet header or one method. A method that starts work
 * suspends this channel until the copy or grid has completed. */
static bool push(B200* s) {
    AccelCommand* cmd = &s->parent.cmd;
    if (!s->push.words) {
        uint64_t addr = cmd->base + (uint64_t)cmd->completed * 8;
        uint8_t* p = b200_map(s, addr, 8, DMA_READ);
        if (!p) {
            return false;
        }
        uint64_t entry = ldq_le_p(p);
        if (!push_begin(&s->push, entry)) {
            return fault(s, AEMU_ACCEL_BAD_COMMAND, entry, addr);
        }
    }
    uint8_t* p = b200_map(s, s->push.addr, 4, DMA_READ);
    if (!p) {
        return false;
    }
    unsigned m;
    uint32_t value, word = ldl_le_p(p);
    switch (push_word(&s->push, word, &m, &value)) {
    case PUSH_HEADER:
        return true;
    case PUSH_METHOD:
        return method(s, m, value);
    default:
        return fault(s, AEMU_ACCEL_BAD_COMMAND, word, s->push.addr - 4);
    }
}

static bool copy_line(B200* s) {
    uint32_t bytes = s->copy[6];
    uint8_t* src = b200_map(s, s->src, bytes, DMA_READ);
    uint8_t* dst = src ? b200_map(s, s->dst, bytes, DMA_WRITE) : NULL;
    if (!dst) {
        return false;
    }
    memmove(dst, src, bytes);
    if (--s->lines) {
        if (s->src > UINT64_MAX - s->copy[4] || s->dst > UINT64_MAX - s->copy[5]) {
            return fault(s, AEMU_ACCEL_DMA_ERROR, bytes, s->src);
        }
        s->src += s->copy[4];
        s->dst += s->copy[5];
    }
    return true;
}

static void reset(AccelDevice* dev) {
    B200* s = (B200*)dev;
    b200_capture_abort(s, "engine reset");
    for (unsigned i = 0; i < MAX_CTAS; i++) {
        CTA* cta = s->resident[i];
        if (cta) {
            free(cta->local);
            free(cta);
            s->resident[i] = NULL;
        }
    }
    s->cta = NULL;
    s->mode = AEMU_B200_QMD;
    s->context = (B200Context){0};
    s->vm = (B200Translations){0};
    s->progress = (GridProgress){0};
    s->context.shared_window = UINT64_C(0x10000) << 32;
    s->context.local_window = UINT64_C(0x10001) << 32;
    s->limit = AEMU_B200_DEFAULT_LIMIT;
    s->pc = s->lo = s->hi = s->dispatched = s->warp_id = 0;
    s->grid = (Grid){0};
    s->tiles.head = s->tiles.count = 0;
    memset(s->decode_cache, 0, sizeof(s->decode_cache));
#ifdef CONFIG_STAT
    s->decode_stats = (DecodeStats){0};
#endif
}

static void prepare_submission(B200* s) {
#ifdef CONFIG_STAT
    memset(&s->profile, 0, sizeof(s->profile));
#endif
    /* SM100 has no guest-readable sticky FP exception flags. Start
     * with inexact set so SoftFloat can use its guarded host path even
     * for exact inputs, common in block-scaled tensor products. */
    s->fp = (float_status){.float_exception_flags = float_flag_inexact};
    set_float_2nan_prop_rule(float_2nan_prop_ab, &s->fp);
    set_float_3nan_prop_rule(float_3nan_prop_abc, &s->fp);
    set_float_infzeronan_rule(float_infzeronan_dnan_never, &s->fp);
    set_float_default_nan_pattern(0x40, &s->fp);
    s->pc = s->lo = s->hi = s->dispatched = s->warp_id = 0;
    s->grid = (Grid){0};
    s->tiles.head = s->tiles.count = 0;
    s->vm.retry_access = 0;
    s->progress.live = s->lines = 0;
    s->push = (GpuPush){0};
    s->qmd = 0;
    memset(s->classes, 0, sizeof(s->classes));
    memset(s->copy, 0, sizeof(s->copy));
}

/* The host has already resolved the entry and owns the module storage. */
bool b200_launch_kernel(B200* s, const B200Kernel* k, uint64_t image, uint64_t storage,
                        const GridShape* shape,
                        uint32_t shared, uint64_t param_addr, const void* params, size_t bytes) {
    s->parent.cmd = (AccelCommand){.count = 1, .status = AEMU_ACCEL_BUSY};
    prepare_submission(s);
    if (!b200_bind_kernel(s, k, image, storage, shape, shared, param_addr, params, bytes)) {
        return false;
    }
    return start_grid(s, image + k->text.offset, false);
}

/* Reuse the normal launch validation and scheduler with the recorded
 * parameter bank, including the original launch ID and grid arguments. */
bool b200_replay_start(B200* s) {
    Grid grid = s->grid;
    s->parent.cmd = (AccelCommand){.count = 1, .status = AEMU_ACCEL_BUSY};
    prepare_submission(s);
    s->grid = grid;
    memset(s->grid.release, 0, sizeof(s->grid.release));
    return !grid.null_grid && start_grid(s, grid.entry, true);
}

static void start(AccelDevice* dev) {
    B200* s = (B200*)dev;
    AccelCommand* cmd = &dev->cmd;
    if (!cmd->count || !s->limit || s->mode > AEMU_B200_MODULE ||
        (s->mode != AEMU_B200_GPFIFO && cmd->count != 1) || (cmd->base & 7) ||
        cmd->base > UINT64_MAX - (uint64_t)cmd->count * 8) {
        accel_fail(dev, AEMU_ACCEL_BAD_COMMAND, s->mode, cmd->base);
        return;
    }
    prepare_submission(s);
    if (s->mode != AEMU_B200_GPFIFO) {
        launch(s, cmd->base);
    }
}

static uint32_t run(AccelDevice* dev) {
    B200* s = (B200*)dev;
    AccelCommand* cmd = &dev->cmd;
    s->vm.fetch.size = 0;
    s->vm.atomic.size = 0;
    memset(s->vm.data, 0, sizeof(s->vm.data));
    enum { STEPS_PER_SLICE = 64 };
    unsigned budget = STEPS_PER_SLICE;
    while (budget) {
        --budget;
        if (cmd->steps >= s->limit) {
            accel_fail(dev, AEMU_ACCEL_LIMIT, s->limit, s->pc);
            return 0;
        }
        ++cmd->steps;
        if (s->tiles.count && !b200_advance_tile(s)) {
            /* A later warp may have issued since the copy was queued. */
            TensorCopy* t = &s->tiles.entries[s->tiles.head];
            s->pc = t->pc;
            s->lo = t->lo;
            s->hi = t->hi;
            s->warp_id = t->warp;
            return 0;
        }
        if (s->progress.live) {
            if (!b200_issue(s, &budget) || (!s->progress.live && !advance_grid(s))) {
                return 0;
            }
        } else if (s->lines) {
            budget = 0;
            if (!copy_line(s)) {
                return 0;
            }
        } else if (!push(s)) {
            return 0;
        }
        if (!s->progress.live && !s->push.words && !s->lines && ++cmd->completed == cmd->count) {
            accel_complete(dev);
            return 0;
        }
    }
    return 1;
}

static uint32_t read_reg(AccelDevice* dev, unsigned reg) {
    B200* s = (B200*)dev;
    switch (reg) {
    case AEMU_B200_MODE:
        return s->mode;
    case AEMU_B200_LIMIT:
        return s->limit;
    case AEMU_B200_PC_LO:
        return s->pc;
    case AEMU_B200_PC_HI:
        return s->pc >> 32;
    case AEMU_B200_WARP:
        return s->warp_id;
    case AEMU_B200_CTA_X:
    case AEMU_B200_CTA_Y:
    case AEMU_B200_CTA_Z:
        return s->cta ? s->cta->id[(reg - AEMU_B200_CTA_X) / 4] : 0;
    case AEMU_B200_INSN:
        return s->lo;
    case AEMU_B200_INSN + 4:
        return s->lo >> 32;
    case AEMU_B200_INSN + 8:
        return s->hi;
    case AEMU_B200_INSN + 12:
        return s->hi >> 32;
    case AEMU_B200_DISPATCHES:
        return s->dispatched;
    default:
        return 0;
    }
}

static void write_reg(AccelDevice* dev, unsigned reg, uint32_t value) {
    B200* s = (B200*)dev;
    if (reg == AEMU_B200_MODE) {
        s->mode = value;
    } else if (reg == AEMU_B200_LIMIT) {
        s->limit = value;
    }
}

const AccelOps b200_ops = {
    .size = sizeof(B200),
    .bridge_id = AEMU_B200_ID,
    .reset = reset,
    .destroy = reset,
    .read = read_reg,
    .write = write_reg,
    .start = start,
    .run = run,
};
