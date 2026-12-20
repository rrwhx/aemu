/* Native channel, GR and copy engine semaphore methods. */
#include "qemu/osdep.h"
#include "qemu/emu-utils.h"
#include "gb100.h"

/* Host and C9B5 packets number reductions differently from QMD and GR. */
static bool reduction(Release* r, unsigned op) {
    static const uint8_t operations[] = {MINIMUM, MAXIMUM, XOR, AND, OR, ADD, INC, DEC};
    if (op < ARRAY_SIZE(operations)) {
        r->op = operations[op];
    } else if (op >= 10 && op <= 12) {
        r->op = REDUCE_FADD + op - 10;
    } else {
        return false;
    }
    return true;
}

/* Linux RM's 32-byte semaphore surface holds the threshold at +16.
 * UINT64_MAX denotes no waiter. Validate it before a conditional store. */
static bool publish(GB100* s, GspChannel* c, const Release* r, unsigned vector) {
    uint64_t threshold = 0;
    if (r->trap == TRAP_THRESHOLD) {
        if ((r->address & 7) || r->address > UINT64_MAX - 24) {
            return false;
        }
        const uint8_t* wait = gb100_channel_map(s, c, r->address + 16, 8, DMA_READ);
        if (!wait) {
            return false;
        }
        threshold = ldq_le_p(wait);
    }
    uint64_t value = r->payload;
    if (r->size) {
        if (r->address & (r->size - 1)) {
            return false;
        }
        DMAAccess access = r->op == EXCHANGE ? DMA_WRITE : DMA_RW;
        uint8_t* p = gb100_channel_map(s, c, r->address, r->size, access);
        if (!p) {
            return false;
        }
        uint64_t timestamp = 0;
        if (r->size == 16) {
            timestamp = gb100_ptimer(s);
        }
        value = b200_release_store(p, r, timestamp);
        qemu_log_mask(CPU_LOG_GB100, "gb100 %s va=%#" PRIx64 " value=%#" PRIx64 "\n",
                      r->size == 16 ? "report" : "semaphore", r->address, value);
    } else if (r->trap == TRAP_THRESHOLD) {
        const uint8_t* p = gb100_channel_map(s, c, r->address, 8, DMA_READ);
        if (!p) {
            return false;
        }
        value = ldq_le_p(p);
    }
    if (r->trap == TRAP_ALWAYS ||
        (r->trap == TRAP_THRESHOLD && threshold != UINT64_MAX && value >= threshold)) {
        if (vector == GSP_CE0_STALL_VECTOR || vector == GSP_CE1_STALL_VECTOR) {
            c->wait_vector = vector;
        }
        gb100_intr_write(s, TRIGGER, vector);
    }
    return true;
}

static bool acquire(GB100* s, GspChannel* c, uint64_t addr, uint64_t value, unsigned size, unsigned op) {
    if (addr & (size - 1)) {
        return false;
    }
    const uint8_t* p = gb100_channel_map(s, c, addr, size, DMA_READ);
    if (!p) {
        return false;
    }
    uint64_t v = ldn_le_p(p, size);
    switch (op) {
    case 0:
        c->waiting = v != value;
        break;
    case 2:
        c->waiting = v < value;
        break;
    case 3:
        c->waiting = size == 8 ? (int64_t)(v - value) < 0 : (int32_t)(v - value) < 0;
        break;
    case 4:
        c->waiting = !(v & value);
        break;
    case 5:
        c->waiting = (v | value) == (size == 8 ? UINT64_MAX : UINT32_MAX);
        break;
    default:
        return false;
    }
    return true;
}

bool gb100_host_sem(GB100* s, GspChannel* c, uint32_t command) {
    bool wide = command & (1u << 24);
    unsigned op = command & 7;
    Release r = {
        .address = ((uint64_t)c->sem[1] << 32) | c->sem[0],
        .payload = c->sem[2] | (wide ? (uint64_t)c->sem[3] << 32 : 0),
        .size = wide ? 8 : 4,
        .op = EXCHANGE,
        .sign = !(command >> 31),
        .payload64 = wide,
    };
    if (op == 1 || op == 6) {
        unsigned fn = extract32(command, 27, 4);
        if ((command & ~0xfb100007u) || (op == 6 && (fn >= 8 || !reduction(&r, fn)))) {
            return false;
        }
        if (command & (1u << 25)) {
            r.size = 16;
        }
        return publish(s, c, &r, 0);
    }
    return !(command & ~0x01001007u) && acquire(s, c, r.address, r.payload, r.size, op);
}

bool gb100_grid_release(void* opaque, const Release* r) {
    ComputeContext* ctx = opaque;
    return publish(ctx->gpu, ctx->channel, r, GSP_GR_NONSTALL_VECTOR);
}

bool gb100_compute_report(GB100* s, GspChannel* c, unsigned method, uint32_t command) {
    Release r = {.op = EXCHANGE};
    unsigned op = command & 3;
    if (method == 0x1b0c) {
        if ((command & ~0x101e0e0fu) || (command & (1u << 18)) || (op && op != 3)) {
            return false;
        }
        r.address = (uint64_t)c->report[0] << 32 | c->report[1];
        r.payload = c->report[2];
        r.size = (command & (1u << 28)) ? 4 : 16;
        r.sign = command & (1u << 17);
        if (command & 8) {
            r.op = (command >> 9) & 7;
        }
        if (command & (1u << 19)) {
            r.trap = TRAP_THRESHOLD;
        } else if (op == 3 || (command & (1u << 20))) {
            r.trap = TRAP_ALWAYS;
        }
    } else {
        unsigned format = (command >> 3) & 3;
        unsigned trap = (command >> 13) & 3;
        if (command & ~0x77ffu || format == 3 || trap > TRAP_THRESHOLD) {
            return false;
        }
        r.address = (uint64_t)gr_state(c, 0x164) << 32 | gr_state(c, 0x160);
        r.payload = gr_state(c, 0x158);
        r.payload64 = command & (1u << 12);
        if (r.payload64) {
            r.payload |= (uint64_t)gr_state(c, 0x15c) << 32;
        }
        if (op == 1) {
            return !c->macro.param && acquire(s, c, r.address, r.payload, format == 1 ? 4 : 8, 0);
        }
        r.size = format ? 4 * format : 16;
        r.sign = command & (1u << 10);
        if (command & 64) {
            r.op = (command >> 7) & 7;
        }
        r.trap = trap ? trap : (op == 3 || (command & 4)) ? TRAP_ALWAYS
                                                          : TRAP_NONE;
    }
    if (op == 3) {
        r.size = 0;
    }
    return publish(s, c, &r, GSP_GR_NONSTALL_VECTOR);
}

bool gb100_copy_release(GB100* s, GspChannel* c, uint32_t flags) {
    bool wide = flags & (1u << 27);
    bool block = flags & CE_BLOCKING_INTERRUPT;
    unsigned type = (flags >> 3) & 3;
    Release r = {
        .address = (uint64_t)c->release[0] << 32 | c->release[1],
        .payload = c->release[2] | (wide ? (uint64_t)c->release[3] << 32 : 0),
        .op = EXCHANGE,
        .sign = !(flags & (1u << 18)),
        .payload64 = wide,
    };
    if (type) {
        r.size = type == 2 ? 16 : wide ? 8
                                       : 4;
        if ((flags & (1u << 19)) && !reduction(&r, extract32(flags, 14, 4))) {
            return false;
        }
    }
    if (type == 3) {
        r.trap = TRAP_THRESHOLD;
    } else if (block || (flags & CE_NONBLOCKING_INTERRUPT)) {
        r.trap = TRAP_ALWAYS;
    }
    const GspEngine* ce = gb100_copy_engine(c->engine);
    return publish(s, c, &r, block ? ce->stall : ce->nonstall);
}
