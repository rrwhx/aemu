/* SM100 memory instructions. Finish translating participating lanes
 * before issuing writes or modifying any aliased operand. */
#include "qemu/osdep.h"
#include "sass.h"

/* Bank zero is snapshotted at launch. Other banks use GPU addresses.
 * Read the index before overwriting a possibly aliased destination. */
bool b200_constant(B200* s, Warp* w, uint32_t mask, bool u) {
    unsigned bank = extract64(s->lo, 54, 5), dst = extract64(s->lo, 16, 8);
    unsigned index = extract64(s->lo, 24, 8);
    unsigned disp = u ? extract64(s->lo, 37, 17) : extract64(s->lo, 38, 16);
    unsigned type = extract64(s->hi, 9, 3);
    unsigned size = access_width(type);
    if (bank >= MAX_CB || size > 16 || dst + (size + 3) / 4 > 255) {
        return unsupported(s);
    }
    ConstantBank* cb = &s->grid.bank[bank];
    bool direct = index == 255;
    /* The index may alias the destination. Keep it intact if a
     * different lane faults while accessing a non-resident bank. */
    const uint8_t* source[LANES];
    uint32_t readers = u || direct ? 1u : mask;
    FOR_LANES(i, readers) {
        unsigned offset = u ? disp + uniform(w, index) : (uint16_t)(disp + reg(w, index, i));
        if (offset > cb->size || size > cb->size - offset) {
            return fault(s, AEMU_ACCEL_DEVICE_ERROR, bank, offset);
        }
        source[i] = bank ? b200_translate(s, NULL, cb->address + offset, size, DMA_READ) : s->constants + offset;
        if (!source[i]) {
            return false;
        }
    }
    FOR_LANES(i, readers) {
        for (unsigned j = 0; j * 4 < size; j++) {
            uint32_t v = load_word(source[i] + j * 4, type);
            if (u) {
                put_u(w, dst + j, v);
            } else if (direct) {
                broadcast(w, dst + j, mask, v);
            } else {
                put(w, dst + j, i, v);
            }
        }
    }
    return true;
}

/* Local memory has a low region and a downward-growing stack at the
 * top of each thread's 24-bit address space. Allocate only on first use. */
uint8_t* b200_local_ptr(B200* s, unsigned lane, uint32_t addr, unsigned bytes) {
    Grid* g = &s->grid;
    CTA* cta = s->cta;
    unsigned stride = g->local_low + g->local_high;
    unsigned off = (addr + g->local_high) & (B200_LOCAL_WINDOW_SIZE - 1);
    if (stride > (512u << 10) || off > stride || bytes > stride - off) {
        fault(s, AEMU_ACCEL_DEVICE_ERROR, bytes, addr);
        return NULL;
    }
    size_t need = (size_t)g->shape.threads * stride;
    if (!cta->local) {
        cta->local = calloc(1, need);
        if (!cta->local) {
            fault(s, AEMU_ACCEL_NO_MEMORY, stride, addr);
            return NULL;
        }
    }
    return cta->local + (s->warp_id * LANES + lane) * stride + off;
}

/* A warp can gather single-register loads from one cached mapping.
 * Validate all offsets before touching a possibly aliased destination. */
static bool gather_scalar(Warp* w, const GpuMapping* range, uint64_t base,
                          unsigned a, unsigned r, bool u32, unsigned type) {
    unsigned size = access_width(type);
    if (range->size < size) {
        return false;
    }
    uint64_t offsets[LANES];
    for (unsigned i = 0; i < LANES; i++) {
        uint64_t addr = u32 ? reg(w, a, i) : pair(w, a, i);
        offsets[i] = base + addr - range->base;
        if (offsets[i] > range->size - size) {
            return false;
        }
    }
    for (unsigned i = 0; i < LANES; i++) {
        w->r[r][i] = load_word(range->host + offsets[i], type);
    }
    return true;
}

/* Both paths validate all addresses before writing any register or memory.
 * A contiguous warp has an implicit stride. Shared addresses are per lane. */
static inline void transfer_words(Warp* w, uint8_t* base, const uint32_t* offsets,
                                  unsigned r, unsigned size, bool store) {
    for (unsigned j = 0; j < size; j += 4) {
        uint32_t* row = w->r[r + j / 4];
        for (unsigned i = 0; i < LANES; i++) {
            uint8_t* p = base + (offsets ? offsets[i] : i * size) + j;
            if (store) {
                stl_le_p(p, row[i]);
            } else {
                row[i] = ldl_le_p(p);
            }
        }
    }
}

/* The high address byte selects a peer CTA. Any nonzero rank or
 * out-of-bounds offset falls back to individual lane translation. */
static bool shared_words(B200* s, Warp* w, uint32_t base, unsigned a, unsigned r,
                         unsigned size, bool store) {
    uint32_t offsets[LANES], high = 0;
    for (unsigned i = 0; i < LANES; i++) {
        offsets[i] = reg(w, a, i) + base;
        high = MAX(high, offsets[i]);
    }
    if (high >= s->grid.shared_size || size > s->grid.shared_size - high) {
        return false;
    }
    transfer_words(w, b200_cta(s, 0)->shared, offsets, r, size, store);
    return true;
}

/* A contiguous warp can transfer register rows directly. Prove that
 * every address matches the stride, including the high word, and that
 * a single validated mapping covers the whole interval. Otherwise keep
 * the individual translations and fault addresses of the masked path. */
static bool contiguous_words(Warp* w, const GpuMapping* range, uint64_t base,
                             unsigned a, unsigned r, bool u32, unsigned size, bool store) {
    uint64_t start = u32 ? reg(w, a, 0) : pair(w, a, 0);
    uint64_t offset = base + start - range->base;
    if (offset >= range->size || LANES * size > range->size - offset ||
        reg(w, a, LANES - 1) - (uint32_t)start != (LANES - 1) * size) {
        return false;
    }
    uint64_t mismatch = 0;
    for (unsigned i = 0; i < LANES; i++) {
        uint64_t addr = u32 ? reg(w, a, i) : pair(w, a, i);
        mismatch |= addr ^ (start + i * size);
    }
    if (mismatch) {
        return false;
    }
    transfer_words(w, range->host + offset, NULL, r, size, store);
    return true;
}

bool b200_in_shared_window(const B200* s, uint64_t addr) {
    return s->context.shared_window && addr - s->context.shared_window < (UINT64_C(1) << 32);
}

static inline QEMU_ALWAYS_INLINE uint8_t* memory_ptr(B200* s, unsigned lane, uint64_t addr, unsigned bytes,
                                                     bool generic, DMAAccess access, DMAAtomicOp atomic) {
    if (generic && b200_in_shared_window(s, addr)) {
        return b200_shared(s, addr - s->context.shared_window, bytes);
    }
    if (generic && s->context.local_window && addr - s->context.local_window < B200_LOCAL_WINDOW_SIZE) {
        return b200_local_ptr(s, lane, addr - s->context.local_window, bytes);
    }
    if (atomic && s->map_atomic) {
        uint8_t* ptr = s->map_atomic(s->opaque, addr, bytes, atomic);
        if (ptr) {
            count_global(s, DMA_RW, bytes, 1);
        } else {
            s->vm.retry_access = DMA_RW;
            fault(s, AEMU_ACCEL_DMA_ERROR, bytes, addr);
        }
        return ptr;
    }
    return b200_global_ptr(s, addr, bytes, access);
}

/* A flat access uses a zero descriptor or a tag-1 L2 cache policy
 * (fractional or range). Neither contributes to the byte address. */
static bool flat_descriptor(uint64_t desc) {
    return !desc || (desc >> 60) == 1;
}

bool b200_memory(B200* s, Warp* w, uint32_t mask, SassOp op) {
    uint64_t x = s->lo, y = s->hi;
    unsigned a = extract64(x, 24, 8), b = extract64(x, 32, 8);
    int32_t offset = sextract64(x, 40, 24);
    bool shared = op == OP_LDS || op == OP_STS;
    bool store = op == OP_STS || op == OP_STG || op == OP_STL || op == OP_STORE;
    bool generic = op == OP_LOAD || op == OP_STORE;
    bool descriptor = y & (1u << 27);
    bool wide = (x & 0xffe) == 0x97e;
    if (generic && !descriptor) {
        offset = (int32_t)(x >> 32);
        b = (uint8_t)y;
    }
    unsigned r = store ? b : extract64(x, 16, 8);
    unsigned high = store ? extract64(x, 16, 8) : (uint8_t)y;
    unsigned type = extract64(y, 9, 3);
    unsigned size = access_width(type);
    if (wide) {
        /* LDG/STG.256 use two independently addressed 128-bit register
         * groups. The signed displacement counts 32-byte vectors. */
        offset = sextract64(x, 40, store ? 19 : 17) * 32;
        size = 32;
        if (!valid_reg_group(r, 16) || !valid_reg_group(high, 16)) {
            return unsupported(s);
        }
    } else if (!valid_reg_group(r, size)) {
        return unsupported(s);
    }
    /* Translate the whole issuing group before committing any lane. A
     * replay must see the original addresses, even when a load overwrites
     * its own base register. Pointers live only for this instruction. */
    uint8_t* mapped[LANES];
    DMAAccess access = store ? DMA_WRITE : DMA_READ;
    unsigned ur = store ? (uint8_t)y : b;
    uint64_t base = 0;
    if (descriptor && (generic || op == OP_LDG || op == OP_STG)) {
        base = upair(w, ur);
        if (y & (1u << 12)) {
            if (!flat_descriptor(base)) {
                return unsupported(s);
            }
            base = 0;
        }
    }
    if (op == OP_LDG || op == OP_STG) {
        bool u32 = !wide && extract64(y, 26, 2) == 2;
        base += offset;
        GpuMapping* range = &s->vm.data[access];
        if (mask == UINT32_MAX && !wide && r != 255 && a != 255) {
            bool done = !store && size <= 4
                            ? gather_scalar(w, range, base, a, r, u32, type)
                            : size >= 4 && contiguous_words(w, range, base, a, r, u32, size, store);
            if (done) {
                count_global(s, access, size, LANES);
                return true;
            }
        }
        FOR_LANES(i, mask) {
            uint64_t addr = u32 ? reg(w, a, i) : pair(w, a, i);
            mapped[i] = b200_translate(s, range, base + addr, size, access);
            if (!mapped[i]) {
                return false;
            }
        }
        count_global(s, access, size, ctpop32(mask));
    } else {
        if (!generic && descriptor) {
            offset = (uint32_t)offset + uniform(w, ur);
        }
        if (shared && mask == UINT32_MAX && size >= 4 && r != 255 &&
            shared_words(s, w, offset, a, r, size, store)) {
            return true;
        }
        FOR_LANES(i, mask) {
            uint64_t addr = (generic ? base + pair(w, a, i) : reg(w, a, i)) + offset;
            mapped[i] = generic ? memory_ptr(s, i, addr, size, true, access, DMA_ATOMIC_NONE) : shared ? b200_shared(s, addr, size)
                                                                                                       : b200_local_ptr(s, i, addr, size);
            if (!mapped[i]) {
                return false;
            }
        }
    }
    /* Each 16-byte half has its own base register for a wide
     * transfer. All smaller sizes use only the first group. */
    for (unsigned j = 0; j < size; j += 4) {
        unsigned first = j < 16 ? r : high;
        unsigned index = group_register(first, j % 16);
        if (store) {
            FOR_LANES(i, mask) {
                stn_le_p(mapped[i] + j, MIN(4u, size), reg(w, index, i));
            }
        } else if (index != 255) {
            FOR_LANES(i, mask) {
                put(w, index, i, load_word(mapped[i] + j, type));
            }
        }
    }
    return true;
}

/* Validate the entire warp before publishing any shared bytes. A false
 * source predicate zeroes the destination without accessing global memory. */
bool b200_copy_shared(B200* s, Warp* w, uint32_t mask) {
    uint64_t x = s->lo, y = s->hi;
    bool uniform_src = x & 0x200;
    uint64_t operand = upair(w, y);
    uint32_t dst_base = uniform_src ? 0 : (uint32_t)operand;
    uint64_t src_base = uniform_src ? operand : 0;
    bool zfill = y & (1u << 18);
    unsigned bytes = 4u << extract64(y, 10, 2);
    uint32_t valid = pred(w, y >> 23);
    /* With a uniform destination, the high word holds the policy. */
    if (y & (1u << 12)) {
        uint64_t desc = uniform_src ? operand : operand & UINT64_C(0xffffffff00000000);
        if ((mask & valid) && !flat_descriptor(desc)) {
            return unsupported(s);
        }
        src_base = 0;
    }
    uint8_t copied[LANES] = {0};
    uint8_t *src_ptr[LANES], *dst_ptr[LANES];
    FOR_LANES(i, mask) {
        uint32_t dst = dst_base + reg(w, x >> 16, i) + sextract64(x, 44, 20);
        dst_ptr[i] = b200_shared(s, dst, bytes);
        if (!dst_ptr[i]) {
            return false;
        }
        if (valid & (1u << i)) {
            uint64_t src = src_base + pair(w, x >> 24, i) + sextract64(x, 32, 12);
            /* ZFILL packs the trailing zero count into the low bits
             * of the effective source address, including its displacement. */
            unsigned zeros = zfill ? src & (bytes - 1) : 0;
            copied[i] = bytes - zeros;
            src_ptr[i] = b200_global_ptr(s, src - zeros, copied[i], DMA_READ);
            if (!src_ptr[i]) {
                return false;
            }
        }
    }
    FOR_LANES(i, mask) {
        unsigned n = copied[i];
        if (n) {
            memcpy(dst_ptr[i], src_ptr[i], n);
        }
        if (n < bytes) {
            memset(dst_ptr[i] + n, 0, bytes - n);
        }
    }
    return true;
}

/* A warp holds an 8x8 tile of 16-bit values. Lane 4*r+c owns elements
 * (r, 2*c) and (r, 2*c+1). MOVM and the transposed LDSM/STSM forms
 * perform the same permutation. Gather inputs before writing any lane. */
static void matrix_tile(Warp* w, unsigned r, uint8_t** rows, const SassInsn* insn) {
    SassOp op = insn->op;
    uint32_t tile[LANES];
    for (unsigned i = 0; i < LANES; i++) {
        tile[i] = op == OP_LDSM ? ldl_le_p(rows[i / 4] + (i % 4) * 4) : reg(w, op == OP_MOVM ? insn->a : r, i);
    }
    for (unsigned i = 0; i < LANES; i++) {
        uint32_t value = tile[i];
        if (op == OP_MOVM || (insn->hi & (1u << 14))) {
            unsigned src = (i % 4) * 8 + i / 8;
            unsigned shift = (i & 4) ? 16 : 0;
            value = ((tile[src] >> shift) & 0xffff) | ((tile[src + 4] >> shift) << 16);
        }
        if (op == OP_STSM) {
            stl_le_p(rows[i / 4] + (i % 4) * 4, value);
        } else {
            put(w, r, i, value);
        }
    }
}

/* PTX 8.7, figures 104-107. The 16x8 store splits each source
 * register across two column addresses. The 16x16 transposed load
 * reads four consecutive columns into each lane, eight rows apart. */
static void matrix_bytes(Warp* w, unsigned r, uint8_t** rows, const SassInsn* insn) {
    if (insn->op == OP_STSM) {
        for (unsigned i = 0; i < LANES; ++i) {
            uint32_t v = reg(w, r, i);
            for (unsigned j = 0; j < 4; ++j) {
                rows[2 * (i % 4) + j % 2][i / 4 + 8 * (j / 2)] = v >> (8 * j);
            }
        }
        return;
    }
    unsigned fmt = extract64(insn->hi, 11, 3);
    unsigned bits = fmt == 5 ? 4 : fmt == 6 ? 6
                                            : 0;
    if (!(insn->hi & (1 << 16))) {
        for (unsigned i = 0; i < LANES; ++i) {
            put(w, r, i, b200_unpack_word(rows[i / 4], i % 4, bits));
        }
        return;
    }
    /* Transpose 4x4 byte tiles, unpacking each source word just once. */
    for (unsigned col = 0; col < 16; col += 4) {
        for (unsigned row = 0; row < 16; row += 4) {
            uint32_t words[4];
            for (unsigned i = 0; i < 4; i++) {
                words[i] = b200_unpack_word(rows[col + i], row / 4, bits);
            }
            for (unsigned i = 0; i < 4; i++) {
                uint32_t value = 0;
                for (unsigned j = 0; j < 4; j++) {
                    value |= extract32(words[j], 8 * i, 8) << (8 * j);
                }
                put(w, r + row / 8, (row % 8 + i) * 4 + col / 4, value);
            }
        }
    }
}

bool b200_matrix_transfer(B200* s, Warp* w, const SassInsn* insn) {
    if (insn->op == OP_MOVM) {
        matrix_tile(w, insn->dst, NULL, insn);
        return true;
    }
    bool store = insn->op == OP_STSM;
    unsigned r = store ? insn->b : insn->dst;
    unsigned stride = insn->hi & (1 << 16) ? 2 : 1;
    unsigned count = stride << extract64(insn->hi, 8, 2);
    uint8_t* rows[LANES];
    if (count > 4 || r + count > 255) {
        return unsupported(s);
    }
    uint32_t base = sextract64(insn->lo, 40, 24);
    if (insn->hi & (1 << 27)) {
        base += uniform(w, store ? insn->c : insn->b);
    }
    for (unsigned i = 0; i < count * 8; i++) {
        uint32_t addr = base + reg(w, insn->a, i);
        rows[i] = b200_shared(s, addr, 16);
        if (!rows[i]) {
            return false;
        }
    }
    for (unsigned j = 0; j < count; j += stride) {
        if (insn->hi & 0x18000) {
            matrix_bytes(w, r + j, rows + j * 8, insn);
        } else {
            matrix_tile(w, r + j, rows + j * 8, insn);
        }
    }
    return true;
}

/* REDG and QMD releases share the hardware reduction operation field. */

uint32_t b200_reduce32(unsigned op, bool sign, uint32_t old, uint32_t value) {
    switch (op) {
    case ADD:
        return old + value;
    case MINIMUM:
    case MAXIMUM:
        return minmax(old, value, sign, op == MAXIMUM);
    case INC:
        return old >= value ? 0 : old + 1;
    case DEC:
        return !old || old > value ? value : old - 1;
    case AND:
        return old & value;
    case OR:
        return old | value;
    case XOR:
        return old ^ value;
    default:
        return value;
    }
}

uint16_t b200_reduce_f16(unsigned fn, bool bf16, uint16_t a, uint16_t b, float_status* fp) {
    if (fn == ADD) {
        return bf16 ? bfloat16_add(a, b, fp) : float16_add(a, b, fp);
    }
    int flags = float_minmax_isnum | (fn == MINIMUM ? float_minmax_ismin : 0);
    return bf16 ? bfloat16_minmax(a, b, fp, flags) : float16_minmax(a, b, fp, flags);
}

uint32_t b200_add_f32(B200* s, bool ftz, uint32_t a, uint32_t b) {
    float_status fp = s->fp;
    set_flush_inputs_to_zero(ftz, &fp);
    set_flush_to_zero(ftz, &fp);
    return float32_add(a, b, &fp);
}

uint64_t b200_reduce64(unsigned fn, bool sign, uint64_t a, uint64_t b) {
    bool lt = sign ? (int64_t)a < (int64_t)b : a < b;
    switch (fn) {
    case ADD:
        return a + b;
    case MINIMUM:
        return lt ? a : b;
    case MAXIMUM:
        return lt ? b : a;
    case INC:
        return a >= b ? 0 : a + 1;
    case DEC:
        return !a || a > b ? b : a - 1;
    case AND:
        return a & b;
    case OR:
        return a | b;
    case XOR:
        return a ^ b;
    default:
        g_assert_not_reached();
    }
}

/* A four-word release writes its timestamp before publishing the
 * payload. Host semaphores, copy methods and grid completions all use
 * this path after their caller has validated the entire mapping. */
uint64_t b200_release_store(uint8_t* p, const Release* r, uint64_t timestamp) {
    unsigned width = r->payload64 && r->size >= 8 ? 8 : 4;
    uint64_t v = r->payload;
    if (r->op >= REDUCE_FADD) {
        float_status fp = {0};
        set_float_2nan_prop_rule(float_2nan_prop_s_ab, &fp);
        set_float_default_nan_pattern(0x40, &fp);
        if (width == 4) {
            float32 a = ldl_le_p(p), b = v;
            v = r->op == REDUCE_FADD ? float32_add(a, b, &fp) : r->op == REDUCE_FMIN ? float32_minnum(a, b, &fp)
                                                                                     : float32_maxnum(a, b, &fp);
        } else {
            float64 a = ldq_le_p(p);
            v = r->op == REDUCE_FADD ? float64_add(a, v, &fp) : r->op == REDUCE_FMIN ? float64_minnum(a, v, &fp)
                                                                                     : float64_maxnum(a, v, &fp);
        }
    } else if (r->op != EXCHANGE) {
        v = width == 4 ? b200_reduce32(r->op, r->sign, ldl_le_p(p), v) : b200_reduce64(r->op, r->sign, ldq_le_p(p), v);
    }
    if (r->size == 16) {
        stq_le_p(p + 8, timestamp);
    }
    stn_le_p(p, width, v);
    return width == 4 ? (uint32_t)v : v;
}

/* FP16 and BF16 pack two independent elements per register. The
 * remaining vector encodings hold one FP32 element per register. */
static uint32_t atomic_word(B200* s, unsigned type, unsigned fn, uint32_t a, uint32_t b) {
    if (type >= 9) {
        return b200_add_f32(s, type < 12, a, b);
    }
    float_status fp = s->fp;
    uint32_t lo = b200_reduce_f16(fn, type >= 3, a, b, &fp);
    uint32_t hi = b200_reduce_f16(fn, type >= 3, a >> 16, b >> 16, &fp);
    return lo | (hi << 16);
}

/* The interpreter serializes whole operations per lane. Use word arrays
 * for 128-bit exchange and CAS so register and memory aliases are safe. */
bool b200_atomic_op(B200* s, Warp* w, uint32_t mask, const SassInsn* insn) {
    unsigned rd = insn->dst, ra = insn->a, rb = insn->b, rc = insn->c;
    uint64_t y = insn->hi;
    SassOp op = insn->op;
    bool generic = op == OP_CAS_GENERIC || op == OP_ATOM_GENERIC || op == OP_ATOM_FP_GENERIC;
    bool spin = op == OP_CAS_SPIN;
    bool shared = op == OP_ATOMS || op == OP_ATOMS_INC || op == OP_CAS_SHARED || spin;
    /* ATOMS.POPC.INC.32 adds one per active lane at its own address.
     * Serializing the adds also counts lanes that name the same bin. */
    bool increment = op == OP_ATOMS_INC;
    bool uniform_add = op == OP_UREDGR;
    bool reduction = op == OP_REDG || op == OP_RED_FP || uniform_add;
    bool fp = op == OP_ATOM_FP || op == OP_ATOM_FP_GENERIC || op == OP_RED_FP;
    bool cas = op == OP_CAS || op == OP_CAS_GENERIC || op == OP_CAS_SHARED || spin;
    bool returns = !reduction && !spin && rd != 255;
    unsigned fn = cas ? CAS : fp ? extract64(y, 24, 2)
                                 : extract64(y, 23, reduction ? 3 : 4);
    unsigned type = extract64(y, 9, fp ? 4 : 3);
    /* Each group of three FP type codes selects one, two or four words. */
    bool fp64 = fp && type == 15;
    unsigned words = fp64 ? 2 : 1u << (fp ? type % 3 : type >> 1);
    unsigned bytes = words * 4;
    DMAAtomicOp atomic = cas ? DMA_CAS : fn == EXCHANGE                ? DMA_SWAP
                                     : (fn == ADD || increment) && !fp ? DMA_FETCH_ADD
                                                                       : DMA_ATOMIC_NONE;
    if (words > 4 || (words == 4 && !fp && !cas && fn != EXCHANGE) ||
        (returns && rd + words > 255) || (rb != 255 && rb + words > 255) ||
        (cas && rc != 255 && rc + words > 255) || (!shared && ra == 254) ||
        (!shared && !cas && !uniform_add && (y & (1u << 27)) && !flat_descriptor(upair(w, rc)))) {
        return unsupported(s);
    }
    int32_t disp = sextract64(insn->lo, 40, !shared && !cas && !reduction && (y & (1u << 27)) ? 23 : 24);
    uint32_t base = shared && !cas && (y & (1u << 27)) ? uniform(w, rc) : 0;
    /* ptxas elects each participating lane and broadcasts its operands
     * before UREDGR. Each issue performs exactly one release reduction. */
    if (uniform_add) {
        mask = 1;
    }
    /* A fault in the last lane must not repeat earlier atomic updates. */
    uint8_t* mapped[LANES];
    FOR_LANES(i, mask) {
        uint64_t addr = shared ? base + reg(w, ra, i) + disp : (uniform_add ? upair(w, ra) : pair(w, ra, i)) + disp;
        if (addr & (bytes - 1)) {
            return fault(s, AEMU_ACCEL_DEVICE_ERROR, bytes, addr);
        }
        /* Device graph signaling uses REDG.ADD.64. Delay every
         * submission until all lanes have translated successfully. */
        if ((op == OP_REDG || uniform_add) && fn == ADD && type == 2 && s->is_doorbell &&
            s->is_doorbell(s->opaque, addr)) {
            mapped[i] = NULL;
            continue;
        }
        mapped[i] = shared ? b200_shared(s, addr, bytes) : memory_ptr(s, i, addr, bytes, generic, DMA_RW, atomic);
        if (!mapped[i]) {
            return false;
        }
    }
    /* A scalar CAS returns the old word even on a failed comparison.
     * Keep lane order for contended addresses. CAS.SPIN needs the success
     * mask instead and uses the general path below. */
    if (cas && words == 1 && !spin) {
        FOR_LANES(i, mask) {
            uint32_t old = dma_cmpxchg32(mapped[i], reg(w, rb, i), reg(w, rc, i));
            put(w, rd, i, old);
        }
        if (!shared) {
            set_pred(w, extract64(y, 17, 3), mask, mask);
        }
        return true;
    }
    uint32_t success = 0;
    FOR_LANES(i, mask) {
        uint8_t* p = mapped[i];
        if (!p) {
            if (!s->ring_doorbell(s->opaque, uniform_add ? upair(w, rb) : pair(w, rb, i))) {
                return unsupported(s);
            }
            continue;
        }
        uint32_t old[4];
        if (atomic) {
            unsigned src = cas ? rc : rb;
            uint32_t compare[4];
            for (unsigned j = 0; j < words; j++) {
                unsigned r = src == 255 ? 255 : src + j;
                old[j] = increment ? 1 : uniform_add ? uniform(w, r)
                                                     : reg(w, r, i);
                if (cas) {
                    compare[j] = reg(w, rb == 255 ? 255 : rb + j, i);
                }
            }
            if (dma_atomic_update(p, atomic, bytes, old, cas ? compare : NULL)) {
                success |= 1u << i;
            }
        } else if (fp && !fp64) {
            for (unsigned j = 0; j < words; j++) {
                uint32_t value = reg(w, rb == 255 ? 255 : rb + j, i);
                old[j] = ldl_le_p(p + 4 * j);
                stl_le_p(p + 4 * j, atomic_word(s, type, fn, old[j], value));
            }
        } else if (words == 2) {
            uint64_t a = ldq_le_p(p), b = pair(w, rb, i);
            old[0] = a;
            old[1] = a >> 32;
            stq_le_p(p, fp64 ? float64_add(a, b, &s->fp) : b200_reduce64(fn, type & 1, a, b));
        } else {
            old[0] = ldl_le_p(p);
            stl_le_p(p, b200_reduce32(fn, type & 1, old[0], reg(w, rb, i)));
        }
        if (returns) {
            for (unsigned j = 0; j < words; j++) {
                put(w, rd + j, i, old[j]);
            }
        }
    }
    if (spin || (!reduction && !shared)) {
        set_pred(w, extract64(y, 17, 3), mask, spin ? success : mask);
    }
    return true;
}
