/* SM100a functional execution. A warp issues one PC at a time, taking a
 * snapshot of participating lanes before evaluating predicates or branches. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/bitops.h"
#include "qemu/host-utils.h"
#include "cubin.h"
#include "sass.h"
#include "decode.inc"

#ifdef CONFIG_STAT
void b200_print_profile(FILE* out, const SassProfile* p) {
    fprintf(out, " issued=%" PRIu64 " split=%" PRIu64 " loads=%" PRIu64 " stores=%" PRIu64 " read_bytes=%" PRIu64 " written_bytes=%" PRIu64 " tensor_macs=%" PRIu64,
            p->issued, p->split, p->loads, p->stores, p->read_bytes, p->written_bytes,
            p->tensor_macs);
    for (unsigned i = 0; i < ARRAY_SIZE(p->ops); i++) {
        if (p->ops[i]) {
            fprintf(out, " %s=%" PRIu64, b200_opcode_name(i), p->ops[i]);
        }
    }
    fputc('\n', out);
}
#endif

bool b200_decodes(const uint8_t* instruction) {
    return decode(ldq_le_p(instruction), ldq_le_p(instruction + 8)) != OP_INVALID;
}

_Static_assert(OP_COUNT <= 256, "SASS opcode fits the decode cache");
enum { LANE_GUARD,
       UNIFORM_GUARD,
       UNIFORM_ALU };

static const TensorKind tensor[OP_COUNT] = {
    [OP_TC_F16] = TC_F16,
    [OP_TC_F8] = TC_F8,
    [OP_TC_F4] = TC_NVF4,
    [OP_TC_I8] = TC_I8,
    [OP_TC_MXF8] = TC_MXF8,
    [OP_TC_MXF4] = TC_MXF4,
};

static unsigned guard_kind(SassOp op) {
    switch (op) {
    case OP_UBREV:
    case OP_UBMSK:
    case OP_USGXT:
    case OP_USHF64HI:
    case OP_USHF64L:
    case OP_UPLOP3:
    case OP_UP2UR:
    case OP_UR2UP:
    case OP_UPRMT:
    case OP_UASHR:
    case OP_REG_ALLOC:
    case OP_ULEAHI:
    case OP_UISETP:
    case OP_USEL:
    case OP_USHF64:
    case OP_UIMAD_WIDE:
    case OP_UMOV:
    case OP_S2UR:
    case OP_UIADD3:
    case OP_UIADD64:
    case OP_ULEA:
    case OP_ULOP3:
    case OP_USHF:
    case OP_UFLO:
    case OP_UIMAD:
    case OP_UPOPC:
        return UNIFORM_ALU;
    case OP_BRXU:
    case OP_JMXU:
    case OP_CGA_ARV:
    case OP_CGA_WAIT:
    case OP_WORKID:
    case OP_TMA_LOAD:
    case OP_TMA_STORE:
    case OP_BULK_COMMIT:
    case OP_COMMIT2:
    case OP_LDCU:
    case OP_MBINIT:
    case OP_UREDGR:
    case OP_TMCOPY:
    case OP_TMSHIFT:
    case OP_TMALLOC:
    case OP_TMFREE:
    case OP_COMMIT:
        return UNIFORM_GUARD;
    default:
        return tensor[op] ? UNIFORM_GUARD : LANE_GUARD;
    }
}

/* Always fetch through the current GPU address space before consulting
 * the cache. A new channel, remap or code write can change either word. */
static inline const SassInsn* decode_instruction(B200* s) {
    SassInsn* insn = &s->decode_cache[(s->pc >> 4) & (SASS_CACHE_SLOTS - 1)];
    if (insn->lo == s->lo && insn->hi == s->hi && insn->op != OP_INVALID) {
#ifdef CONFIG_STAT
        decode_stats_hit(&s->decode_stats);
#endif
        return insn;
    }
    SassOp op = decode(s->lo, s->hi);
#ifdef CONFIG_STAT
    decode_stats_slow(&s->decode_stats, op != OP_INVALID);
#endif
    if (op == OP_INVALID) {
        return NULL;
    }
    *insn = (SassInsn){
        .lo = s->lo,
        .hi = s->hi,
        .op = op,
        .guard_kind = guard_kind(op),
        .compute = b200_warp_op(op),
        .dst = s->lo >> 16,
        .a = s->lo >> 24,
        .b = s->lo >> 32,
        .c = s->hi,
        .guard = extract64(s->lo, 12, 4),
        .form = extract64(s->lo, 9, 3),
    };
    return insn;
}

static bool shuffle(Warp* w, uint32_t mask, const SassInsn* insn) {
    uint64_t x = insn->lo;
    unsigned control = extract64(x, 40, 13);
    unsigned mode = extract64(x, 58, 2);
    uint32_t result[LANES], valid = 0;
    FOR_LANES(i, mask) {
        unsigned b = x & 0x800 ? extract64(x, 53, 5) : reg(w, insn->b, i) & 31;
        unsigned limit = x & 0x400 ? control : reg(w, insn->c, i);
        unsigned clamp = limit & 31, seg = (limit >> 8) & 31;
        unsigned lo = i & seg, hi = lo | (clamp & ~seg);
        unsigned j = mode == 0 ? lo | (b & ~seg) : mode == 1 ? i - b
                                               : mode == 2   ? i + b
                                                             : i ^ b;
        if (j < LANES && (mode == 1 ? j >= hi : j <= hi)) {
            valid |= 1u << i;
        } else {
            j = i;
        }
        /* CUDA leaves an inactive source undefined. Return zero to keep
         * stale registers from exited lanes out of the result. */
        result[i] = mask & (1u << j) ? reg(w, insn->a, j) : 0;
    }
    set_pred(w, extract64(insn->hi, 17, 3), mask, valid);
    FOR_LANES(i, mask) {
        put(w, insn->dst, i, result[i]);
    }
    return true;
}

/* The shared word contains reload count, pending arrivals and parity.
 * Track byte credits separately: in a synchronous model data may land
 * before arrive.expect_tx posts its expected byte count. */
static bool update_barrier(B200* s, uint32_t addr, unsigned arrivals, int32_t delta, bool drop) {
    uint8_t* p = b200_shared(s, addr, 8);
    if (!p || (addr & 7)) {
        return fault(s, AEMU_ACCEL_DEVICE_ERROR, 8, addr);
    }
    int32_t* tx = &b200_cta(s, addr >> 24)->transactions[(addr & 0xffffff) / 8];
    int64_t pending = (int64_t)*tx + delta;
    if (pending > INT32_MAX || pending < INT32_MIN) {
        return unsupported(s);
    }
    uint32_t lo = ldl_le_p(p), hi = ldl_le_p(p + 4);
    unsigned count = (hi >> 11) & 0xfffff;
    unsigned left = (-count) & 0xfffff;
    if (drop && arrivals) {
        /* Expected and pending arrival counts are both stored negated.
         * A drop reduces this phase and every following phase. */
        unsigned expected = (-(lo >> 1)) & 0xfffff;
        if (arrivals > expected || arrivals > left) {
            return unsupported(s);
        }
        lo = deposit32(lo, 1, 20, arrivals - expected);
        stl_le_p(p, lo);
    }
    *tx = pending;
    left -= MIN(left, arrivals);
    if (!left && !pending) {
        hi ^= 1u << 31;
        count = (lo >> 1) & 0xfffff;
    } else {
        count = (-left) & 0xfffff;
    }
    stl_le_p(p + 4, (hi & 0x800007ffu) | (count << 11));
    return true;
}

bool b200_arrive(B200* s, uint32_t addr, unsigned arrivals, int32_t delta) {
    return update_barrier(s, addr, arrivals, delta, false);
}

static bool barrier_memory(B200* s, Warp* w, uint32_t mask, const SassInsn* insn) {
    SassOp op = insn->op;
    unsigned dst = insn->dst, a = insn->a, b = insn->b;
    uint32_t offset = sextract64(insn->lo, 40, 24);
    if (op == OP_MBINIT) {
        uint32_t addr = uniform(w, a) + offset;
        uint8_t* p = b200_shared(s, addr, 8);
        if (!p || (addr & 7)) {
            return fault(s, AEMU_ACCEL_DEVICE_ERROR, 8, addr);
        }
        uint64_t old = ldq_le_p(p);
        stq_le_p(p, upair(w, b));
        b200_cta(s, addr >> 24)->transactions[(addr & 0xffffff) / 8] = 0;
        put_u(w, dst, old);
        if (dst < 254) {
            put_u(w, dst + 1, old >> 32);
        }
        return true;
    }
    if (op == OP_COMMIT || op == OP_COMMIT2) {
        uint32_t addr = uniform(w, a) + offset;
        if (op == OP_COMMIT) {
            return b200_arrive(s, addr, 1, 0);
        }
        uint32_t targets = uniform(w, insn->c) & 0xffff;
        if (targets >> s->grid.shape.ctas) {
            return unsupported(s);
        }
        FOR_LANES(j, targets) {
            if (!b200_arrive(s, (j << 24) | (addr & 0xffffff), 1, 0)) {
                return false;
            }
        }
        return true;
    }
    uint32_t base = uniform(w, insn->c) + offset;
    uint32_t done = 0;
    FOR_LANES(i, mask) {
        uint32_t addr = base + reg(w, a, i);
        uint8_t* p = b200_shared(s, addr, 8);
        if (!p || (addr & 7)) {
            return fault(s, AEMU_ACCEL_DEVICE_ERROR, 8, addr);
        }
        uint64_t old = ldq_le_p(p);
        uint32_t v = reg(w, b, i);
        if (op == OP_COPY_ARRIVE) {
            /* LDGSTS has already finished. TRANSCNT completes the unit
             * reserved by A0T1, ARVCNT uses an existing arrival slot. */
            bool tx = insn->hi & 0x2000;
            if (!b200_arrive(s, addr, !tx, tx ? -1 : 0)) {
                return false;
            }
        } else if (op == OP_ARRIVE) {
            unsigned mode = extract64(insn->hi, 20, 3);
            bool drop = insn->hi & 0x800;
            unsigned arrivals = mode == 5 ? v : mode < 2;
            int32_t delta = 0;
            switch (mode) {
            case 0:
            case 3:
            case 4: /* A1TR, A0TR, A0TX */
                if (v > INT32_MAX) {
                    return unsupported(s);
                }
                delta = mode == 4 ? -(int32_t)v : (int32_t)v;
                break;
            case 2:
                delta = 1;
                break; /* A0T1 */
            case 1:
            case 5:
                break; /* A1T0, ART0 */
            default:
                return unsupported(s);
            }
            if (!update_barrier(s, addr, arrivals, delta, drop)) {
                return false;
            }
            put(w, dst, i, old);
            if (dst < 254) {
                put(w, dst + 1, i, old >> 32);
            }
        } else if ((old >> 63) != (v >> 31)) {
            done |= 1u << i;
        }
    }
    if (op == OP_MBWAIT) {
        set_pred(w, extract64(insn->hi, 17, 3), mask, done);
    }
    return true;
}

static bool tmem(B200* s, Warp* w, uint32_t mask, const SassInsn* insn) {
    SassOp op = insn->op;
    if (op == OP_TMALLOC || op == OP_TMFREE) {
        /* UTCATOMSWS uses a 32-bit bitmap. ptxas allocates one bit
         * in each half for a 32-column allocation. */
        unsigned pd = extract64(insn->hi, 17, 3);
        uint32_t bits = uniform(w, insn->b);
        uint32_t old = s->cta->allocations;
        bool pair = insn->hi & (1u << 21);
        if (pair && (s->cta->rank ^ 1) >= s->grid.shape.ctas) {
            return unsupported(s);
        }
        CTA* peer = pair ? b200_cta(s, s->cta->rank ^ 1) : NULL;
        if (op == OP_TMFREE) {
            s->cta->allocations &= bits;
            put_u(w, insn->dst, old);
        } else {
            if (!bits || bits > 16 || (bits & (bits - 1))) {
                return unsupported(s);
            }
            if (peer && s->cta->peer_alloc) {
                unsigned start = ctz32(s->cta->peer_alloc);
                s->cta->peer_alloc &= s->cta->peer_alloc - 1;
                set_upred(w, pd, true);
                put_u(w, insn->dst, start);
                return true;
            }
            if (peer) {
                old |= peer->allocations;
            }
            unsigned start = 0;
            uint32_t span = ((1u << bits) - 1) * 0x10001u;
            while (start < 16 && (old & (span << start))) {
                start += bits;
            }
            set_upred(w, pd, start != 16);
            if (start < 16) {
                for (unsigned i = 0; i < TM_ROWS; i++) {
                    memset(&s->cta->tm[i][start * 32], 0, bits * 32 * sizeof(uint32_t));
                }
                s->cta->allocations |= span << start;
                if (peer) {
                    peer->peer_alloc |= 1u << start;
                    peer->allocations |= span << start;
                    for (unsigned i = 0; i < TM_ROWS; i++) {
                        memset(&peer->tm[i][start * 32], 0, bits * 32 * sizeof(uint32_t));
                    }
                }
                put_u(w, insn->dst, start);
            }
        }
        return true;
    }

    bool load = op != OP_STTM;
    unsigned r = load ? insn->dst : insn->b;
    uint32_t addr = uniform(w, load ? insn->b : insn->c) + extract64(insn->lo, 40, 24);
    unsigned row = addr >> 16, col = addr & 0xffff;
    /* PTX 8.7 tables 47 and 48. Repetition appends a whole fragment
     * across columns. A packed register represents two adjacent cells. */
    unsigned layout = extract64(insn->hi, 17, 2);
    bool split = insn->hi & (1u << 23);
    unsigned pack = insn->hi & (1u << 16) ? 2 : 1;
    unsigned repeat = 1u << extract64(insn->hi, 19, 3);
    unsigned rows = !split && layout == 2 ? 32 : 16;
    unsigned words = !split && layout < 2 ? 2u << layout : 1;
    unsigned count = repeat * words;
    unsigned width = count * pack * (rows == 16 && !split ? 2 : 1);
    if (row < LANES) {
        row += (s->warp_id % 4) * LANES;
    }
    if (count > 128 || r + count > 255 || row > TM_ROWS - rows ||
        (row & (rows - 1)) || col + width > TM_COLS) {
        return unsupported(s);
    }
    if (!b200_tm_range(s->cta, col, width)) {
        return fault(s, AEMU_ACCEL_DEVICE_ERROR, op, addr);
    }
    if (split) {
        mask &= layout ? 0xffff0000u : 0x0000ffffu;
    }
    FOR_LANES(i, mask) {
        for (unsigned j = 0; j < count; j++) {
            unsigned line = i, offset = j;
            if (split) {
                line = i % 16;
            } else if (words > 1) {
                unsigned pairs = words / 2;
                line = i / 4 + ((j / pairs) & 1) * 8;
                offset = (j / words * 4 + i % 4) * pairs + j % pairs;
            } else if (rows == 16) {
                line = i / 4 + (i & 1) * 8;
                offset = j * 2 + ((i >> 1) & 1);
            }
            uint32_t* cell = &s->cta->tm[row + line][col + offset * pack];
            if (load) {
                put(w, r + j, i, pack == 2 ? (cell[0] & 0xffff) | (cell[1] << 16) : *cell);
            } else {
                uint32_t value = reg(w, r + j, i);
                if (pack == 2) {
                    cell[0] = (uint16_t)value;
                    cell[1] = value >> 16;
                } else {
                    *cell = value;
                }
            }
        }
    }
    return true;
}

/* A converged warp has one PC. Materialize per-lane PCs only for a
 * partial update or an indirect branch. Rejoin at the next common PC. */
static void split_pc(Warp* w) {
    if (!w->divergent) {
        FOR_LANES(i, w->live) {
            w->lane_pc[i] = w->pc;
        }
        w->divergent = true;
    }
}

static void set_pc(Warp* w, uint32_t mask, uint64_t pc) {
    if (mask == w->live) {
        w->pc = pc;
        w->divergent = false;
    } else if (mask) {
        split_pc(w);
        FOR_LANES(i, mask) {
            w->lane_pc[i] = pc;
        }
    }
}

static uint32_t issue_group(Warp* w, uint32_t ready, uint64_t* pc) {
    if (!w->divergent) {
        w->yielded = 0;
        *pc = w->pc;
        return ready;
    }
    /* Let other paths run when a lane yields, sleeps or branches to
     * itself. Keep ordinary branches in PC order: a backwards jump can
     * return to an earlier reconvergence point in the same warp. */
    if (!(ready & ~w->yielded)) {
        w->yielded = 0;
    }
    uint64_t first = UINT64_MAX;
    uint32_t group = 0;
    FOR_LANES(i, ready & ~w->yielded) {
        if (w->lane_pc[i] < first) {
            first = w->lane_pc[i];
            group = 0;
        }
        if (w->lane_pc[i] == first) {
            group |= 1u << i;
        }
    }
    /* A yielded lane that reached the same PC has reconverged. */
    FOR_LANES(i, ready & w->yielded) {
        if (w->lane_pc[i] == first) {
            group |= 1u << i;
        }
    }
    *pc = first;
    return group;
}

/* Disjoint groups can reach different warp barriers at the same
 * time. A waiting lane's resume PC identifies its barrier instruction.
 * Re-evaluate live participants when another group exits. */
static void release_warp(Warp* w) {
    uint32_t pending = w->warp_wait;
    while (pending) {
        unsigned first = ctz32(pending);
        uint32_t target = w->warp_target[first] & w->live;
        uint32_t arrived = 1u << first;
        FOR_LANES(i, pending & target & ~arrived) {
            if ((w->warp_target[i] & w->live) == target &&
                (!w->divergent || w->lane_pc[i] == w->lane_pc[first])) {
                arrived |= 1u << i;
            }
        }
        if (!(target & ~arrived)) {
            w->warp_wait &= ~arrived;
        }
        pending &= ~arrived;
    }
}

/* Store the result in each participating lane. A different barrier
 * can complete before a released warp executes B2R.RESULT. */
static void release_barriers(B200* s) {
    CTA* cta = s->cta;
    unsigned active = 0;
    for (unsigned j = 0; j < s->grid.shape.warps; ++j) {
        active += ctpop32(cta->warp[j].live);
    }
    for (unsigned i = 0; i < BARRIERS; ++i) {
        NamedBarrier* bar = &cta->barriers[i];
        if (!bar->count || bar->count < (bar->target ? bar->target : active)) {
            continue;
        }
        unsigned result = bar->reduction == OP_BAR_AND ? bar->votes == bar->count : bar->reduction == OP_BAR_OR ? bar->votes != 0
                                                                                                                : bar->votes;
        for (unsigned j = 0; j < s->grid.shape.warps; ++j) {
            Warp* w = &cta->warp[j];
            if (bar->reduction) {
                FOR_LANES(lane, bar->waiting[j]) {
                    w->barrier_result[lane] = result;
                }
            }
            if (bar->waiting[j]) {
                w->blocked &= ~bar->waiting[j];
                cta->runnable |= 1u << j;
            }
        }
        *bar = (NamedBarrier){0};
    }
}

static bool named_barrier(B200* s, Warp* w, uint32_t mask, const SassInsn* insn) {
    uint64_t x = insn->lo;
    bool id_reg = !(x & 0x800);
    bool count_reg = (x & 0xfff) == 0x31d || (x & 0xfff) == 0x91d;
    unsigned operand = reg(w, insn->b, ctz32(mask));
    unsigned id = id_reg ? operand & 15 : extract64(x, 54, 4);
    unsigned target = count_reg ? operand >> (id_reg ? 16 : 0) : extract64(x, 42, 12);
    unsigned op = insn->op;
    unsigned reduction = op == OP_BAR || op == OP_BAR_ARV ? 0 : op;
    if (id >= BARRIERS || target > s->grid.shape.threads) {
        return unsupported(s);
    }
    NamedBarrier* bar = &s->cta->barriers[id];
    if (bar->count && (bar->target != target || bar->reduction != reduction)) {
        return unsupported(s);
    }
    bar->target = target;
    bar->reduction = reduction;
    bar->count += ctpop32(mask);
    if (reduction) {
        bar->votes += ctpop32(mask & pred(w, insn->hi >> 23));
    }
    if (op != OP_BAR_ARV) {
        bar->waiting[s->warp_id] |= mask;
        w->blocked |= mask;
    }
    release_barriers(s);
    return true;
}

/* Branches split their word address around the source register. */
static uint64_t branch_address(uint64_t x, uint64_t y) {
    return (((x >> 34) | (y << 30)) << 10) | (extract64(x, 16, 8) << 2);
}

/* Sequential PC applies to the issuing group. Only participating lanes
 * may wait for outstanding work or consume a transfer slot. */
static inline uint32_t issue_mask(Warp* w, uint32_t group, const SassInsn* insn) {
    /* PT and UPT are always true. EXIT has a second lane predicate. */
    if (insn->guard == SASS_PT && insn->op != OP_EXIT) {
        return group;
    }
    if (insn->guard_kind != LANE_GUARD) {
        return upred(w, insn->guard) ? group : 0;
    }
    uint32_t mask = group & pred(w, insn->guard);
    return insn->op == OP_EXIT ? mask & pred(w, insn->hi >> 23) : mask;
}

static bool execute(B200* s, Warp* w, uint32_t group, uint32_t mask, const SassInsn* insn) {
    SassOp op = insn->op;
    uint64_t x = insn->lo, y = insn->hi;
    unsigned dst = insn->dst, a = insn->a;
    unsigned pd = extract64(y, 17, 3);
    unsigned id = dst & 15;
    if (insn->compute) {
        return insn->compute(s, w, mask, insn);
    }
    if (insn->guard_kind == UNIFORM_ALU) {
        return b200_uniform_op(s, w, group, op);
    }
    switch (op) {
    case OP_YIELD:
    case OP_NANOSLEEP:
        w->yielded |= mask;
        return true;
    case OP_NOP:
    case OP_DEPBAR:
    case OP_FENCE:
    case OP_RELEASE:
        /* Fences drain outstanding transfers before issue. Same-stream
         * grids run serially, so PREEXIT cannot release a successor
         * early and ACQBULK always observes a completed predecessor. */
        return true;
    case OP_EXIT:
        w->live &= ~mask;
        s->progress.live -= ctpop32(mask);
        release_barriers(s);
        return true;
    case OP_BMOV_FROM:
        FOR_LANES(i, mask) {
            put(w, dst, i, w->exit_pc[i] >> (32 * (a & 1)));
        }
        return true;
    case OP_BMOV_TO:
        FOR_LANES(i, mask) {
            w->exit_pc[i] = y & (1u << 27) ? upair(w, x >> 32) : pair(w, x >> 32, i);
        }
        return true;
    case OP_RET_ABS:
    case OP_CALL_ABS:
        split_pc(w);
        FOR_LANES(i, mask) {
            uint64_t target = (x & 0xfff) == 0x943 ? extract64(branch_address(x, y), 0, 57) : pair(w, a, i);
            if (op == OP_CALL_ABS && s->grid.code_size && s->device_call &&
                target - B200_IMPORT_BASE < B200_CALL_COUNT * B200_INSN_BYTES) {
                unsigned call = (target - B200_IMPORT_BASE) / B200_INSN_BYTES;
                if (target % B200_INSN_BYTES || !s->device_call(s->opaque, call, w, i)) {
                    return unsupported(s);
                }
                continue;
            }
            if (op == OP_CALL_ABS && s->grid.code_size && target == B200_VPRINTF_TRAP) {
                /* nvcc passes the format in R4:R5 and the thread-local
                 * argument buffer in R6:R7. The result is returned in R4. */
                if (!s->device_printf) {
                    return unsupported(s);
                }
                uint32_t address = reg(w, 6, i);
                unsigned bytes = (-address) & (B200_LOCAL_WINDOW_SIZE - 1);
                const uint8_t* args = bytes ? b200_local_ptr(s, i, address, bytes) : NULL;
                if (bytes && !args) {
                    return false;
                }
                put(w, 4, i, s->device_printf(s->opaque, pair(w, 4, i), args, bytes));
                continue;
            }
            w->lane_pc[i] = target;
            if (target & 15) {
                return unsupported(s);
            }
        }
        return true;
    case OP_LEPC:
        if ((x & 0xfff) == 0x34e) {
            if (dst >= 254) {
                return unsupported(s);
            }
            broadcast(w, dst, mask, s->pc);
            broadcast(w, dst + 1, mask, s->pc >> 32);
        } else {
            broadcast(w, dst, mask, s->pc + 16 + sextract64(x, 24, 32));
        }
        return true;
    case OP_TRAP:
        return fault(s, AEMU_ACCEL_DEVICE_ERROR, extract64(x, 34, 30), s->pc);
    case OP_BRADIV: {
        uint32_t wanted = uniform(w, a) ^ -(uint32_t)extract64(y, 18, 1);
        if (mask == group && !(wanted & w->live & ~group)) {
            return true;
        }
        mask = group;
        /* fall through */
    }
    case OP_BRA_ANY:
    case OP_BRAU_ANY:
    case OP_BRA_NOT0:
    case OP_BRAU:
    case OP_BRA:
    case OP_CALL:
    case OP_BRX:
    case OP_BRXU:
    case OP_RET: {
        /* CALL.REL.NOINC uses a compiler-managed return address. The
         * caller writes an entry-relative offset into a register pair
         * and RET.REL.NODEC adds it to the encoded function base. */
        int64_t disp = sextract64(branch_address(x, y), 0, 58);
        uint64_t base = s->pc + 16 + disp;
        if (op == OP_BRXU) {
            base += upair(w, a);
        }
        if (op == OP_BRA_NOT0 && !s->warp_id) {
            return true;
        }
        if (op == OP_BRAU_ANY && !upred(w, a)) {
            return true;
        }
        if (op == OP_BRA_ANY || op == OP_BRAU_ANY) {
            mask = group;
        }
        if (op == OP_BRA || op == OP_BRAU) {
            mask &= pred(w, y >> 23);
            if (op == OP_BRAU && !upred(w, a)) {
                return true;
            }
        }
        if (!mask) {
            return true;
        }
        if (op != OP_RET && op != OP_BRX) {
            if (base & 15) {
                return unsupported(s);
            }
            if (base == s->pc && op != OP_CALL) {
                w->yielded |= mask;
            } else if (op == OP_BRA && (x & (UINT64_C(1) << 32)) &&
                       mask == group && base > s->pc) {
                /* BRA.U can move this entire path out of line while
                 * it owns a BSSY register. Keep issuing it ahead of
                 * siblings that reuse the register at a lower PC. */
                w->yielded |= w->live & ~group;
            }
            set_pc(w, mask, base);
            return true;
        }
        split_pc(w);
        FOR_LANES(i, mask) {
            uint64_t target = base + pair(w, a, i);
            if (target & 15) {
                return unsupported(s);
            }
            w->lane_pc[i] = target;
        }
        return true;
    }
    case OP_JMXU: {
        uint64_t target = upair(w, a);
        if (target & 15) {
            return unsupported(s);
        }
        set_pc(w, mask, target);
        return true;
    }
    case OP_MASK_GET:
        broadcast(w, dst, mask, a == 0x18 ? ~w->live : group);
        return true;
    case OP_MASK_SET:
        /* The device runtime restores the whole active set in its
         * entry prologue. Do not invent a PC for a reactivated lane. */
        return reg(w, insn->b, ctz32(mask)) == group || unsupported(s);
    case OP_JOIN_SAVE:
        broadcast(w, dst, mask, w->join[a]);
        w->join[a] = 0;
        return true;
    case OP_JOIN_RESTORE:
        w->join[a] = reg(w, insn->b, ctz32(mask));
        return true;
    case OP_BREAK:
        w->join[id] &= ~(mask & pred(w, y >> 23));
        return true;
    case OP_BSSY:
        if (w->join[id] & w->live) {
            return unsupported(s);
        }
        w->join[id] = mask;
        return true;
    case OP_BSYNC:
        if (!w->join[id]) {
            return unsupported(s);
        }
        w->sync_wait |= mask;
        w->arrived[id] |= mask;
        return true;
    case OP_WARPSYNC_C:
    case OP_WARPSYNC:
        if (op == OP_WARPSYNC_C && (y & (1u << 21))) {
            FOR_LANES(i, mask) {
                if (!(reg(w, a, i) & (1u << i))) {
                    return fault(s, AEMU_ACCEL_DEVICE_ERROR, i, s->pc);
                }
            }
        }
        if (mask == w->live) {
            return true;
        }
        FOR_LANES(i, mask) {
            w->warp_target[i] = op == OP_WARPSYNC ? w->live : reg(w, a, i);
        }
        w->warp_wait |= mask;
        return true;
    case OP_B2R: {
        uint32_t result = 0;
        FOR_LANES(i, mask) {
            put(w, dst, i, w->barrier_result[i]);
            result |= (uint32_t)(w->barrier_result[i] != 0) << i;
        }
        set_pred(w, pd, mask, result);
        return true;
    }
    case OP_CGA_ARV:
        if (w->arrived_cluster) {
            return unsupported(s);
        }
        w->arrived_cluster = true;
        w->phase = b200_cta(s, 0)->phase + 1;
        if (++b200_cta(s, 0)->arrivals == s->grid.shape.ctas * s->grid.shape.warps) {
            b200_cta(s, 0)->phase++;
            b200_cta(s, 0)->arrivals = 0;
            for (unsigned i = 0; i < s->grid.shape.ctas; i++) {
                CTA* cta = b200_cta(s, i);
                for (unsigned j = 0; j < s->grid.shape.warps; j++) {
                    Warp* other = &cta->warp[j];
                    if (other->cluster_wait) {
                        cta->runnable |= 1u << j;
                        other->cluster_wait = 0;
                    }
                    other->arrived_cluster = false;
                }
            }
        }
        return true;
    case OP_CGA_WAIT:
        if (w->phase > b200_cta(s, 0)->phase) {
            w->cluster_wait |= mask;
        }
        return true;
    case OP_WORKID:
        return a < 254 ? b200_cancel_cluster(s, uniform(w, a), uniform(w, a + 1),
                                             y & (1u << 8))
                       : unsupported(s);
    case OP_TMA_LOAD:
    case OP_TMA_STORE:
        return b200_transfer_tile(s, w, mask, op == OP_TMA_STORE);
    case OP_BULK_COMMIT:
        b200_bulk_commit(s, mask);
        return true;
    case OP_STAS: {
        unsigned bytes = access_width(extract64(y, 9, 3));
        unsigned src = extract64(x, 32, 8);
        if (a >= 254 || src + bytes / 4 > 256) {
            return unsupported(s);
        }
        FOR_LANES(i, mask) {
            uint32_t addr = reg(w, a, i) + sextract64(x, 40, 24);
            uint8_t* p = b200_shared(s, addr, bytes);
            if (!p) {
                return false;
            }
            for (unsigned j = 0; j < bytes / 4; j++) {
                stl_le_p(p + j * 4, reg(w, src + j, i));
            }
            if (!b200_arrive(s, reg(w, a + 1, i), 0, -(int)bytes)) {
                return false;
            }
        }
        return true;
    }
    case OP_BAR:
    case OP_BAR_ARV:
    case OP_BAR_AND:
    case OP_BAR_OR:
    case OP_BAR_POPC:
        return named_barrier(s, w, mask, insn);
    case OP_LDCU:
        return b200_constant(s, w, mask, true);
    case OP_MOVM:
    case OP_LDSM:
    case OP_STSM:
        return mask == UINT32_MAX ? b200_matrix_transfer(s, w, insn) : unsupported(s);
    case OP_FCHK:
        /* Conservatively request the compiler's correctly rounded division
         * path. No hardware estimate of the reciprocal error is available. */
        set_pred(w, pd, mask, mask);
        return true;
    case OP_QSPC_SHARED: {
        uint32_t result = 0;
        if (a == 254) {
            return unsupported(s);
        }
        FOR_LANES(i, mask) {
            if (b200_in_shared_window(s, pair(w, a, i) + sextract64(x, 32, 32))) {
                result |= 1u << i;
            }
        }
        set_pred(w, pd, mask, result);
        return true;
    }
    case OP_TLD:
    case OP_TEX:
        return b200_texture(s, w, mask, op == OP_TLD);
    case OP_SULD:
    case OP_SUST:
        return b200_surface(s, w, mask, op == OP_SUST);
    case OP_LDGSTS:
        return b200_copy_shared(s, w, mask);
    case OP_LOAD:
    case OP_STORE:
    case OP_LDL:
    case OP_STL:
        return b200_memory(s, w, mask, op);
    case OP_ATOMS_INC:
    case OP_CAS_GENERIC:
    case OP_ATOM_GENERIC:
    case OP_ATOM_FP_GENERIC:
    case OP_ATOMS:
    case OP_ATOMG:
    case OP_REDG:
    case OP_ATOM_FP:
    case OP_RED_FP:
    case OP_CAS:
    case OP_CAS_SHARED:
    case OP_CAS_SPIN:
    case OP_UREDGR:
        return b200_atomic_op(s, w, mask, insn);
    case OP_DADD:
    case OP_DMUL:
    case OP_DFMA:
    case OP_DSETP:
        return b200_fp64_op(s, w, mask, insn);
    case OP_I2F:
    case OP_F2I:
    case OP_F2F:
    case OP_FRND:
        return b200_convert(s, w, mask, insn);
    case OP_MATCH: {
        /* A result may alias either half of a 64-bit key. */
        bool wide = y & 0x200, any = y & 0x8000;
        uint64_t keys[LANES];
        FOR_LANES(i, mask) {
            keys[i] = wide ? pair(w, a, i) : reg(w, a, i);
        }
        uint32_t remaining = mask;
        while (remaining) {
            uint64_t key = keys[ctz32(remaining)];
            uint32_t equal = 0;
            FOR_LANES(j, remaining) {
                if (keys[j] == key) {
                    equal |= 1u << j;
                }
            }
            if (!any) {
                uint32_t result = equal == mask ? mask : 0;
                set_pred(w, pd, mask, result);
                broadcast(w, dst, mask, result);
                break;
            }
            broadcast(w, dst, equal, equal);
            remaining &= ~equal;
        }
        return true;
    }
    case OP_SHFL:
        return shuffle(w, mask, insn);
    case OP_ELECT: {
        uint32_t voters = pred(w, y >> 23) & mask;
        uint32_t elected = voters & -voters;
        put_u(w, dst, ctz32(voters));
        set_pred(w, pd, mask, elected);
        return true;
    }
    case OP_VOTE:
    case OP_VOTEU: {
        uint32_t votes = pred(w, y >> 23) & mask;
        unsigned mode = extract64(y, 8, 2);
        bool all = votes == mask, any = votes != 0;
        bool pass = mode == 0 ? all : mode == 1 ? any
                                                : all || !any;
        if (op == OP_VOTEU) {
            set_upred(w, pd, pass);
            put_u(w, dst, votes);
        } else {
            set_pred(w, pd, mask, pass ? mask : 0);
            broadcast(w, dst, mask, votes);
        }
        return true;
    }
    case OP_PLOP3: {
        uint8_t table = ((y >> 5) & 0xf8) | (y & 7);
        uint32_t a = pred(w, y >> 23), b = pred(w, y >> 13);
        uint32_t c = y & 8 ? -(uint32_t)upred(w, y >> 4) : pred(w, y >> 4);
        set_pred(w, pd, mask, lop3(a, b, c, table));
        set_pred(w, extract64(y, 20, 3), mask, lop3(a, b, c, dst));
        return true;
    }
    case OP_FREDUCE: {
        /* The reduction includes the active lanes only. Preserve the
         * signed-zero ordering and canonicalize all-NaN groups. */
        float32 total = 0x7fffffff;
        int flags = y & 0x8000 ? float_minmax_ismin : 0;
        FOR_LANES(i, mask) {
            float32 value = reg(w, a, i);
            if (float32_is_any_nan(value)) {
                if (y & 0x2000) {
                    total = 0x7fffffff;
                    break;
                }
                continue;
            }
            if (y & 0x4000) {
                value = float32_abs(value);
            }
            total = float32_is_any_nan(total) ? value : float32_minmax(total, value, &s->fp, flags);
        }
        put_u(w, dst, total);
        return true;
    }
    case OP_MINMAX:
    case OP_REDUCE: {
        uint32_t total = reg(w, a, ctz32(mask));
        FOR_LANES(i, mask & (mask - 1)) {
            uint32_t v = reg(w, a, i);
            if (op == OP_MINMAX) {
                total = minmax(total, v, y & 0x200, !(y & 0x8000));
            } else {
                switch (extract64(y, 14, 2)) {
                case 0:
                    total &= v;
                    break;
                case 1:
                    total |= v;
                    break;
                case 2:
                    total ^= v;
                    break;
                case 3:
                    total += v;
                    break;
                }
            }
        }
        put_u(w, dst, total);
        return true;
    }
    case OP_R2UR: {
        uint32_t value = reg(w, a, ctz32(mask));
        if (pd != 7) {
            uint32_t different = y & (1u << 20) ? w->pred[pd] : 0;
            FOR_LANES(i, mask) {
                different |= (uint32_t)(reg(w, a, i) != value) << i;
            }
            set_pred(w, pd, mask, different);
        }
        put_u(w, dst, value);
        return true;
    }
    case OP_COPY_ARRIVE:
    case OP_ARRIVE:
    case OP_MBINIT:
    case OP_MBWAIT:
    case OP_COMMIT:
    case OP_COMMIT2:
        return barrier_memory(s, w, mask, insn);
    case OP_TMALLOC:
    case OP_TMFREE:
    case OP_LDTM:
    case OP_STTM:
        return tmem(s, w, mask, insn);
    case OP_TMCOPY:
    case OP_TMSHIFT:
        return b200_tensor_copy(s, w, op == OP_TMSHIFT);
    case OP_DMMA:
        return mask == UINT32_MAX ? b200_dmma(s, w) : unsupported(s);
    case OP_IMMA:
        return mask == UINT32_MAX ? b200_imma(s, w) : unsupported(s);
    case OP_HMMA:
    case OP_HMMA_BF:
    case OP_HMMA_TF:
        return mask == UINT32_MAX ? b200_hmma(s, w) : unsupported(s);
    default:
        return b200_scalar(s, w, mask, insn);
    }
}

static inline void next_cta(GridProgress* cursor) {
    cursor->next_warp = 0;
    if (++cursor->next_cta == cursor->resident_count) {
        cursor->next_cta = 0;
    }
}

/* A CTA keeps a bit for each warp that might issue. Clear it lazily
 * when all lanes are blocked. Only named and cluster barriers can
 * wake another warp. Reconvergence within a warp needs no wakeup. */
static uint32_t select_warp(B200* s) {
    GridProgress* cursor = &s->progress;
    /* The first CTA may need a second visit for warps before the cursor. */
    for (unsigned pass = 0; pass <= cursor->resident_count; pass++) {
        CTA* cta = s->resident[cursor->next_cta];
        uint32_t candidates = cta->runnable & (UINT32_MAX << cursor->next_warp);
        while (candidates) {
            unsigned id = ctz32(candidates);
            Warp* w = &cta->warp[id];
            uint32_t ready = w->live & ~(w->sync_wait | w->blocked | w->cluster_wait | w->warp_wait);
            if (!ready) {
                cta->runnable &= ~(1u << id);
                candidates &= candidates - 1;
                continue;
            }
            s->cta = cta;
            s->warp_id = id;
            cursor->next_warp = id + 1;
            if (cursor->next_warp == s->grid.shape.warps) {
                next_cta(cursor);
            }
            return ready;
        }
        next_cta(cursor);
    }
    return 0;
}

bool b200_issue(B200* s, unsigned* budget) {
    GridProgress* cursor = &s->progress;
    uint32_t ready = select_warp(s);
    if (!ready) {
        return fault(s, AEMU_ACCEL_DEVICE_ERROR, cursor->live, s->pc);
    }
    Warp* w = &s->cta->warp[s->warp_id];
    uint64_t pc;
    uint32_t group = issue_group(w, ready, &pc);
    s->pc = pc;
    if (s->grid.code_size && pc == B200_ASSERT_TRAP) {
        return fault(s, AEMU_ACCEL_DEVICE_ERROR, 0, pc);
    }
    if (s->grid.code_size && pc - s->grid.entry >= s->grid.code_size) {
        return fault(s, AEMU_ACCEL_BAD_INSN, 0, pc);
    }
    uint8_t* p = b200_translate(s, &s->vm.fetch, pc, 16, DMA_READ);
    if (!p) {
        cursor->next_cta = s->cta->slot;
        cursor->next_warp = s->warp_id;
        s->lo = s->hi = 0;
        return false;
    }
    s->lo = ldq_le_p(p);
    s->hi = ldq_le_p(p + 8);
    const SassInsn* insn = decode_instruction(s);
    if (!insn) {
        return fault(s, AEMU_ACCEL_BAD_INSN, s->lo, pc);
    }
    /* Order bulk transfers, fences and cluster teardown. Independent
     * instructions, in particular arrive.expect_tx, may overlap a load. */
    uint32_t mask = issue_mask(w, group, insn);
    if (mask && s->tiles.count) {
        bool full = s->tiles.count == ARRAY_SIZE(s->tiles.entries);
        /* LDGSTS completes at issue. Bulk reads and writes retire in
         * the same DMA slice, so both wait forms use the group count. */
        if (insn->op == OP_DEPBAR && b200_bulk_pending(s, mask, extract64(insn->lo, 38, 6))) {
            return true;
        }
        if (insn->op == OP_FENCE || insn->op == OP_EXIT ||
            (full && (insn->op == OP_TMA_LOAD || insn->op == OP_TMA_STORE))) {
            return true;
        }
    }
    set_pc(w, group, pc + 16);
    SassOp op = insn->op;
    bool ok = true;
    if (mask && tensor[op]) {
        /* Yield after one dense tile, regardless of remaining budget. */
        *budget = 0;
        ok = b200_tensor(s, w, tensor[op]);
    } else if (mask) {
        ok = execute(s, w, group, mask, insn);
    }
    if (!ok) {
        if (s->vm.retry_access) {
            set_pc(w, group, pc);
            cursor->next_cta = s->cta->slot;
            cursor->next_warp = s->warp_id;
        }
        return false;
    }
#ifdef CONFIG_STAT
    s->profile.ops[op]++;
    s->profile.issued++;
    s->profile.split += group != ready;
#endif
    if (w->warp_wait && (op == OP_WARPSYNC || op == OP_WARPSYNC_C || op == OP_EXIT)) {
        release_warp(w);
    }
    if (w->sync_wait) {
        for (unsigned j = 0; j < BARRIERS; j++) {
            if (w->arrived[j] && !(w->join[j] & w->live & ~w->arrived[j])) {
                w->sync_wait &= ~w->arrived[j];
                w->join[j] = w->arrived[j] = 0;
            }
        }
    }
    return true;
}
