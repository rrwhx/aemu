/* AMD Instinct MI300X functional compute engine (CDNA 3, gfx942).
 *
 * AQL packets and AMDHSA descriptors are read in place. One work-group is
 * resident at a time, with wave64s issued round-robin. Memory operations
 * complete before the next instruction, including those of another wave.
 */
#include "qemu/osdep.h"
#include "hw/core/ioport.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "fpu/interp-float.h"
#include "mi300x/engine.h"
#include "aemu/mi300x.h"
#include <math.h>
#include "mi300x/opcodes.h"

enum {
    LANES = 64,
    MAX_THREADS = 1024,
    MAX_LDS = 65536,
    MAX_PRIVATE = 16384,
    MODE_FP16_OVFL = 1 << 23,
    SGPR_VCC = 106,
    SGPR_M0 = 124,
    SGPR_EXEC = 126,
    VGPR = 256,
    AGPR = 512,
};

typedef struct Wave {
    uint64_t pc;
    uint32_t s[128];
    bool scc;
    uint32_t mode;
    float_status fp32, fp64;
    /* v[0..255] = VGPRs, v[256..511] = AccVGPRs. */
    uint32_t v[512][LANES];
} Wave;

typedef struct Dispatch {
    uint64_t entry, signal;
    uint32_t group[3], grid[3], id[3], origin[3];
    uint32_t user[16], num_user, rsrc1, rsrc2;
    uint32_t threads, num_waves, lds_bytes, private_bytes;
} Dispatch;

typedef struct MI300X {
    AccelDevice parent;
    MIMap* map;
    MIEvent* event;
    void* map_opaque;
    uint64_t queue, pc, dispatch_id;
    uint32_t limit, wave_id, insn;
    Dispatch dispatch;
    Wave* waves;
    uint32_t active, waiting;
    uint8_t lds[MAX_LDS];
    uint8_t* scratch;
} MI300X;

#define FOR_LANES(lane, mask)               \
    for (uint64_t remaining = (mask), lane; \
         remaining && ((lane = ctz64(remaining)), true); remaining &= remaining - 1)

static uint64_t s64(const Wave* w, unsigned reg) {
    return mi_pair(w->s[reg], w->s[(reg + 1) & 127]);
}

static void set_s64(Wave* w, unsigned reg, uint64_t data) {
    w->s[reg] = data;
    w->s[(reg + 1) & 127] = data >> 32;
}

static uint64_t v64(const Wave* w, unsigned reg, unsigned lane) {
    return mi_pair(w->v[reg][lane], w->v[(reg + 1) & 511][lane]);
}

static bool set_v64(Wave* w, unsigned reg, unsigned lane, uint64_t data) {
    if ((reg & 255) == 255) {
        return false;
    }
    w->v[reg][lane] = data;
    w->v[reg + 1][lane] = data >> 32;
    return true;
}

static uint64_t scalar(const Wave* w, unsigned src, unsigned width, uint32_t literal) {
    static const uint32_t fp32[] = {
        0x3f000000,
        0xbf000000,
        0x3f800000,
        0xbf800000,
        0x40000000,
        0xc0000000,
        0x40800000,
        0xc0800000,
        0x3e22f983,
    };
    static const uint16_t fp16[] = {
        0x3800,
        0xb800,
        0x3c00,
        0xbc00,
        0x4000,
        0xc000,
        0x4400,
        0xc400,
        0x3118,
    };
    if (src < 128) {
        return width == 64 ? s64(w, src) : w->s[src];
    }
    if (src <= 192) {
        return src - 128;
    }
    if (src <= 208) {
        return UINT64_C(192) - src;
    }
    switch (src) {
    case 240 ... 248:
        if (width == 16) {
            return fp16[src - 240];
        }
        if (width == 64) {
            static const uint64_t fp64[] = {
                0x3fe0000000000000,
                0xbfe0000000000000,
                0x3ff0000000000000,
                0xbff0000000000000,
                0x4000000000000000,
                0xc000000000000000,
                0x4010000000000000,
                0xc010000000000000,
                0x3fc45f306dc9c883,
            };
            return fp64[src - 240];
        }
        return fp32[src - 240];
    case 251:
        return !s64(w, SGPR_VCC);
    case 252:
        return !s64(w, SGPR_EXEC);
    case 253:
        return w->scc;
    case 255:
        return literal;
    default:
        return 0;
    }
}

static uint64_t source(const Wave* w, unsigned src, unsigned lane,
                       unsigned width, uint32_t literal) {
    if (src < VGPR) {
        return scalar(w, src, width, literal);
    }
    unsigned reg = src - VGPR;
    return width == 64 ? v64(w, reg, lane) : w->v[reg][lane];
}

static void set_mode(Wave* w, uint32_t mode) {
    static const FloatRoundMode rounding[] = {
        float_round_nearest_even,
        float_round_up,
        float_round_down,
        float_round_to_zero,
    };
    w->mode = mode;
    for (unsigned i = 0; i < 2; i++) {
        float_status* fp = i ? &w->fp64 : &w->fp32;
        set_float_2nan_prop_rule(float_2nan_prop_ab, fp);
        set_float_3nan_prop_rule(float_3nan_prop_abc, fp);
        set_float_infzeronan_rule(float_infzeronan_dnan_never, fp);
        set_float_default_nan_pattern(0x40, fp);
        set_float_rounding_mode(rounding[mode >> (2 * i) & 3], fp);
        set_flush_inputs_to_zero(!(mode & (16u << (2 * i))), fp);
        set_flush_to_zero(!(mode & (32u << (2 * i))), fp);
    }
}

static uint8_t* dma(MI300X* s, uint64_t addr, size_t bytes, unsigned access) {
    uint8_t* ptr = s->map ? s->map(s->map_opaque, addr, bytes, access)
                          : accel_dma(&s->parent, addr, bytes, mi_dma_access(access));
    if (!ptr) {
        accel_fail(&s->parent, AEMU_ACCEL_DMA_ERROR, s->insn, addr);
    }
    return ptr;
}

static bool fetch(MI300X* s, Wave* w, uint32_t* word) {
    uint8_t* p = dma(s, w->pc, 4, MI_EXEC);
    if (!p) {
        return false;
    }
    *word = ldl_le_p(p);
    w->pc += 4;
    return true;
}

#include "mi300x/scalar.c.inc"
#include "mi300x/memory.c.inc"
#include "mi300x/fnuz.c.inc"
#include "mi300x/matrix.c.inc"
#include "mi300x/vector.c.inc"

static bool step(MI300X* s, Wave* w) {
    s->pc = w->pc;
    s->insn = 0;
    if ((w->pc & 3) || !fetch(s, w, &s->insn)) {
        return false;
    }
    uint32_t lo = s->insn, hi;
    if (!(lo >> 31)) {
        return vector_short(s, w, lo);
    }
    if (lo >> 30 == 2) {
        return scalar_alu(s, w, lo);
    }
    if (!fetch(s, w, &hi)) {
        return false;
    }
    switch (lo >> 26) {
    case 0x30:
        return scalar_memory(s, w, lo, hi);
    case 0x34:
        return vector_long(w, lo, hi);
    case 0x36:
        return data_share(s, w, lo, hi);
    case 0x37:
        return vector_memory(s, w, lo, hi, false);
    case 0x38:
        return vector_memory(s, w, lo, hi, true);
    default:
        return false;
    }
}

static void release_dispatch(MI300X* s) {
    free(s->scratch);
    free(s->waves);
    s->scratch = NULL;
    s->waves = NULL;
}

static void begin_group(MI300X* s) {
    const Dispatch* d = &s->dispatch;
    s->active = s->waiting = 0;
    s->wave_id = d->num_waves - 1;
    memset(s->lds, 0, d->lds_bytes);
    for (unsigned i = 0; i < d->num_waves; i++) {
        Wave* w = &s->waves[i];
        w->pc = d->entry;
        w->scc = false;
        set_mode(w, ((d->rsrc1 >> 12) & 0xff) | ((d->rsrc1 >> 3) & MODE_FP16_OVFL));
        memset(w->s, 0, sizeof(w->s));
        memcpy(w->s, d->user, d->num_user * 4);
        unsigned n = d->num_user;
        for (unsigned axis = 0; axis < 3; axis++) {
            if (d->rsrc2 & (128u << axis)) {
                w->s[n++] = d->origin[axis] + d->id[axis];
            }
        }
        if (d->rsrc2 & 1024) {
            w->s[n] = d->num_waves | (i ? 0 : 0x80000000);
        }
        uint64_t mask = 0;
        for (unsigned lane = 0; lane < LANES; lane++) {
            unsigned tid = i * LANES + lane;
            if (tid >= d->threads) {
                break;
            }
            uint32_t packed = 0;
            bool live = true;
            for (unsigned axis = 0; axis < 3; axis++) {
                unsigned local = tid % d->group[axis];
                tid /= d->group[axis];
                packed |= local << (10 * axis);
                live &= local < d->grid[axis] - d->group[axis] * d->id[axis];
            }
            w->v[0][lane] = packed;
            mask |= (uint64_t)live << lane;
        }
        set_s64(w, SGPR_EXEC, mask);
        if (mask) {
            s->active |= 1u << i;
        }
    }
}

static bool next_group(MI300X* s) {
    Dispatch* d = &s->dispatch;
    for (unsigned i = 0; i < 3; i++) {
        if (d->id[i] < (d->grid[i] - 1) / d->group[i]) {
            d->id[i]++;
            begin_group(s);
            return true;
        }
        d->id[i] = 0;
    }
    return false;
}

static bool bad_packet(MI300X* s, uint64_t addr, uint32_t field) {
    accel_fail(&s->parent, AEMU_ACCEL_BAD_COMMAND, field, addr);
    return false;
}

/* The order is specified by AMDHSA's "Initial Kernel Execution State".
 * gfx942 uses architected flat scratch and packed 10-bit work-item IDs. */
static bool prepare_sgprs(MI300X* s, uint64_t packet, const uint8_t* kd, uint64_t args) {
    Dispatch* d = &s->dispatch;
    unsigned flags = lduw_le_p(kd + 56);
    unsigned preload = lduw_le_p(kd + 58);
    unsigned len = preload & 127;
    unsigned offset = (preload >> 7) * 4;
    unsigned n = 0;
    uint64_t fields[] = {packet, s->queue, args, s->dispatch_id + s->parent.cmd.completed};

    if (flags & ~(0x5e | 0x800)) {
        return false;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(fields); i++) {
        if (flags & (2u << i)) {
            d->user[n++] = fields[i];
            d->user[n++] = fields[i] >> 32;
        }
    }
    if (flags & 64) {
        d->user[n++] = d->private_bytes;
    }
    if (len > ARRAY_SIZE(d->user) - n || (len && args > UINT64_MAX - offset)) {
        return false;
    }
    if (len) {
        if (d->entry > UINT64_MAX - 256) {
            return false;
        }
        const uint8_t* p = dma(s, args + offset, len * 4, MI_READ);
        if (!p) {
            return false;
        }
        for (unsigned i = 0; i < len; i++) {
            d->user[n++] = ldl_le_p(p + i * 4);
        }
        /* Skip the software fallback that loads these same arguments. */
        d->entry += 256;
    }
    d->num_user = n;
    return true;
}

static bool allocate_waves(MI300X* s, uint64_t packet) {
    Dispatch* d = &s->dispatch;
    d->num_waves = DIV_ROUND_UP(d->threads, LANES);
    s->waves = calloc(d->num_waves, sizeof(Wave));
    if (d->private_bytes) {
        s->scratch = calloc(d->num_waves * LANES, d->private_bytes);
    }
    if (!s->waves || (d->private_bytes && !s->scratch)) {
        accel_fail(&s->parent, AEMU_ACCEL_NO_MEMORY, 0, packet);
        return false;
    }
    begin_group(s);
    return true;
}

static uint8_t* user_signal(MI300X* s, uint64_t addr, unsigned access) {
    if (addr & 63) {
        bad_packet(s, addr, 0);
        return NULL;
    }
    uint8_t* p = dma(s, addr, 64, MI_READ | access);
    if (p && ldq_le_p(p) != 1) { /* AMD_SIGNAL_KIND_USER */
        bad_packet(s, addr, 0);
        return NULL;
    }
    return p;
}

/* Zero handles satisfy AND dependencies and never satisfy OR dependencies.
 * Yield while blocked so the producer (including another queue) can run. */
static bool barrier_ready(MI300X* s, const uint8_t* packet, bool any) {
    for (unsigned i = 0; i < 5; ++i) {
        uint64_t addr = ldq_le_p(packet + 8 + i * 8);
        if (!addr) {
            continue;
        }
        uint8_t* p = user_signal(s, addr, 0);
        if (!p) {
            return false;
        }
        bool ready = ldq_le_p(p + 8) == 0;
        if (any && ready) {
            return true;
        }
        if (!any && !ready) {
            return false;
        }
    }
    return !any;
}

static bool begin_packet(MI300X* s) {
    AccelCommand* cmd = &s->parent.cmd;
    uint64_t packet = cmd->base + (uint64_t)cmd->completed * 64;
    const uint8_t* p = dma(s, packet, 64, MI_READ);
    if (!p) {
        return false;
    }
    Dispatch* d = &s->dispatch;
    if (p[0] == 3 || p[0] == 5) { /* HSA_PACKET_TYPE_BARRIER_AND / OR */
        *d = (Dispatch){.signal = ldq_le_p(p + 56)};
        return barrier_ready(s, p, p[0] == 5);
    }
    unsigned dim = lduw_le_p(p + 2);
    if (p[0] != 2 || dim < 1 || dim > 3) {
        return bad_packet(s, packet, ldl_le_p(p));
    }
    *d = (Dispatch){.threads = 1};
    for (unsigned i = 0; i < 3; i++) {
        d->group[i] = lduw_le_p(p + 4 + i * 2);
        d->grid[i] = ldl_le_p(p + 12 + i * 4);
        if (!d->group[i] || !d->grid[i] || d->threads * d->group[i] > MAX_THREADS ||
            (i >= dim && (d->group[i] != 1 || d->grid[i] != 1))) {
            return bad_packet(s, packet, 4 + i * 2);
        }
        d->threads *= d->group[i];
    }
    d->private_bytes = ldl_le_p(p + 24);
    d->lds_bytes = ldl_le_p(p + 28);
    uint64_t object = ldq_le_p(p + 32);
    uint64_t args = ldq_le_p(p + 40);
    d->signal = ldq_le_p(p + 56);
    if (d->private_bytes > MAX_PRIVATE || d->lds_bytes > MAX_LDS ||
        (object & 63) || (d->signal & 63)) {
        return bad_packet(s, packet, 24);
    }
    const uint8_t* kd = dma(s, object, 64, MI_READ);
    if (!kd) {
        return false;
    }
    /* The entry offset is signed and may place code below the descriptor. */
    int64_t offset = ldq_le_p(kd + 16);
    d->entry = object + offset;
    if ((offset < 0 && d->entry > object) || (offset > 0 && d->entry < object)) {
        return bad_packet(s, object, 16);
    }
    d->rsrc1 = ldl_le_p(kd + 48);
    d->rsrc2 = ldl_le_p(kd + 52);
    if ((d->entry & 255) || d->lds_bytes < (uint32_t)ldl_le_p(kd) ||
        d->private_bytes < (uint32_t)ldl_le_p(kd + 4)) {
        return bad_packet(s, object, 16);
    }
    d->private_bytes = (d->private_bytes + 3) & ~3u;
    if (!prepare_sgprs(s, packet, kd, args)) {
        return cmd->status == AEMU_ACCEL_BUSY ? bad_packet(s, object, 56) : false;
    }
    return allocate_waves(s, packet);
}

bool mi300x_complete_signal(AccelDevice* dev, uint64_t addr) {
    MI300X* s = (MI300X*)dev;
    if (!addr) {
        return true;
    }
    uint8_t* p = user_signal(s, addr, MI_WRITE);
    if (!p) {
        return false;
    }
    /* The single CPU and the wave scheduler never execute concurrently. */
    uint64_t mailbox = ldq_le_p(p + 16);
    uint64_t value = ldq_le_p(p + 8) - 1;
    uint32_t event_id = ldl_le_p(p + 24);
    if (mailbox) {
        if (mailbox & 7) {
            return bad_packet(s, mailbox, event_id);
        }
        uint8_t* event = dma(s, mailbox, 8, MI_WRITE);
        if (!event) {
            return false;
        }
        stq_le_p(event, event_id);
    }
    stq_le_p(p + 8, value);
    if (mailbox && s->event && !s->event(s->map_opaque, event_id)) {
        accel_fail(dev, AEMU_ACCEL_DMA_ERROR, event_id, mailbox);
        return false;
    }
    return true;
}

static uint32_t run(AccelDevice* dev) {
    MI300X* s = (MI300X*)dev;
    AccelCommand* cmd = &dev->cmd;
    unsigned budget = 64;
    while (budget--) {
        if (cmd->steps >= s->limit) {
            accel_fail(dev, AEMU_ACCEL_LIMIT, s->insn, s->pc);
            break;
        }
        if (!s->waves && !begin_packet(s)) {
            break;
        }
        if (s->waves) {
            uint32_t ready = s->active & ~s->waiting;
            uint32_t next = ready & (~0u << (s->wave_id + 1));
            s->wave_id = ctz32(next ? next : ready);
            if (!step(s, &s->waves[s->wave_id])) {
                if (cmd->status == AEMU_ACCEL_BUSY) {
                    accel_fail(dev, AEMU_ACCEL_BAD_INSN, s->insn, s->pc);
                }
                break;
            }
            cmd->steps++;
            if (s->active == s->waiting) {
                s->waiting = 0;
            }
            if (s->active || next_group(s)) {
                continue;
            }
        }
        if (!mi300x_complete_signal(dev, s->dispatch.signal)) {
            break;
        }
        release_dispatch(s);
        if (++cmd->completed == cmd->count) {
            accel_complete(dev);
            return 0;
        }
    }
    if (cmd->status == AEMU_ACCEL_BUSY) {
        return 64;
    }
    release_dispatch(s);
    return 0;
}

static void start(AccelDevice* dev) {
    MI300X* s = (MI300X*)dev;
    s->pc = s->insn = 0;
    if (!s->limit) {
        s->limit = AEMU_MI_DEFAULT_LIMIT;
    }
    if (!dev->cmd.count || (dev->cmd.base & 63) ||
        dev->cmd.count - 1 > (UINT64_MAX - dev->cmd.base) / 64) {
        bad_packet(s, dev->cmd.base, dev->cmd.count);
    }
}

static void reset(AccelDevice* dev) {
    MI300X* s = (MI300X*)dev;
    release_dispatch(s);
    s->queue = s->pc = s->wave_id = s->dispatch_id = 0;
    s->limit = AEMU_MI_DEFAULT_LIMIT;
    s->dispatch = (Dispatch){0};
}

static uint32_t read_reg(AccelDevice* dev, unsigned reg) {
    MI300X* s = (MI300X*)dev;
    switch (reg) {
    case AEMU_MI_QUEUE_LO:
        return s->queue;
    case AEMU_MI_QUEUE_HI:
        return s->queue >> 32;
    case AEMU_MI_LIMIT:
        return s->limit ? s->limit : AEMU_MI_DEFAULT_LIMIT;
    case AEMU_MI_PC_LO:
        return s->pc;
    case AEMU_MI_PC_HI:
        return s->pc >> 32;
    case AEMU_MI_WAVE:
        return s->wave_id;
    case AEMU_MI_GROUP_X:
        return s->dispatch.id[0];
    case AEMU_MI_GROUP_Y:
        return s->dispatch.id[1];
    case AEMU_MI_GROUP_Z:
        return s->dispatch.id[2];
    default:
        return 0;
    }
}

static void write_reg(AccelDevice* dev, unsigned reg, uint32_t value) {
    MI300X* s = (MI300X*)dev;
    switch (reg) {
    case AEMU_MI_QUEUE_LO:
    case AEMU_MI_QUEUE_HI:
        io_write_half(&s->queue, reg == AEMU_MI_QUEUE_HI, value);
        break;
    case AEMU_MI_LIMIT:
        s->limit = value ? value : AEMU_MI_DEFAULT_LIMIT;
        break;
    }
}

AccelDevice* mi300x_core_new(MachineState* machine, MIMap* map, MIEvent* event, void* opaque) {
    MI300X* s = calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    accel_init(&s->parent, &mi300x_ops, machine, NULL);
    s->map = map;
    s->event = event;
    s->map_opaque = opaque;
    accel_reset(&s->parent);
    return &s->parent;
}

void mi300x_submit(AccelDevice* dev, uint64_t packet, uint64_t queue, uint64_t index,
                   const MIProgram* program, uint32_t limit) {
    MI300X* s = (MI300X*)dev;

    s->queue = queue;
    s->dispatch_id = index;
    s->limit = limit;
    if (!program) {
        accel_submit(dev, packet, 1);
        return;
    }
    dev->cmd = (AccelCommand){.status = AEMU_ACCEL_BUSY, .base = packet, .count = 1};
    s->pc = s->insn = 0;

    Dispatch* d = &s->dispatch;
    *d = (Dispatch){
        .entry = program->entry,
        .threads = 1,
        .rsrc1 = program->rsrc1,
        .rsrc2 = program->rsrc2,
        .lds_bytes = extract32(program->rsrc2, 15, 9) * 512,
        .num_user = extract32(program->rsrc2, 1, 5),
    };
    if ((d->entry & 255) || d->lds_bytes > MAX_LDS || d->num_user > ARRAY_SIZE(d->user)) {
        bad_packet(s, packet, d->rsrc2);
        return;
    }
    memcpy(d->user, program->user, sizeof(d->user));
    for (unsigned i = 0; i < 3; i++) {
        d->origin[i] = program->origin[i];
        d->group[i] = program->group[i];
        d->grid[i] = program->grid[i];
        if (!d->group[i] || d->group[i] > MAX_THREADS / d->threads || !d->grid[i]) {
            bad_packet(s, packet, i);
            return;
        }
        d->threads *= d->group[i];
    }
    if (!allocate_waves(s, packet)) {
        release_dispatch(s);
    }
}

const AccelOps mi300x_ops = {
    .size = sizeof(MI300X),
    .bridge_id = AEMU_MI300X_ID,
    .reset = reset,
    .destroy = reset,
    .read = read_reg,
    .write = write_reg,
    .start = start,
    .run = run,
};
