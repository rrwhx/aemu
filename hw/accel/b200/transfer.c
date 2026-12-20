/* SM100 asynchronous transfers. Descriptors are snapshotted at issue.
 * A resumable transfer never retains a mapped pointer across slices. */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "internal.h"
#include "tensor-map.h"

/* Both linear and tensor copies use the same queue, MMU fault cursor
 * and completion protocol. No page translation survives a scheduler slice. */
static bool enqueue(B200* s, Warp* w, uint32_t mask, TensorCopy* t) {
    unsigned rank = t->smem >> 24;
    if ((t->smem & 15) || (!t->multicast && rank >= s->grid.shape.ctas)) {
        return fault(s, AEMU_ACCEL_DEVICE_ERROR, t->total, t->smem);
    }
    t->targets = t->multicast ? uniform(w, s->hi) >> 16 : 1u << rank;
    if (t->targets >> s->grid.shape.ctas) {
        return unsupported(s);
    }
    t->smem &= 0xffffff;
    if (t->total > s->grid.shared_size || t->smem > s->grid.shared_size - t->total) {
        return fault(s, AEMU_ACCEL_DEVICE_ERROR, t->total, t->smem);
    }
    if (t->targets) {
        TensorQueue* q = &s->tiles;
        assert(q->count < ARRAY_SIZE(q->entries));
        t->pc = s->pc;
        t->lo = s->lo;
        t->hi = s->hi;
        t->warp = s->warp_id;
        t->slot = s->cta->slot;
        /* Loads complete through their mbarrier, independently of groups. */
        t->issuers = t->store ? mask : 0;
        q->entries[(q->head + q->count) % ARRAY_SIZE(q->entries)] = *t;
        q->count++;
    }
    return true;
}

static uint32_t bulk_issuers(const B200* s, const TensorCopy* t) {
    return t->slot == s->cta->slot && t->warp == s->warp_id ? t->issuers : 0;
}

/* A commit advances all older groups, even if the new group is empty.
 * Counting on the queued stores avoids retaining completed groups or
 * advancing a group twice when a DMA access is retried. */
void b200_bulk_commit(B200* s, uint32_t mask) {
    TensorQueue* q = &s->tiles;
    for (unsigned i = 0; i < q->count; i++) {
        TensorCopy* t = &q->entries[(q->head + i) % ARRAY_SIZE(q->entries)];
        FOR_LANES(j, mask & bulk_issuers(s, t)) {
            if (t->commits[j] < UINT8_MAX) {
                t->commits[j]++;
            }
        }
    }
}

bool b200_bulk_pending(const B200* s, uint32_t mask, unsigned keep) {
    const TensorQueue* q = &s->tiles;
    for (unsigned i = 0; i < q->count; i++) {
        const TensorCopy* t = &q->entries[(q->head + i) % ARRAY_SIZE(q->entries)];
        FOR_LANES(j, mask & bulk_issuers(s, t)) {
            if (t->commits[j] > keep) {
                return true;
            }
        }
    }
    return false;
}

/* UBLKRED type codes. For R580 tensor maps the element type is
 * this code plus two, with 0 and 1 reserved for byte and halfword data. */
enum {
    BULK_U32,
    BULK_S32,
    BULK_U64,
    BULK_S64,
    BULK_F16,
    BULK_F32,
    BULK_F32_FTZ,
    BULK_F64,
    BULK_BF16,
};

static bool reduction_valid(unsigned type, unsigned op) {
    switch (op) {
    case ADD:
        return type != BULK_S64;
    case MINIMUM:
    case MAXIMUM:
        return type <= BULK_S64 || type == BULK_F16 || type == BULK_BF16;
    case INC:
    case DEC:
        return type == BULK_U32;
    case AND:
    case OR:
    case XOR:
        return type <= BULK_S64;
    default:
        return false;
    }
}

static bool linear_transfer(B200* s, Warp* w, uint32_t mask, bool store, bool reduce) {
    unsigned a = extract64(s->lo, 24, 8), b = extract64(s->lo, 32, 8);
    unsigned reg = store ? a : b;
    unsigned type = extract64(s->hi, 17, 4);
    static const uint8_t sizes[] = {4, 4, 8, 8, 2, 4, 0, 8, 2};
    if (reg == 255 || type >= ARRAY_SIZE(sizes) || !sizes[type]) {
        return unsupported(s);
    }
    TensorCopy t = {
        .traversal = LINEAR,
        .store = store,
        .reduce = reduce,
        .base = upair(w, store ? b : a),
        .smem = uniform(w, reg),
        .barrier = store ? 0 : uniform(w, reg + 1),
        .bytes = reduce ? sizes[type] : 16,
        .type = type,
        .reduction = extract64(s->hi, 23, 3),
        .total = (uniform(w, s->hi) & 0xffff) * 16,
    };
    /* UBLKCP uses the upper half of the count register for either
     * the destination CTA set or a repeating per-byte store mask. */
    t.multicast = !store && (s->hi & (1u << 11));
    if (store && !reduce && (s->hi & (1u << 20))) {
        t.skip_bytes = ~(uniform(w, s->hi) >> 16);
    }
    if ((s->hi & 0x600) == 0x600) {
        /* The source is CTA-local. The destination and its transaction
         * barrier are separate cluster addresses in the second pair. */
        t.shared_source = true;
        uint32_t src = uniform(w, a);
        if ((src & 15) || (src >> 24) != s->cta->rank) {
            return fault(s, AEMU_ACCEL_DEVICE_ERROR, t.total, src);
        }
        if (!b200_shared(s, src, t.total)) {
            return false;
        }
        t.base = src & 0xffffff;
    } else if (t.base & 15) {
        return fault(s, AEMU_ACCEL_DEVICE_ERROR, t.total, t.base);
    }
    return enqueue(s, w, mask, &t);
}

enum { IM2COL_FULL = 1,
       IM2COL_W128,
       IM2COL_W };

/* IM2COL walks a spatial pixel box, adding the filter coordinates only
 * for the memory lookup. The channel count and pixel count are explicit. */
static bool image_box(B200* s, TensorCopy* t, const B200TensorMap* desc,
                      unsigned mode, uint32_t filter) {
    /* In width-only modes each corner is a single signed halfword.
     * H and D stay fixed when W wraps into the next image. */
    t->image.axes = mode == IM2COL_FULL ? t->dims - 2 : 1;
    t->image.halo_start = 0;
    unsigned bits = 16 / t->image.axes;
    memcpy(t->image.start, t->origin + 1, (t->dims - 1) * sizeof(t->origin[0]));
    uint32_t corners = ldl_le_p(desc->image.corners);
    for (unsigned i = 0; i < t->image.axes; i++) {
        t->image.lower[i] = sextract32(corners, i * bits, bits);
        t->image.upper[i] = (int64_t)t->bounds[i + 1] + sextract32(corners, 16 + i * bits, bits);
        t->image.filter[i] = extract32(filter, i * bits, bits);
        if (t->image.lower[i] >= t->image.upper[i]) {
            return unsupported(s);
        }
    }
    t->shape[0] = desc->image.channels + 1;
    t->total = t->bytes * t->shape[0];
    uint64_t pixels = (uint64_t)ldl_le_p(desc->image.pixels) + 1;
    if (mode == IM2COL_W || mode == IM2COL_W128) {
        unsigned halo = extract32(filter, 0, 9);
        t->image.filter[0] = extract32(filter, 11, 5);
        if (t->origin[1] >= t->image.upper[0] || (filter & 0x600)) {
            return unsupported(s);
        }
        if (mode == IM2COL_W128) {
            if (halo >= 32) {
                return unsupported(s);
            }
            t->image.halo_start = 128 * t->total;
            pixels = 128 + 4 * halo;
        } else {
            pixels += halo;
        }
    }
    if (pixels > s->grid.shared_size / t->total) {
        return unsupported(s);
    }
    t->total *= pixels;
    return true;
}

/* Decode the R580 cuTensorMapEncodeTiled and cuTensorMapEncodeIm2col
 * descriptor layouts into a transfer independent of its address space. */
bool b200_transfer_tile(B200* s, Warp* w, uint32_t mask, bool store) {
    unsigned code = s->lo & 0xfff;
    if (code == 0x3ba || code == 0x3bb) {
        return linear_transfer(s, w, mask, store, code == 0x3bb);
    }
    unsigned image = extract64(s->hi, 18, store ? 1 : 2);
    bool rows = s->hi & (store ? 1u << 19 : 1u << 20);
    unsigned reg = extract64(s->lo, 32, 8);
    unsigned dims = extract64(s->hi, 15, 3) + 1;
    unsigned coord = reg + (store ? 1 : 2);
    uint64_t map = upair(w, s->lo >> 24);
    if (dims > 5 || coord + (rows ? 5 : dims) > 255 || (map & 63)) {
        return unsupported(s);
    }
    B200TensorMap desc;
    const uint8_t* src = b200_translate(s, NULL, map, sizeof(desc), DMA_READ);
    if (!src) {
        return false;
    }
    memcpy(&desc, src, sizeof(desc));
    uint64_t base = ldq_le_p(desc.address);
    uint32_t config = ldl_le_p(desc.config);
    unsigned format = FIELD_EX32(config, TMAP, FORMAT);
    TensorUnit unit = b200_map_unit(format);
    unsigned interleave = FIELD_EX32(config, TMAP, INTERLEAVE);
    unsigned swz = FIELD_EX32(config, TMAP, SWIZZLE);
    unsigned layout = FIELD_EX32(config, TMAP, ATOM);
    unsigned atom = layout == 3 ? 64 : layout ? 32
                                              : 16;
    unsigned span = swz ? 16u << swz : 0;
    bool tf32 = FIELD_EX32(config, TMAP, TF32);
    bool padded = unit.payload != unit.shared;
    bool nan = FIELD_EX32(config, TMAP, NAN_FILL);
    if (!unit.shared || FIELD_EX32(config, TMAP, RANK) + 1 != dims ||
        (layout && span != 128) || (nan && (format < TMA_F16 || format >= TMA_U4)) ||
        interleave == 3 || (interleave && (dims < 3 || format >= TMA_U4)) ||
        (rows && dims != 2) || (image && (dims < 3 || format >= TMA_U4)) ||
        FIELD_EX32(config, TMAP, IMAGE) != (image != 0) ||
        (image > IM2COL_FULL && interleave) ||
        (tf32 && ((format != TMA_F32 && format != TMA_F32_FTZ) || store)) ||
        (padded && ((base & 31) || layout == 2 || (swz && swz != 3) || (layout == 3 && !store) ||
                    (store && format == TMA_U4_PAD)))) {
        return unsupported(s);
    }
    TensorCopy t = {
        .base = base,
        .dims = dims,
        .bytes = unit.shared,
        .total = unit.shared,
        .packed_bytes = padded ? unit.payload : 0,
        .span = span,
        .atom = atom,
        .flip = layout == 2,
        .store = store,
        .tf32 = tf32,
        .traversal = image ? IM2COL : rows ? ROWS
                                           : TILE,
        .reduce = code == 0x3b6,
        .ftz = format == TMA_F32_FTZ,
        .smem = uniform(w, reg),
        .barrier = store ? 0 : uniform(w, reg + 1),
        .multicast = !store && (s->hi & (1u << 11)),
        .paired = s->hi & (1u << 21),
    };
    if (nan) {
        /* Preserve the reserved FP16 value used by CUDA kernels. For
         * other widths use distinct quiet NaNs in the functional model. */
        switch (format) {
        case TMA_F16:
            t.fill = B200_OOB_F16;
            break;
        case TMA_BF16:
            t.fill = B200_OOB_BF16;
            break;
        case TMA_F64:
            t.fill = UINT64_C(0x7ff8000000000001);
            break;
        default:
            t.fill = 0x7fc00001;
            break;
        }
    }
    for (unsigned i = 0; i < dims; i++) {
        t.stride[i] = i ? b200_map_stride(&desc, i - 1) : unit.payload;
        t.bounds[i] = (uint64_t)ldl_le_p(desc.bounds[i]) + 1;
        t.step[i] = i || interleave ? extract32(lduw_le_p(desc.steps), 3 * i, 3) + 1 : 1;
        t.origin[i] = (int32_t)uniform(w, coord + i);
        if (image) {
            continue;
        }
        t.shape[i] = rows && i == 1 ? 4 : desc.box[i] / t.step[i] + 1;
        /* Tensor coordinates count elements. The transfer loop counts
         * whole units, stepping independently in global and shared memory. */
        if (!i && unit.elements > 1) {
            unsigned align = padded ? 128 : unit.elements;
            if ((padded && t.shape[0] != align) ||
                ((t.origin[0] | t.shape[0] | t.bounds[0]) & (align - 1))) {
                return unsupported(s);
            }
            t.origin[0] /= unit.elements;
            t.shape[0] /= unit.elements;
            t.bounds[0] /= unit.elements;
        } else if (padded && (t.stride[i] & 31)) {
            return unsupported(s);
        }
        if (t.shape[i] > s->grid.shared_size / t.total) {
            return unsupported(s);
        }
        t.total *= t.shape[i];
    }
    if (interleave) {
        /* NC/x...WCx: adjacent pixels are a slice apart. The descriptor
         * supplies strides for the spatial planes, channel group and N. */
        t.slice = (8u << interleave) / t.bytes;
        unsigned last = dims - 2;
        t.stride[0] = t.stride[last];
        for (unsigned i = last; i > 1; i--) {
            t.stride[i] = t.stride[i - 1];
        }
        t.stride[1] = t.slice * t.bytes;
    }
    if (image && !image_box(s, &t, &desc, image, store ? 0 : uniform(w, s->hi))) {
        return false;
    }
    if (rows) {
        for (unsigned i = 0; i < 4; i++) {
            t.rows[i] = uniform(w, coord + 1 + i);
        }
    }
    if (t.reduce) {
        t.type = format - TMA_U32;
        t.reduction = extract64(s->hi, 23, 3);
        if (format < TMA_U32 || format > TMA_BF16 || !reduction_valid(t.type, t.reduction)) {
            return unsupported(s);
        }
    }
    return enqueue(s, w, mask, &t);
}

/* PTX 8.7 figure 19. W128 appends four halo pixels per filter step
 * after the 128 main pixels. Each comes from the end of one 32-pixel
 * group. The first image can start to the left of the bounding box. */
static void halo_pixel(TensorCopy* t, unsigned tail) {
    unsigned pixel = 32 * (1 + tail % 4) + tail / 4;
    int64_t first = t->image.start[0], lower = t->image.lower[0];
    int64_t upper = t->image.upper[0], step = t->step[1];
    int64_t initial = DIV_ROUND_UP(upper - first, step);
    int64_t batch = t->image.start[t->dims - 2];
    if (pixel < initial) {
        t->origin[1] = first + pixel * step;
    } else {
        int64_t count = DIV_ROUND_UP(upper - lower, step);
        t->origin[1] = lower + (pixel - initial) % count * step;
        batch += 1 + (pixel - initial) / count;
    }
    t->origin[t->dims - 1] = batch;
}

/* Shared memory follows the physical traversal order. Interleaving
 * splits the channel dimension into the inner slice and the group
 * immediately inside the batch dimension. */
static void next_element(TensorCopy* t) {
    if (t->traversal == IM2COL) {
        if (++t->index[0] < t->shape[0]) {
            return;
        }
        t->index[0] = 0;
        unsigned next = t->offset + t->bytes;
        if (t->image.halo_start && next >= t->image.halo_start && next < t->total) {
            halo_pixel(t, (next - t->image.halo_start) / (t->shape[0] * t->bytes));
            return;
        }
        for (unsigned i = 1; i <= t->image.axes; i++) {
            t->origin[i] += t->step[i];
            if (t->origin[i] < t->image.upper[i - 1]) {
                return;
            }
            t->origin[i] = t->image.lower[i - 1];
        }
        t->origin[t->dims - 1]++;
        return;
    }
    unsigned first = 0;
    if (t->slice) {
        unsigned channel = ++t->index[0];
        if (channel < t->shape[0] && channel % t->slice) {
            return;
        }
        for (unsigned i = 1; i + 1 < t->dims; i++) {
            if (++t->index[i] < t->shape[i]) {
                t->index[0] = (channel - 1) & ~(t->slice - 1);
                return;
            }
            t->index[i] = 0;
        }
        if (channel < t->shape[0]) {
            return;
        }
        t->index[0] = 0;
        first = t->dims - 1;
    }
    for (unsigned i = first; i < t->dims; i++) {
        if (++t->index[i] < t->shape[i]) {
            break;
        }
        t->index[i] = 0;
    }
}

/* UBLKRED and UTMAREDG share element operations with atomic updates.
 * A fault occurs before any read-modify-write of the failing element. */
static void reduce_element(B200* s, const TensorCopy* t, uint8_t* dst, const uint8_t* src) {
    uint64_t a = ldn_le_p(dst, t->bytes), b = ldn_le_p(src, t->bytes), v;
    switch (t->type) {
    case BULK_U32:
    case BULK_S32:
        v = b200_reduce32(t->reduction, t->type == BULK_S32, a, b);
        break;
    case BULK_U64:
    case BULK_S64:
        v = b200_reduce64(t->reduction, t->type == BULK_S64, a, b);
        break;
    case BULK_F16:
    case BULK_BF16:
        v = b200_reduce_f16(t->reduction, t->type == BULK_BF16, a, b, &s->fp);
        break;
    case BULK_F32:
    case BULK_F32_FTZ:
        v = b200_add_f32(s, t->ftz, a, b);
        break;
    case BULK_F64:
        v = float64_add(a, b, &s->fp);
        break;
    default:
        g_assert_not_reached();
    }
    stn_le_p(dst, t->bytes, v);
}

/* PTX 8.7, sub-byte tensor transfers. Loads append padding after
 * a group of sixteen values. FP6 stores instead take the low six bits
 * of each shared byte. Map all words before writing any of them, since
 * a 12-byte group may cross a page boundary and require UVM replay. */
static bool padded_transfer(B200* s, const TensorCopy* t, uint64_t addr, uint8_t* shared) {
    uint8_t* words[3];
    DMAAccess access = t->store ? DMA_WRITE : DMA_READ;
    unsigned count = t->packed_bytes / 4;
    if (addr > UINT64_MAX - (t->packed_bytes - 1)) {
        return fault(s, AEMU_ACCEL_DMA_ERROR, t->packed_bytes, addr);
    }
    for (unsigned i = 0; i < count; i++) {
        words[i] = b200_global_ptr(s, addr + 4 * i, 4, access);
        if (!words[i]) {
            return false;
        }
    }
    if (t->store) {
        uint8_t packed[12];
        for (unsigned j = 0; j < 4; j++) {
            uint32_t bits = 0;
            for (unsigned k = 0; k < 4; k++) {
                bits |= (shared[4 * j + k] & 63) << (6 * k);
            }
            stw_le_p(packed + 3 * j, bits);
            packed[3 * j + 2] = bits >> 16;
        }
        for (unsigned i = 0; i < count; i++) {
            memcpy(words[i], packed + 4 * i, 4);
        }
    } else {
        for (unsigned i = 0; i < count; i++) {
            memcpy(shared + 4 * i, words[i], 4);
        }
        memset(shared + t->packed_bytes, 0, 16 - t->packed_bytes);
    }
    return true;
}

/* Batch only elements already covered by the first translation. Stop
 * at a row, mapping or swizzle boundary so the next fault still reports
 * the exact element. Keep the scheduler quantum and logical counts. */
static unsigned copy_span(const TensorCopy* t, const GpuMapping* range,
                          uint64_t addr, unsigned left) {
    uint64_t off = addr - range->base;
    if (off >= range->size || t->slice || t->flip) {
        return 1;
    }
    unsigned count = MIN(left, range->size - off) / t->bytes;
    if (t->traversal != LINEAR) {
        unsigned col = t->index[0];
        count = MIN(count, t->shape[0] - col);
        count = MIN(count, t->bounds[0] - (t->origin[0] + col));
    }
    if (t->span) {
        unsigned avail = t->atom - ((t->smem + t->offset) % t->atom);
        count = MIN(count, avail / t->bytes);
    }
    return MAX(count, 1u);
}

/* Advance a bounded slice alongside warp issue. When a page is absent
 * the cursor still points at the failing element. Replaying cannot
 * repeat an earlier store or signal a completed CTA twice. */
bool b200_advance_tile(B200* s) {
    TensorQueue* q = &s->tiles;
    TensorCopy* t = &q->entries[q->head];
    s->cta = s->resident[t->slot];
    unsigned rank = ctz32(t->targets);
    unsigned end = MIN(t->total, t->offset + 256);
    while (t->offset < end) {
        uint64_t address = t->base;
        if (t->traversal == LINEAR && __builtin_add_overflow(address, t->offset, &address)) {
            return fault(s, AEMU_ACCEL_DMA_ERROR, t->bytes, t->base);
        }
        bool inside = true;
        for (unsigned i = 0; i < t->dims; i++) {
            int64_t pos = (int64_t)t->origin[i] + t->index[i] * t->step[i];
            if (t->traversal == ROWS && i == 1) {
                pos = t->rows[t->index[1]];
            } else if (t->traversal == IM2COL && i && i <= t->image.axes) {
                pos += t->image.filter[i - 1];
            }
            if (pos < 0 || (uint64_t)pos >= t->bounds[i]) {
                inside = false;
                break;
            }
            if (!i && t->slice) {
                unsigned within = (pos % t->slice) * t->bytes;
                if (__builtin_add_overflow(address, within, &address)) {
                    return fault(s, AEMU_ACCEL_DMA_ERROR, t->bytes, t->base);
                }
                pos /= t->slice;
            }
            uint64_t delta;
            if (__builtin_mul_overflow((uint64_t)pos, t->stride[i], &delta) ||
                __builtin_add_overflow(address, delta, &address)) {
                return fault(s, AEMU_ACCEL_DMA_ERROR, t->bytes, t->base);
            }
        }
        unsigned offset = b200_swizzle(t->smem + t->offset, t->span, t->atom);
        if (t->flip && (offset & 128)) {
            offset ^= 8; /* Swap 8-byte halves on alternate 128-byte lines. */
        }
        uint8_t* shared = b200_shared(s, (rank << 24) | offset, t->bytes);
        if (!shared) {
            return false;
        }
        if (t->shared_source) {
            const uint8_t* src = s->cta->shared + address;
            if (t->reduce) {
                reduce_element(s, t, shared, src);
            } else {
                memmove(shared, src, t->bytes);
            }
        } else if (inside && t->packed_bytes) {
            if (!padded_transfer(s, t, address, shared)) {
                return false;
            }
        } else if (inside) {
            DMAAccess access = t->reduce ? DMA_RW : t->store ? DMA_WRITE
                                                             : DMA_READ;
            uint8_t* global = b200_global_ptr(s, address, t->bytes, access);
            if (!global) {
                return false;
            }
            if (t->reduce) {
                reduce_element(s, t, global, shared);
            } else if (t->skip_bytes) {
                /* Translate the whole chunk before writing any byte. */
                for (unsigned i = 0; i < 16; i++) {
                    if (!(t->skip_bytes & (1u << i))) {
                        global[i] = shared[i];
                    }
                }
            } else if (!t->store && (t->tf32 || t->ftz)) {
                uint32_t v = ldl_le_p(global);
                if (t->ftz && !(v & 0x7f800000)) {
                    v &= 0x80000000;
                }
                stl_le_p(shared, t->tf32 ? b200_tf32(v) : v);
            } else {
                unsigned left = MIN(end - t->offset, s->grid.shared_size - offset);
                unsigned count = copy_span(t, &s->vm.data[access], address, left);
                if (t->store) {
                    memcpy(global, shared, count * t->bytes);
                } else {
                    memcpy(shared, global, count * t->bytes);
                }
                if (count > 1) {
                    count_global(s, access, t->bytes, count - 1);
                    t->offset += (count - 1) * t->bytes;
                    if (t->traversal != LINEAR) {
                        t->index[0] += count - 1;
                    }
                }
            }
        } else if (!t->store && t->fill) {
            stn_le_p(shared, t->bytes, t->fill);
        } else if (!t->store) {
            memset(shared, 0, t->bytes);
        }
        next_element(t);
        t->offset += t->bytes;
    }
    if (t->offset == t->total) {
        uint32_t bar = t->barrier;
        if (t->multicast) {
            unsigned owner = t->paired ? (rank & ~1u) | (bar >> 24 & 1) : rank;
            bar = (owner << 24) | (bar & 0xffffff);
        }
        /* Count payload bytes, excluding any shared-memory padding. */
        unsigned credit = t->packed_bytes ? t->total / t->bytes * t->packed_bytes : t->total;
        if (!t->store && !b200_arrive(s, bar, 0, -(int32_t)credit)) {
            return false;
        }
        t->targets &= t->targets - 1;
        t->offset = 0;
        if (t->targets && t->traversal == IM2COL) {
            /* A multicast repeats the same spatial traversal per CTA.
             * A page replay, in contrast, keeps its current coordinates. */
            memcpy(t->origin + 1, t->image.start, (t->dims - 1) * sizeof(t->origin[0]));
        }
        if (!t->targets) {
            q->head = (q->head + 1) % ARRAY_SIZE(q->entries);
            q->count--;
        }
    }
    return true;
}
