#ifndef AEMU_B200_INTERNAL_H
#define AEMU_B200_INTERNAL_H

#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "hw/accel/accelerator.h"
#include "hw/core/clock.h"
#include "exec/decode-stats.h"
#include "exec/stats.h"
#include "fpu/interp-float.h"
#include "aemu/b200.h"
#include "fifo.h"
#include "caps.h"

enum {
    MAX_CB = 8,
    SASS_PT = 7, /* P7 and UP7 are hardwired true. */
    TM_COLS = 512,
    TM_ROWS = 128,
    BARRIERS = 16,
    QMD50_SHARED_UNIT = 128,
    B200_LOCAL_WINDOW_SIZE = 1u << 24,
};

/* A global timer sample belongs to the machine, not to a launch.
 * Standalone CUDA has no guest clock and uses host nanoseconds. */
static inline uint64_t b200_elapsed_ns(const MachineState* machine) {
    if (!machine) {
        return host_monotonic_ns();
    }
    return machine_clock_ns(machine);
}

/* Native kernels can index scratch by virtual SM. A CTA using over
 * half of the available shared memory must have its own SM. This is
 * a functional residency bound, not an occupancy prediction. */
static inline unsigned b200_blocks_per_sm(unsigned threads, unsigned shared) {
    unsigned count = MIN(THREADS_PER_SM / threads, CTAS_PER_SM);
    return shared ? MIN(count, AEMU_B200_MAX_SHARED / shared) : count;
}

static inline unsigned b200_residency(unsigned threads, unsigned shared) {
    return GB100_SMS * b200_blocks_per_sm(threads, shared);
}

/* Reserved aligned PCs for known device imports in a linked CUBIN. */
#define B200_ASSERT_TRAP (UINT64_MAX - 15)
#define B200_VPRINTF_TRAP (UINT64_MAX - 31)

/* Host-linked device runtime imports occupy aligned CALL.ABS targets
 * outside the host adapter's 48-bit allocation space. */
#define B200_IMPORT_BASE (UINT64_C(1) << 56)
enum { B200_INSN_BYTES = 16 };
typedef enum B200DeviceCall {
    B200_GRAPH_LAUNCH,
    B200_GET_PARAMETERS,
    B200_LAUNCH_CHILD,
    B200_GET_LAST_ERROR,
    B200_SET_LAST_ERROR,
    B200_STREAM_CREATE,
    B200_STREAM_DESTROY,
    B200_CALL_COUNT,
} B200DeviceCall;

typedef struct Warp {
    /* The launch clears all registers. put() and put_u() discard writes
     * to index 255 so RZ and URZ share the ordinary register read path. */
    uint32_t r[256][LANES], u[256];
    /* Keep the fields read on each warp issue together. */
    uint64_t pc;
    uint32_t live, blocked, sync_wait, cluster_wait, warp_wait, yielded;
    bool divergent;
    uint32_t pred[8], upred;
    uint32_t device_error[LANES];
    uint64_t lane_pc[LANES], exit_pc[LANES];
    uint32_t barrier_result[LANES], warp_target[LANES], phase;
    bool arrived_cluster;
    uint32_t join[BARRIERS], arrived[BARRIERS];
} Warp;

/* All semaphore producers normalize their wire encodings before a
 * single read-modify-write. Size 16 includes the timestamp word. */
typedef struct Release {
    uint64_t address, payload;
    uint8_t size, op, trap; /* Mapped structure, including an optional timestamp. */
    bool sign, payload64;   /* Operand width is independent of the structure. */
} Release;

enum { TRAP_NONE,
       TRAP_ALWAYS,
       TRAP_THRESHOLD };

typedef struct ConstantBank {
    uint64_t address;
    uint32_t size;
} ConstantBank;

/* dim counts clusters, cluster counts CTAs, block counts threads. */
typedef struct GridShape {
    uint32_t dim[3], cluster[3], block[3];
    bool cooperative, explicit_cluster;
    unsigned ctas, threads, warps;
} GridShape;

unsigned b200_geometry(GridShape* shape, unsigned shared);
uint32_t b200_grid_limit(const GridShape* shape);

typedef struct Grid {
    GridShape shape;
    uint64_t entry;
    Release release[3];
    bool null_grid, linked_sampler, preferred_cluster;
    ConstantBank bank[MAX_CB];
    uint32_t local_low, local_high;
    uint32_t code_size; /* CUBIN text bound. Native QMD supplies only an entry. */
    uint32_t shared_size;
} Grid;

typedef struct NamedBarrier {
    unsigned count, target, votes, reduction;
    uint32_t waiting[MAX_WARPS];
} NamedBarrier;

/* Warp-specialized MMA selects B0..B3. Other MMA forms use A. */
enum { COLLECTOR_A = 4,
       NUM_COLLECTORS };

/* One resident thread block. A functional cluster has one such state
 * per block, independent of the advertised processor count. */
typedef struct CTA {
    uint32_t slot, rank, id[3], runnable;
    unsigned arrivals, phase; /* Used on the cluster leader. */
    uint8_t* local;
    uint8_t shared[AEMU_B200_MAX_SHARED];
    uint32_t tm[TM_ROWS][TM_COLS];
    uint32_t allocations, peer_alloc;
    int32_t transactions[AEMU_B200_MAX_SHARED / 8];
    NamedBarrier barriers[BARRIERS];
    Warp warp[MAX_WARPS];
    /* Per CTA, at most 128 A rows or 256 dense / 128 sparse B columns. */
    uint32_t collector_key[NUM_COLLECTORS];
    uint16_t collector_first[NUM_COLLECTORS], collector_end[NUM_COLLECTORS];
    float32 collector[NUM_COLLECTORS][128 * 64];
} CTA;

/* Allocations are tracked in 32-column blocks. Validate the entire
 * fragment, including a possible crossing into another allocation. */
static inline bool b200_tm_range(const CTA* cta, unsigned col, unsigned width) {
    if (col >= TM_COLS || width > TM_COLS - col) {
        return false;
    }
    for (unsigned j = col; j < col + width; j = (j | 31) + 1) {
        if (!(cta->allocations & (1u << (j / 32)))) {
            return false;
        }
    }
    return true;
}

/* Only the instruction bits participate in decoding. Operands are
 * register numbers, never register values or borrowed translations. */
enum { SASS_CACHE_SLOTS = 1024 };

struct SassInsn;
struct B200;
typedef bool WarpOp(struct B200* s, Warp* w, uint32_t mask, const struct SassInsn* insn);

typedef struct SassInsn {
    WarpOp* compute;
    uint64_t lo, hi;
    uint8_t op, guard_kind;
    uint8_t dst, a, b, c, guard, form;
} SassInsn;

#ifdef CONFIG_STAT
enum { SASS_COUNTERS = 256 };
typedef struct SassProfile {
    uint64_t ops[SASS_COUNTERS];
    uint64_t issued, split, loads, stores, read_bytes, written_bytes, tensor_macs;
} SassProfile;

const char* b200_opcode_name(unsigned op);
void b200_print_profile(FILE* out, const SassProfile* profile);
#endif

/* Each queued transfer belongs to one compute context. Descriptor and
 * coordinates are snapshots. DMA mappings never outlive a callback. */
typedef struct TensorCopy {
    uint64_t base, bounds[5], stride[5], fill;
    uint64_t pc, lo, hi;
    unsigned warp, slot;
    /* Number of bulk commits since issue for each participating lane.
     * Zero means this store has not joined a committed group yet. */
    uint32_t issuers;
    uint8_t commits[LANES];
    int64_t origin[5];
    union {
        int32_t rows[4];
        struct {
            int64_t lower[3], upper[3], start[4];
            unsigned filter[3], axes, halo_start;
        } image;
    };
    enum { TILE,
           ROWS,
           IM2COL,
           LINEAR } traversal;
    bool reduce;
    unsigned reduction, type;
    unsigned shape[5], step[5], index[5];
    unsigned dims, bytes, total, offset, span, atom, slice;
    uint16_t skip_bytes;   /* Repeated per 16-byte linear store. */
    unsigned packed_bytes; /* Payload of a padded 16-byte shared slot. */
    unsigned smem, barrier, targets;
    bool store, shared_source, tf32, ftz, flip, multicast, paired;
} TensorCopy;

/* Bound queued work independently of the number of resident warps.
 * Copies retire in issue order. A failed request remains at the head. */
typedef struct TensorQueue {
    TensorCopy entries[8];
    unsigned head, count;
} TensorQueue;

/* Minimum GPU page size, including the small leaves of a dual PDE. */
enum { B200_PAGE_SIZE = 4096 };

/* Cache only complete translations for a single accel_run() slice.
 * Fetches and data reads alternate constantly, so keep them separate. */
typedef struct GpuMapping {
    uint64_t base;
    uint8_t* host;
    uint64_t size;
} GpuMapping;

typedef uint8_t* GpuMap(void*, uint64_t, unsigned, DMAAccess);

/* QMDs and argument buffers can span unrelated physical pages. The
 * caller only consumes a snapshot once every source span has mapped. */
static inline bool b200_read_pages(GpuMap* map, void* opaque, uint64_t addr,
                                   uint8_t* dst, unsigned bytes) {
    if (bytes && addr > UINT64_MAX - (bytes - 1)) {
        return false;
    }
    while (bytes) {
        unsigned n = MIN(bytes, B200_PAGE_SIZE - addr % B200_PAGE_SIZE);
        const uint8_t* p = map(opaque, addr, n, DMA_READ);
        if (!p) {
            return false;
        }
        memcpy(dst, p, n);
        dst += n;
        bytes -= n;
        addr += n;
    }
    return true;
}

/* The PCI transports can cache a complete translated page. An allocation
 * backend may instead return its actual extent, including partial pages. */
static inline uint8_t* b200_map_page(GpuMap* map, void* opaque, uint64_t addr,
                                     unsigned bytes, DMAAccess access, GpuMapping* range) {
    unsigned off = addr % B200_PAGE_SIZE;
    if (range && bytes <= B200_PAGE_SIZE - off) {
        uint8_t* host = map(opaque, addr - off, B200_PAGE_SIZE, access);
        if (host) {
            *range = (GpuMapping){addr - off, host, B200_PAGE_SIZE};
            return host + off;
        }
    }
    return map(opaque, addr, bytes, access);
}

/* Channel registers are snapshotted at dispatch. They remain stable
 * across every scheduler slice, including a fault and replay. */
typedef struct B200Context {
    uint64_t cubin_launches;
    unsigned queue_entries, queue_index;
    uint8_t qmd_version;
    uint64_t shared_window, local_window;
    uint64_t image_pool, sampler_pool;
    uint32_t image_limit, sampler_limit;
} B200Context;

/* Unlike the context, translated pointers expire on every callback.
 * The access type of a failed operation survives until replay. */
typedef struct B200Translations {
    GpuMapping fetch, atomic, data[DMA_RW + 1];
    DMAAccess retry_access;
} B200Translations;

typedef struct GridProgress {
    uint32_t next[3];
    bool exhausted;
    unsigned resident_count, next_cta, next_warp, live;
} GridProgress;

typedef struct B200 {
    AccelDevice parent;
    uint8_t* (*map_atomic)(void*, uint64_t, unsigned, DMAAtomicOp);
    uint8_t* (*map_gpu)(void*, uint64_t, unsigned, DMAAccess, GpuMapping*);
    /* Optional side-effect-free inspection of native GPU mappings. */
    GpuMap* probe_gpu;
    struct B200Capture* capture;
    /* Only native channels can map a device launch doorbell. */
    bool (*is_doorbell)(void* opaque, uint64_t address);
    bool (*ring_doorbell)(void* opaque, uint64_t payload);
    bool (*release)(void* opaque, const Release* r);
    bool (*device_call)(void* opaque, B200DeviceCall call, Warp* warp, unsigned lane);
    int (*device_printf)(void* opaque, uint64_t format, const uint8_t* args, unsigned bytes);
    void* opaque;
    B200Context context;
    B200Translations vm;
    uint8_t constants[65536];
    CTA *resident[MAX_CTAS], *cta;
    GridProgress progress;
    Grid grid;
    TensorQueue tiles;
    float_status fp;
    uint32_t mode, limit, dispatched, warp_id;
    uint64_t pc, lo, hi;
    SassInsn decode_cache[SASS_CACHE_SLOTS];
#ifdef CONFIG_STAT
    DecodeStats decode_stats;
    SassProfile profile;
#endif
    /* GPFIFO GET is parent.cmd.completed. Preserve the remainder of a
     * pushbuffer while a dispatched grid runs on the SM. */
    GpuPush push;
    uint64_t qmd;
    uint16_t classes[8];
    uint32_t copy[8], lines;
    uint64_t src, dst;
} B200;

/* Cluster ranks are local even when several clusters are resident. */
static inline CTA* b200_cta(B200* s, unsigned rank) {
    return s->resident[s->cta->slot - s->cta->rank + rank];
}

/* Normal IEEE half values widen exactly by rebiasing and shifting.
 * Keep exceptional values and denormal handling in SoftFloat. */
static inline float32 b200_widen_half(float16 h, float_status* fp) {
    if (float16_is_normal(h)) {
        return ((uint32_t)(h & 0x8000) << 16) |
               (((h & 0x7fff) + ((127 - 15) << 10)) << 13);
    }
    return float16_to_float32(h, true, fp);
}

static inline float32 b200_half(uint16_t value, bool bf16, float_status* fp) {
    return bf16 ? bfloat16_to_float32(value, fp) : b200_widen_half(value, fp);
}

static inline uint32_t reg(const Warp* w, uint8_t r, unsigned lane) {
    return w->r[r][lane];
}

static inline void put(Warp* w, uint8_t r, unsigned lane, uint32_t value) {
    if (r != 255) {
        w->r[r][lane] = value;
    }
}

static inline uint32_t uniform(const Warp* w, uint8_t r) {
    return w->u[r];
}

static inline uint64_t upair(const Warp* w, uint8_t r) {
    return r == 255 ? 0 : uniform(w, r) | (uint64_t)uniform(w, r + 1) << 32;
}

static inline bool fault(B200* s, unsigned err, uint32_t detail, uint64_t addr) {
    accel_fail(&s->parent, err, detail, addr);
    return false;
}

static inline bool unsupported(B200* s) {
    return fault(s, AEMU_ACCEL_UNSUPPORTED, s->lo, s->pc);
}

#define FOR_LANES(i, mask) \
    for (uint32_t bits_ = (mask), i; bits_ && ((i = ctz32(bits_)), true); bits_ &= bits_ - 1)

/* RZ names a whole zero/discard group, even for a vector access. */
static inline bool valid_reg_group(unsigned base, unsigned bytes) {
    return bytes <= 16 && (base == 255 || base + DIV_ROUND_UP(bytes, 4) <= 255);
}

static inline unsigned group_register(unsigned base, unsigned offset) {
    return base == 255 ? 255 : base + offset / 4;
}

static inline unsigned access_width(unsigned type) {
    return type < 4 ? 1u << (type / 2) : 4u << (type - 4);
}

/* S8 and S16 use the same element codes in every address space. */
static inline uint32_t load_word(const uint8_t* p, unsigned type) {
    if (type >= 4) {
        return ldl_le_p(p);
    }
    unsigned bytes = access_width(type);
    uint32_t v = ldn_le_p(p, bytes);
    return type & 1 ? (uint32_t)sextract32(v, 0, bytes * 8) : v;
}

/* The copy engine and SMs use the same 64-byte by 8-row groups
 * of bytes (GOBs). X and the row width are byte counts.
 * Each 16-byte sector is contiguous, even when the next one is not. */
static inline uint64_t b200_block_offset_3d(unsigned width, unsigned rows, unsigned log_height,
                                            unsigned log_depth, unsigned x, unsigned y, unsigned z) {
    uint64_t columns = DIV_ROUND_UP(width, 64);
    unsigned height = 8u << log_height;
    uint64_t block = (y / height) * columns + x / 64;
    /* A depth group interleaves adjacent Z slices of each GOB column. */
    block += (z >> log_depth) * columns * DIV_ROUND_UP(rows, height);
    block = (block << log_depth) | (z & ((1u << log_depth) - 1));
    unsigned within = ((x & 32) << 3) | ((y & 6) << 5) |
                      ((x & 16) << 1) | ((y & 1) << 4) | (x & 15);
    return block * height * 64 + (y % height / 8) * 512 + within;
}

static inline uint64_t b200_block_offset(unsigned width, unsigned log_height,
                                         unsigned x, unsigned y) {
    return b200_block_offset_3d(width, 0, log_height, 0, x, y, 0);
}

enum {
    ADD,
    MINIMUM,
    MAXIMUM,
    INC,
    DEC,
    AND,
    OR,
    XOR,
    EXCHANGE,
    CAS,
    REDUCE_FADD,
    REDUCE_FMIN,
    REDUCE_FMAX
};

uint64_t b200_release_store(uint8_t* p, const Release* r, uint64_t timestamp);

uint64_t b200_reduce64(unsigned fn, bool sign, uint64_t a, uint64_t b);
uint32_t b200_reduce32(unsigned op, bool sign, uint32_t old, uint32_t value);
uint16_t b200_reduce_f16(unsigned fn, bool bf16, uint16_t a, uint16_t b, float_status* fp);
uint32_t b200_add_f32(B200* s, bool ftz, uint32_t a, uint32_t b);
uint8_t* b200_map_range(B200* s, uint64_t addr, unsigned size, DMAAccess access, GpuMapping* range);

static inline uint8_t* b200_map(B200* s, uint64_t addr, unsigned size, DMAAccess access) {
    return b200_map_range(s, addr, size, access, NULL);
}

static inline uint8_t* b200_cached_ptr(const GpuMapping* cached, uint64_t addr, unsigned bytes) {
    uint64_t off = addr - cached->base;
    return off < cached->size && bytes <= cached->size - off ? cached->host + off : NULL;
}

/* Retriable SM accesses translate before committing state. Submission
 * and release packets use b200_map and fail the command on a DMA error. */
static inline uint8_t* b200_translate(B200* s, GpuMapping* cached, uint64_t addr,
                                      unsigned bytes, DMAAccess access) {
    if (cached) {
        uint8_t* hit = b200_cached_ptr(cached, addr, bytes);
        if (hit) {
            return hit;
        }
    }
    uint8_t* ptr = b200_map_range(s, addr, bytes, access, cached);
    if (!ptr) {
        s->vm.retry_access = access;
    }
    return ptr;
}

/* Count GPU data accesses at the issuing instruction. Instruction fetch,
 * constant banks, descriptor reads and the physical page walk are separate. */
static inline void count_global(B200* s, DMAAccess access, unsigned bytes, unsigned count) {
#ifdef CONFIG_STAT
    if (access & DMA_READ) {
        s->profile.loads += count;
        s->profile.read_bytes += bytes * count;
    }
    if (access & DMA_WRITE) {
        s->profile.stores += count;
        s->profile.written_bytes += bytes * count;
    }
#endif
}

static inline uint8_t* b200_global_ptr(B200* s, uint64_t addr, unsigned bytes, DMAAccess access) {
    uint8_t* p = b200_translate(s, &s->vm.data[access], addr, bytes, access);
    if (p) {
        count_global(s, access, bytes, 1);
    }
    return p;
}

/* TMA OOB values are consumed by packed .OOB FMA. CUTLASS also
 * materializes the FP16 token directly in shared memory. */
enum { B200_OOB_F16 = 0x7eff,
       B200_OOB_BF16 = 0x7fc1 };

/* TMA and MMA use the same shared-memory bank permutation. */
static inline unsigned b200_swizzle(unsigned offset, unsigned span, unsigned atom) {
    return span ? offset ^ (((offset >> 7) & (span / atom - 1)) * atom) : offset;
}

uint8_t* b200_shared(B200* s, uint32_t addr, unsigned bytes);
bool b200_load_cubin(B200* s, uint64_t descriptor);
bool b200_issue(B200* s, unsigned* budget);
void b200_native_begin(B200* s);
bool b200_native_step(B200* s, bool* saved);
bool b200_cancel_cluster(B200* s, uint32_t result, uint32_t barrier, bool multicast);

static inline uint32_t b200_tf32(uint32_t value) {
    value = float32_is_any_nan(value) ? value | 0x400000 : value + 0x1000;
    return value & ~0x1fffu;
}
/* Sparse 2:4 A stores two consecutive values per four K positions.
 * The selectors in the metadata word point into the dense B row. */
/* Numeric codes agree with the tcgen05 f8f6f4 descriptor. */
enum { E4M3,
       E5M2,
       E2M3 = 3,
       E3M2,
       E2M1 };
float32 b200_expand_float(uint8_t value, unsigned type, float_status* fp);
uint8_t b200_quantize_float(float32 value, unsigned type, bool relu, float_status* fp);

bool b200_imma(B200* s, Warp* w);
bool b200_hmma(B200* s, Warp* w);
bool b200_dmma(B200* s, Warp* w);
uint32_t b200_unpack_word(const uint8_t* p, unsigned group, unsigned bits);
bool b200_tensor_copy(B200* s, Warp* w, bool shift);
typedef enum TensorKind {
    TC_NONE,
    TC_F16,
    TC_F8,
    TC_NVF4,
    TC_I8,
    TC_MXF8,
    TC_MXF4,
} TensorKind;

bool b200_tensor(B200* s, Warp* w, TensorKind kind);
bool b200_transfer_tile(B200* s, Warp* w, uint32_t mask, bool store);
void b200_bulk_commit(B200* s, uint32_t mask);
bool b200_bulk_pending(const B200* s, uint32_t mask, unsigned keep);
bool b200_advance_tile(B200* s);
bool b200_texture(B200* s, Warp* w, uint32_t mask, bool fetch);
bool b200_surface(B200* s, Warp* w, uint32_t mask, bool store);
bool b200_arrive(B200* s, uint32_t addr, unsigned arrivals, int32_t delta);
#endif
