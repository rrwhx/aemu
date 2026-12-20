/* GFX9 packet sizes include the header. SGPR loads, ring fetches and
 * both copy engines all use the same VM translation and access checks. */
static bool reject(MIQueue *q, uint32_t header)
{
    return fault(q, AEMU_ACCEL_BAD_COMMAND, header, stream_address(q, 0));
}

static bool packet_size(MIQueue *q, uint32_t header, uint64_t words)
{
    if (!words || words > available(q) / 4) {
        return reject(q, header);
    }
    q->packet_bytes = words * 4;
    return true;
}

static bool write_memory(MIQueue *q, uint64_t addr, uint64_t value, unsigned bytes)
{
    if (addr & (bytes - 1)) {
        return fault(q, AEMU_ACCEL_DMA_ERROR, MI_WRITE, addr);
    }
    uint8_t *p = map(q, addr, bytes, MI_WRITE);
    if (p) {
        stn_le_p(p, bytes, value);
    }
    return p != NULL;
}

static bool transfer(MIQueue *q)
{
    MITransfer *t = &q->move;
    uint32_t n = MIN(t->left, PAGE_BYTES);
    if (t->kind == INLINE_WRITE) {
        uint32_t data[64];
        n = MIN(n, sizeof(data));
        if (!read_words(q, t->header + t->done, data, n / 4)) {
            return false;
        }
        for (unsigned i = 0; i < n; i += 4) {
            if (!write_memory(q, t->dst + t->done + i, data[i / 4], 4)) {
                return false;
            }
        }
    } else {
        uint32_t at = t->backwards ? t->left - 1 : t->done;
        unsigned limit = (t->dst + at) & (PAGE_BYTES - 1);
        n = MIN(n, t->backwards ? limit + 1 : PAGE_BYTES - limit);
        if (t->kind == LINEAR_COPY) {
            limit = (t->src + at) & (PAGE_BYTES - 1);
            n = MIN(n, t->backwards ? limit + 1 : PAGE_BYTES - limit);
        }
        at = t->backwards ? t->left - n : t->done;
        uint8_t *dst = map(q, t->dst + at, n, MI_WRITE);
        if (!dst) {
            return false;
        }
        if (t->kind == LINEAR_COPY) {
            uint8_t *src = map(q, t->src + at, n, MI_READ);
            if (!src) {
                return false;
            }
            memmove(dst, src, n);
        } else if (t->kind == PTE_FILL) {
            for (unsigned i = 0; i < n; i += 8) {
                stq_le_p(dst + i, t->value | (t->src + t->stride * ((i + at) / 8)));
            }
        } else {
            for (unsigned i = 0; i < n; i++) {
                dst[i] = t->value >> (8 * ((i + at) & 3));
            }
        }
    }
    t->done += n;
    t->left -= n;
    return t->left || end_packet(q);
}

static bool start_move(MIQueue *q, MITransfer t)
{
    if (!t.left || t.left - 1 > UINT64_MAX - t.dst ||
        (t.kind == LINEAR_COPY && t.left - 1 > UINT64_MAX - t.src) ||
        (t.kind == PTE_FILL && (t.dst & 7))) {
        return fault(q, AEMU_ACCEL_DMA_ERROR, t.left, t.dst);
    }
    t.backwards = t.kind == LINEAR_COPY && t.dst > t.src && t.dst - t.src < t.left;
    q->move = t;
    return transfer(q);
}

static bool wait_for(MIQueue *q, bool memory, unsigned func, uint64_t addr,
                     uint32_t reference, uint32_t mask)
{
    uint8_t *p = memory ? map(q, addr & ~UINT64_C(3), 4, MI_READ) : NULL;
    if (memory && !p) {
        return false;
    }
    uint32_t value = (memory ? (uint32_t)ldl_le_p(p) : mmio_read(q->gpu, addr)) & mask;
    reference &= mask;
    bool ready;
    switch (func) {
    case 0: ready = true; break;
    case 1: ready = value < reference; break;
    case 2: ready = value <= reference; break;
    case 3: ready = value == reference; break;
    case 4: ready = value != reference; break;
    case 5: ready = value >= reference; break;
    case 6: ready = value > reference; break;
    default: return reject(q, func);
    }
    return !ready || end_packet(q);
}

/* SDMA v4.4.2 packet layouts from Linux sdma_v4_4_2.c. COPY, WRITE and
 * CONST_FILL encode count minus one. INDIRECT sizes are dword counts. */
static bool sdma(MIQueue *q)
{
    uint32_t d[10];
    if (!read_words(q, 0, d, 1)) {
        return false;
    }
    uint32_t h = d[0];
    unsigned op = h & 255, sub = (h >> 8) & 255;
    static const uint8_t lengths[] = {
        [0] = 1, [1] = 7, [2] = 4, [4] = 6, [5] = 4, [6] = 2,
        [8] = 6, [10] = 8, [11] = 5, [12] = 10, [13] = 3, [14] = 3,
    };
    if (op >= ARRAY_SIZE(lengths) || !lengths[op] || (sub && op != 13)) {
        return reject(q, h);
    }
    if (!packet_size(q, h, lengths[op]) || !read_words(q, 4, d + 1, lengths[op] - 1)) {
        return false;
    }
    switch (op) {
    case 0: /* NOP */
        if (!packet_size(q, h, 1 + extract32(h, 16, 14))) {
            return false;
        }
        break;
    case 1: /* COPY_LINEAR */
        if (d[2] & 0x03030000) { /* endian swapping */
            return reject(q, h);
        }
        return start_move(q, (MITransfer){
            .kind = LINEAR_COPY, .src = mi_pair(d[3], d[4]), .dst = mi_pair(d[5], d[6]),
            .left = extract32(d[1], 0, 30) + 1,
        });
    case 2: { /* WRITE_LINEAR */
        unsigned count = extract32(d[3], 0, 20) + 1;
        if (!packet_size(q, h, 4 + count)) {
            return false;
        }
        return start_move(q, (MITransfer){
            .kind = INLINE_WRITE, .dst = mi_pair(d[1], d[2]), .header = 16, .left = 4 * count,
        });
    }
    case 4: /* INDIRECT */
        return indirect(q, mi_pair(d[1], d[2]), d[3], extract32(h, 16, 4));
    case 5: /* FENCE */
        if (!write_memory(q, mi_pair(d[1], d[2]), d[3], 4)) {
            return false;
        }
        break;
    case 6: /* TRAP */
        if (!interrupt_vector(q, 224, d[1] & 0xfffffff)) {
            return false;
        }
        break;
    case 8: /* POLL_REGMEM */
        if (!(h & (1u << 26))) {
            return wait_for(q, h >> 31, extract32(h, 28, 3), mi_pair(d[1], d[2]), d[3], d[4]);
        }
        break; /* HDP is coherent */
    case 10: { /* ATOMIC, including ROCr's 64-bit signal decrement */
        unsigned op = h >> 25;
        unsigned bytes = (op & 32) ? 8 : 4;
        uint64_t addr = mi_pair(d[1], d[2]);
        if ((h & (1u << 16)) || (addr & (bytes - 1))) {
            return reject(q, h);
        }
        uint8_t *p = map(q, addr, bytes, MI_READ | MI_WRITE);
        if (!p || !mi300x_sdma_atomic(p, op, mi_pair(d[3], d[4]), mi_pair(d[5], d[6]))) {
            return p ? reject(q, h) : false;
        }
        break;
    }
    case 11: /* CONST_FILL */
        return start_move(q, (MITransfer){
            .kind = CONSTANT_FILL, .dst = mi_pair(d[1], d[2]), .value = d[3],
            .left = extract32(d[4], 0, 30) + 1,
        });
    case 12: /* PTEPDE */
        if (d[9] >= (1u << 26)) {
            return reject(q, h);
        }
        return start_move(q, (MITransfer){
            .kind = PTE_FILL, .dst = mi_pair(d[1], d[2]), .value = mi_pair(d[3], d[4]),
            .src = mi_pair(d[5], d[6]), .stride = mi_pair(d[7], d[8]), .left = (d[9] + 1) * 8,
        });
    case 13: /* TIMESTAMP */
        if (sub != 1 && sub != 2) {
            return reject(q, h);
        }
        if (!write_memory(q, mi_pair(d[1], d[2]), machine_clock_read(q->gpu->parent.parent_obj.machine), 8)) {
            return false;
        }
        break;
    case 14: /* SRBM_WRITE */
        if ((h >> 28) != 15 || d[1] >= AEMU_MI_BAR5_SIZE / 4 ||
            !packet_register_write(q, d[1] * 4, d[2])) {
            return reject(q, h);
        }
        break;
    default:
        return reject(q, h);
    }
    return end_packet(q);
}

static bool pm4_launch(MIQueue *q, const uint32_t dims[3], uint32_t control)
{
    MIProgram p = {
        .entry = mi_pair(q->sh[12], q->sh[13]) << 8,
        .rsrc1 = q->sh[0x12], .rsrc2 = q->sh[0x13],
    };
    if (!(control & 1)) {
        return end_packet(q);
    }
    for (unsigned i = 0; i < 3; i++) {
        p.origin[i] = control & 4 ? 0 : q->sh[4 + i];
        p.group[i] = q->sh[7 + i] & 0xffff;
        uint64_t grid = dims[i];
        if (!(control & 0x20)) { /* USE_THREAD_DIMENSIONS */
            grid *= p.group[i];
        }
        if (grid > UINT32_MAX) {
            return reject(q, control);
        }
        p.grid[i] = grid;
    }
    memcpy(p.user, q->sh + 0x40, sizeof(p.user));
    return dispatch(q, stream_address(q, 0), &p);
}

#include "queues.c.inc"

/* PM4 packets are consumed in issue order. The compute engine returns
 * before a subsequent release or fence can become observable. */
static bool pm4(MIQueue *q)
{
    uint32_t d[8] = {0};
    if (!read_words(q, 0, d, 1)) {
        return false;
    }
    uint32_t h = d[0];
    if ((h >> 30) == 2 || h == 0xffff1000u) { /* single-dword NOP */
        q->packet_bytes = 4;
        return end_packet(q);
    }
    unsigned n = extract32(h, 16, 14) + 2;
    if ((h >> 30) != 3 || !packet_size(q, h, n)) {
        return reject(q, h);
    }
    if (!read_words(q, 4, d + 1, MIN(n, 8u) - 1)) {
        return false;
    }
    switch ((h >> 8) & 255) {
    case 0xa0 ... 0xa5:
        return manage_queues(q, d, n);
    case 0x79: { /* SET_UCONFIG_REG */
        unsigned offset = (d[1] & 0xffff) - (SCRATCH / 4 - 0xc000);
        if (n < 3 || offset >= SCRATCH_COUNT || n - 2 > SCRATCH_COUNT - offset) {
            return reject(q, h);
        }
        return read_words(q, 8, q->gpu->scratch + offset, n - 2) && end_packet(q);
    }
    case 0x10: /* NOP */
    case 0x42: /* PFP_SYNC_ME */
    case 0x58: /* ACQUIRE_MEM */
    case 0x98: /* INVALIDATE_TLBS */
        break;
    case 0x15: /* DISPATCH_DIRECT */
        return n == 5 ? pm4_launch(q, d + 1, d[4]) : reject(q, h);
    case 0x16: { /* DISPATCH_INDIRECT, MEC format */
        if (n != 4 || (d[1] & 3)) {
            return reject(q, h);
        }
        uint64_t address = mi_pair(d[1], d[2]);
        uint32_t dims[3];
        for (unsigned i = 0; i < 3; i++) {
            uint8_t *p = map(q, address + i * 4, 4, MI_READ);
            if (!p) {
                return false;
            }
            dims[i] = ldl_le_p(p);
        }
        return pm4_launch(q, dims, d[3]);
    }
    case 0x33: case 0x3f: /* INDIRECT_BUFFER */
        return n == 4 ? indirect(q, mi_pair(d[1], d[2]), d[3] & 0xfffff, extract32(d[3], 24, 4))
                      : reject(q, h);
    case 0x37: { /* WRITE_DATA */
        unsigned dst = extract32(d[1], 8, 4);
        if (n < 5 || (n > 5 && (d[1] & (1u << 16)))) {
            return reject(q, h);
        }
        if (dst == 2 || dst == 5) {
            return start_move(q, (MITransfer){
                .kind = INLINE_WRITE, .dst = mi_pair(d[2], d[3]), .left = (n - 4) * 4, .header = 16,
            });
        }
        if (dst || n != 5 || d[2] >= AEMU_MI_BAR5_SIZE / 4 ||
            !packet_register_write(q, d[2] * 4, d[4])) {
            return reject(q, h);
        }
        break;
    }
    case 0x3c: /* WAIT_REG_MEM */
        if (n != 7) {
            return reject(q, h);
        }
        if (!(d[1] & 0x10) && extract32(d[1], 6, 2) == 1) {
            /* WR_WAIT_WR_REG issues the write, then polls a second register. */
            if (d[2] >= AEMU_MI_BAR5_SIZE / 4 || d[3] >= AEMU_MI_BAR5_SIZE / 4 ||
                !packet_register_write(q, d[2] * 4, d[4])) {
                return reject(q, h);
            }
            return wait_for(q, false, d[1] & 7, d[3] * 4, d[4], d[5]);
        }
        return wait_for(q, d[1] & 0x10, d[1] & 7,
                        (d[1] & 0x10) ? mi_pair(d[2], d[3]) : (uint64_t)d[2] << 2,
                        d[4], d[5]);
    case 0x49: { /* RELEASE_MEM */
        unsigned data = d[2] >> 29;
        if (n != 8 || data > 3) {
            return reject(q, h);
        }
        if (data) {
            uint64_t value = data == 3 ? machine_clock_read(q->gpu->parent.parent_obj.machine)
                                       : mi_pair(d[5], d[6]);
            if (!write_memory(q, mi_pair(d[3], d[4]), value, data == 1 ? 4 : 8)) {
                return false;
            }
        }
        if (extract32(d[2], 24, 3) && !interrupt_vector(q, 181, d[7])) {
            return false;
        }
        break;
    }
    case 0x50: { /* DMA_DATA */
        unsigned src = extract32(d[1], 29, 2);
        unsigned dst = extract32(d[1], 20, 2);
        if (n != 7 || src == 1 || dst == 1 || dst == 2 || (d[6] & 0x3c000000)) {
            return reject(q, h);
        }
        return start_move(q, (MITransfer){
            .kind = src == 2 ? CONSTANT_FILL : LINEAR_COPY,
            .src = mi_pair(d[2], d[3]), .dst = mi_pair(d[4], d[5]), .value = d[2],
            .left = d[6] & 0x03ffffff,
        });
    }
    case 0x76: /* SET_SH_REG */
    case 0x9b: { /* SET_SH_REG_INDEX */
        /* SET_SH_REG addresses are relative to dword 0x2c00. */
        unsigned offset = (d[1] & 0xffff) - (COMPUTE / 4 - 0x2c00);
        if (n < 3 || offset >= COMPUTE_REGS || n - 2 > COMPUTE_REGS - offset) {
            return reject(q, h);
        }
        return read_words(q, 8, q->sh + offset, n - 2) && end_packet(q);
    }
    default:
        return reject(q, h);
    }
    return end_packet(q);
}
