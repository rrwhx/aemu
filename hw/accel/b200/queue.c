/* Native PCAS submissions, QMD dependencies and queue dispatch. */
#include "qemu/osdep.h"
#include "qemu/emu-utils.h"
#include "gb100.h"
#include "capture.h"

#ifdef CONFIG_STAT
#include <zlib.h>
#endif

static bool reject_qmd(GspChannel* c, uint64_t addr, const char* reason) {
    qemu_log_mask(CPU_LOG_GB100, "gb100 QMD reject channel=%#x addr=%#" PRIx64 " reason=%s\n", c->owner->handle, addr, reason);
    return false;
}

typedef struct QmdNode {
    uint64_t addr;
    QmdHeader header;
    /* Queue QMDs count pending producer signals separately from the
     * dependencies of ordinary grid QMDs. */
    uint32_t entries, capacity, get, outer_get, outer_put;
    bool overflow, sticky, running;
    uint8_t batch_log2;
} QmdNode;

enum { QMD_LAUNCH_LIMIT = 65536 };

/* Indices survive growth. Zero terminates every list. Each allocated
 * slot also holds one hash bucket, independent of its own QMD address. */
typedef struct QmdSlot {
    QmdNode job;
    unsigned bucket, chain, next;
} QmdSlot;

static unsigned* qmd_bucket(QmdQueue* q, uint64_t addr) {
    /* Mix page numbers as well as 256-byte offsets for page-strided graphs. */
    uint64_t key = (addr >> 8) ^ (addr >> 12) ^ (addr >> 28);
    return &q->slots[1 + (key & (q->size - 1))].bucket;
}

static void index_qmd(QmdQueue* q, unsigned i) {
    QmdSlot* slot = &q->slots[i];
    unsigned* bucket = qmd_bucket(q, slot->job.addr);
    slot->chain = *bucket;
    *bucket = i;
}

static unsigned* qmd_chain(QmdQueue* q, uint64_t addr) {
    unsigned* link = qmd_bucket(q, addr);
    while (*link && q->slots[*link].job.addr != addr) {
        link = &q->slots[*link].chain;
    }
    return link;
}

static QmdSlot* find_qmd(QmdQueue* q, uint64_t addr) {
    unsigned i = q->size ? *qmd_chain(q, addr) : 0;
    return i ? &q->slots[i] : NULL;
}

static bool grow_queue(QmdQueue* q) {
    if (q->size == QMD_LAUNCH_LIMIT) {
        return false;
    }
    unsigned old = q->size, size = old ? old * 2 : 8;
    QmdSlot* slots = realloc(q->slots, (size + 1) * sizeof(*slots));
    if (!slots) {
        return false;
    }
    q->slots = slots;
    q->size = size;
    for (unsigned i = 1; i <= size; i++) {
        slots[i].bucket = 0;
    }
    /* Growth only happens when all existing slots are occupied. */
    for (unsigned i = 1; i <= old; i++) {
        index_qmd(q, i);
    }
    for (unsigned i = size; i > old; i--) {
        slots[i].job.addr = 0;
        slots[i].next = q->free;
        q->free = i;
    }
    return true;
}

static bool qmd_ready(const QmdNode* job) {
    return !job->running && !job->header.wait && !job->header.held &&
           !job->header.depends && (!job->capacity || job->entries);
}

static bool publish_qmd(GspChannel* c, QmdSlot* slot, const QmdNode* job) {
    QmdQueue* q = &c->queue;
    if (!slot) {
        if (!q->free && !grow_queue(q)) {
            return reject_qmd(c, job->addr, "queue-full");
        }
        unsigned i = q->free;
        slot = &q->slots[i];
        q->free = slot->next;
        slot->job = *job;
        index_qmd(q, i);
    }
    if (qmd_ready(job)) {
        unsigned i = slot - q->slots;
        slot->next = 0;
        if (q->head) {
            q->slots[q->tail].next = i;
        } else {
            q->head = i;
        }
        q->tail = i;
    }
    return true;
}

static void dequeue_qmd(QmdQueue* q) {
    q->head = q->slots[q->head].next;
    if (!q->head) {
        q->tail = 0;
    }
}

/* A drained queue stays indexed until INVALIDATE or a fresh COPY.
 * Producers can then wake it without losing the next consumer index. */
static void retire_qmd(QmdQueue* q, QmdSlot* slot) {
    unsigned i = slot - q->slots;
    *qmd_chain(q, slot->job.addr) = slot->chain;
    slot->job.addr = 0;
    slot->next = q->free;
    q->free = i;
}

/* Submission may run before the channel has a compute context. Use
 * the channel's mappings here and shader permissions at dispatch. */
typedef struct ChannelReader {
    GB100* gpu;
    GspChannel* channel;
} ChannelReader;

static uint8_t* map_submission(void* opaque, uint64_t addr, unsigned bytes, DMAAccess access) {
    const ChannelReader* reader = opaque;
    return gb100_channel_map(reader->gpu, reader->channel, addr, bytes, access);
}

static bool read_submission(GB100* s, GspChannel* c, uint64_t addr, uint8_t* dst, unsigned bytes) {
    ChannelReader reader = {s, c};
    return b200_read_pages(map_submission, &reader, addr, dst, bytes);
}

/* Queue-specific payload. The ordinary QMD header owns the dependency
 * counter and REQUIRE_SCHEDULING_PCAS for queues as well as grids. */
static bool read_queue(QmdNode* job, const uint8_t* q) {
    bool v41 = job->header.version == 0x41;
    unsigned slots = extract32(ldl_le_p(q + (v41 ? 4 : 20)), 0, 25);
    unsigned batch = q[v41 ? 267 : 324] & 31;
    uint32_t get = ldl_le_p(q + 8), put = ldl_le_p(q + 12);
    /* INNER_GET and INNER_PUT are 31-bit counters with separate
     * overflow flags. Only the payload index wraps at the ring size. */
    unsigned entries = (put - get) & INT32_MAX;
    if (!slots || (slots & (slots - 1)) || (1u << batch) > slots ||
        entries > slots || (ldl_le_p(q + (v41 ? 0 : 16)) & ~(v41 ? 0x707fffffu : 0x407fffffu))) {
        return false;
    }
    job->capacity = slots;
    job->batch_log2 = batch;
    job->get = get & INT32_MAX;
    job->entries = entries;
    job->overflow = get >> 31;
    job->sticky = put >> 31;
    job->outer_put = ldl_le_p(q + 376) & INT32_MAX;
    job->outer_get = ldl_le_p(q + 380) & INT32_MAX;
    return true;
}

/* Reserve entries at dispatch and return credit on successful completion.
 * Publish both 31-bit cursors and the hardware mirrors. Map all fields
 * before the first write, including on a page-straddling descriptor. */
static bool queue_writeback(GB100* s, GspChannel* c, const QmdNode* job) {
    unsigned mirror = job->header.version == 0x41 ? 20 : 328;
    uint8_t* inner = gb100_channel_map(s, c, job->addr + 8, 8, DMA_WRITE);
    uint8_t* hw = gb100_channel_map(s, c, job->addr + mirror, 8, DMA_WRITE);
    uint8_t* outer = gb100_channel_map(s, c, job->addr + 376, 8, DMA_WRITE);
    if (!inner || !hw || !outer) {
        return reject_qmd(c, job->addr, "queue-writeback");
    }
    uint32_t put = (job->get + job->entries) & INT32_MAX;
    uint32_t full = (uint32_t)job->overflow << 31;
    uint32_t sticky = (uint32_t)job->sticky << 31;
    stl_le_p(hw, job->get);
    stl_le_p(hw + 4, put);
    stl_le_p(inner + 4, put | sticky);
    stl_le_p(inner, job->get | full);
    stl_le_p(outer, job->outer_put | full);
    stl_le_p(outer + 4, job->outer_get | sticky);
    return true;
}

static bool same_context(const GspChannel* c, const GspChannel* source) {
    return !c->failed && c->owner->client == source->owner->client &&
           source->owner->va && c->owner->va == source->owner->va;
}

/* A dependency names a QMD by GPU VA. Only forward it to an existing
 * cached node in the same client and address space. A COPY always binds
 * locally, and a local node takes precedence over remote aliases. */
static GspChannel* dependency_owner(Gsp* g, GspChannel* source, uint64_t addr) {
    GspChannel* target = NULL;
    for (GspChannel* c = g->channels; c; c = c->next) {
        if (c == source || !same_context(c, source) || !find_qmd(&c->queue, addr)) {
            continue;
        }
        if (target) {
            return NULL;
        }
        target = c;
    }
    return target ? target : source;
}

/* One-shot functional latch. An arrival wakes the current waiters in
 * a client's address space. With no waiter, retain one pending signal.
 * Reusing the ID after an acquire requires a new arrival. */
typedef struct QmdLatch {
    struct QmdLatch* next;
    uint32_t client, id;
} QmdLatch;

void gb100_free_latches(GspAddressSpace* va) {
    while (va->latches) {
        QmdLatch* latch = va->latches;
        va->latches = latch->next;
        free(latch);
    }
}

static QmdLatch** find_latch(const GspObject* owner, uint32_t id) {
    QmdLatch** link = &owner->va->latches;
    while (*link && ((*link)->client != owner->client || (*link)->id != id)) {
        link = &(*link)->next;
    }
    return link;
}

static void acquire_latch(GspChannel* c, QmdHeader* header) {
    QmdLatch** link = find_latch(c->owner, header->wait_id);
    if (*link) {
        QmdLatch* latch = *link;
        *link = latch->next;
        header->wait = false;
        free(latch);
    }
}

static bool arrive_latch(Gsp* g, GspChannel* source, uint32_t id) {
    bool matched = false;
    for (GspChannel* c = g->channels; c; c = c->next) {
        if (!same_context(c, source)) {
            continue;
        }
        for (unsigned i = 1; i <= c->queue.size; i++) {
            QmdSlot* slot = &c->queue.slots[i];
            QmdHeader* h = &slot->job.header;
            if (slot->job.addr && h->wait && h->wait_id == id) {
                h->wait = false;
                matched = true;
                if (!publish_qmd(c, slot, &slot->job)) {
                    return false;
                }
            }
        }
    }
    if (!matched) {
        QmdLatch** link = find_latch(source->owner, id);
        if (!*link) {
            *link = calloc(1, sizeof(**link));
            if (!*link) {
                return false;
            }
            (*link)->client = source->owner->client;
            (*link)->id = id;
        }
    }
    return true;
}

static void update_reference(GspChannel* c, uint16_t control, bool complete) {
    if (control & (complete ? 0x8000 : 0x4000)) {
        unsigned id = (control >> 8) & 63;
        int delta = (control & 255) + 1;
        c->counters[id] += complete ? -delta : delta;
    }
}

enum { COPY_HELD = 16,
       ADD_DEPENDENCY };

/* Keep PCAS scheduling distinct from grid completion. Graph nodes may
 * be uploaded before their predecessor, and a counter may have multiple
 * incoming edges. Only a ready node can become a compute launch. */
static bool submit_qmd(GB100* s, GspChannel* c, uint64_t addr, unsigned action) {
    GspChannel* issuer = c;
    if (!addr) {
        return reject_qmd(c, addr, "zero-address");
    }
    QmdSlot* slot = find_qmd(&c->queue, addr);
    bool copy = action == QMD_COPY || action == COPY_HELD;
    if (!slot && !copy) {
        GspChannel* owner = dependency_owner(&s->gsp, c, addr);
        if (!owner) {
            return reject_qmd(c, addr, "ambiguous-owner");
        }
        c = owner;
        slot = find_qmd(&c->queue, addr);
    }
    QmdNode incoming = {0};
    QmdNode* job = slot ? &slot->job : &incoming;
    bool ready = slot && qmd_ready(job);
    if (ready && action != QMD_INCREMENT) {
        /* Duplicate edges can target a node already on the ready list. */
        return action == QMD_SCHEDULE || reject_qmd(c, addr, "already-ready");
    }
    if (copy && job->running) {
        return reject_qmd(c, addr, "copy-running");
    }
    if (!slot || copy) {
        uint8_t q[AEMU_B200_QMD_SIZE];
        if ((addr & 255) || !read_submission(s, c, addr, q, sizeof(q))) {
            return reject_qmd(c, addr, "unmapped");
        }
        QmdHeader header;
        if (!b200_qmd_header(&header, q, (uint8_t)gr_state(c, 0x288))) {
            return reject_qmd(c, addr, "header");
        }
        /* Only PCAS follows links. The direct interface rejects even
         * an enabled link with no target as an unsupported operation. */
        for (unsigned i = 0; i < ARRAY_SIZE(header.link); i++) {
            QmdLink link = header.link[i];
            if (!link.enabled) {
                continue;
            }
            if (!link.addr) {
                return reject_qmd(c, addr, "zero-link");
            }
            if (link.action != QMD_INCREMENT && link.action != QMD_SCHEDULE &&
                link.action != QMD_COPY && link.action != QMD_DECREMENT) {
                return reject_qmd(c, addr, "link-action");
            }
        }
        header.held |= action == COPY_HELD;
        *job = (QmdNode){.addr = addr, .header = header};
        if (!header.type && !read_queue(job, q)) {
            return reject_qmd(c, addr, "queue-layout");
        }
    }
    if (action == QMD_INCREMENT) {
        if (!job->capacity) {
            return reject_qmd(c, addr, "queue-put");
        }
        /* An incoming edge may update a queue on a different channel
         * in the same VA space. Charge faults to the issuing channel
         * and leave the consumer's cached cursors intact on failure. */
        QmdNode next = *job;
        if (next.entries == next.capacity) {
            next.overflow = next.sticky = true;
        } else {
            ++next.entries;
            next.outer_put = (next.outer_put + 1) & INT32_MAX;
        }
        if (!queue_writeback(s, issuer, &next)) {
            return false;
        }
        *job = next;
        if (ready) {
            return true;
        }
    } else if (action == ADD_DEPENDENCY) {
        if (job->header.depends == UINT16_MAX) {
            return reject_qmd(c, addr, "dependency-overflow");
        }
        ++job->header.depends;
    } else if (action == QMD_DECREMENT) {
        if (!job->header.depends) {
            return reject_qmd(c, addr, "dependency-underflow");
        }
        /* A dependency edge is the scheduling signal for a join node.
         * It becomes runnable when its final incoming edge completes. */
        job->header.depends--;
        job->header.held = false;
    } else if (action == QMD_SCHEDULE) {
        job->header.held = false;
    }
    if ((!slot || copy) && job->header.wait) {
        acquire_latch(c, &job->header);
    }
    if (!publish_qmd(c, slot, job)) {
        return false;
    }
    qemu_log_mask(CPU_LOG_GB100_CMD, "gb100 QMD submit channel=%#x addr=%#" PRIx64 " action=%u held=%u depends=%u ready=%u next=%#" PRIx64 "/%u,%#" PRIx64 "/%u\n",
                  c->owner->handle, addr, action, job->header.held, job->header.depends, qmd_ready(job),
                  job->header.link[0].addr, job->header.link[0].action, job->header.link[1].addr, job->header.link[1].action);
    return true;
}

/* Host methods and device graph launches use the same PCAS actions.
 * Only a host submission starts a new launch budget. */
bool gb100_signal_qmd(GB100* s, GspChannel* c, uint64_t addr, unsigned action) {
    if ((action & ~0x00ffff00u) == 13) { /* INCREMENT_CWD_REF_COUNTER */
        unsigned id = (action >> 8) & 63;
        c->counters[id] += (action >> 14) + 1;
        return true;
    }
    switch (action) {
    case 0: /* NOP */
    case 8: /* PREFETCH alone never makes a grid runnable. */
        return true;
    case 1: { /* INVALIDATE releases a cached QMD after its last user. */
        QmdSlot* slot = find_qmd(&c->queue, addr);
        if (slot) {
            if (slot->job.running || qmd_ready(&slot->job)) {
                return reject_qmd(c, addr, "invalidate-ready");
            }
            retire_qmd(&c->queue, slot);
        }
        return true;
    }
    case 2:
    case 9:
        return submit_qmd(s, c, addr, QMD_SCHEDULE);
    case 3:
    case 10:
        return submit_qmd(s, c, addr, QMD_COPY);
    case 11:
        return submit_qmd(s, c, addr, COPY_HELD);
    case 12:
        return submit_qmd(s, c, addr, ADD_DEPENDENCY);
    case 6:
        return submit_qmd(s, c, addr, QMD_INCREMENT);
    case 7:
        return submit_qmd(s, c, addr, QMD_DECREMENT);
    default:
        return reject_qmd(c, addr, "signal-action");
    }
}

bool gb100_sm_ring_doorbell(void* opaque, uint64_t payload) {
    ComputeContext* ctx = opaque;
    b200_capture_abort(&ctx->engine, "device launch");
    uint64_t addr = (uint64_t)(uint32_t)payload << 8;
    unsigned action = payload >> 32;
    qemu_log_mask(CPU_LOG_GB100, "gb100 device PCAS channel=%#x addr=%#" PRIx64 " action=%u\n",
                  ctx->channel->owner->handle, addr, action);
    return gb100_signal_qmd(ctx->gpu, ctx->channel, addr, action);
}

bool gb100_complete_qmd(GB100* s, GspChannel* c) {
    unsigned count = c->context->engine.context.queue_entries;
    if (count) {
        QmdSlot* slot = find_qmd(&c->queue, c->active_qmd);
        if (!slot || !slot->job.running || slot->job.entries < count) {
            return reject_qmd(c, c->active_qmd, "queue-completion");
        }
        QmdNode* job = &slot->job;
        job->entries -= count;
        job->get = (job->get + count) & INT32_MAX;
        job->outer_get = (job->outer_get + count) & INT32_MAX;
        job->overflow = job->running = false;
        if (!queue_writeback(s, c, job) || !publish_qmd(c, slot, job)) {
            return false;
        }
    }
    /* A failed queue writeback cannot wake dependent work. */
    update_reference(c, c->active.reference, true);
    if (c->active.arrive && !arrive_latch(&s->gsp, c, c->active.arrive_id)) {
        return false;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(c->active.link); i++) {
        QmdLink link = c->active.link[i];
        if (link.addr && !submit_qmd(s, c, link.addr, link.action)) {
            return false;
        }
    }
    return true;
}

bool gb100_schedule_grid(GB100* s, GspChannel* c) {
    ComputeContext* ctx = c->context;
    QmdSlot* first = &c->queue.slots[c->queue.head];
    QmdNode* job = &first->job;
    if (++c->launched > QMD_LAUNCH_LIMIT) {
        return reject_qmd(c, job->addr, "launch-limit");
    }
    uint64_t addr = job->addr;
    unsigned version = job->header.version;
    c->active = job->header;
    B200* sm = &ctx->engine;
    sm->context.queue_entries = 0;
    if (job->capacity) {
        unsigned count = MIN(job->entries, 1u << job->batch_log2);
        sm->context.queue_entries = count;
        sm->context.queue_index = job->get & (job->capacity - 1);
        job->running = true;
        c->active_qmd = job->addr;
        dequeue_qmd(&c->queue);
        qemu_log_mask(CPU_LOG_GB100, "gb100 queue channel=%#x addr=%#" PRIx64 " index=%u entries=%u\n", c->owner->handle, addr, sm->context.queue_index, count);
    } else {
        dequeue_qmd(&c->queue);
        retire_qmd(&c->queue, first);
    }
    c->running = true;
    sm->context.qmd_version = version;
    /* A channel may use a generic address window programmed by a
     * different channel sharing its VA space. Snapshot it at dispatch. */
    sm->context.shared_window = c->owner->va->shared_window;
    sm->context.local_window = c->owner->va->local_window;
    sm->context.sampler_pool = gr_address(c, 0x155c);
    sm->context.sampler_limit = gr_state(c, 0x1564);
    sm->context.image_pool = gr_address(c, 0x1574);
    sm->context.image_limit = gr_state(c, 0x157c);
    accel_submit(&sm->parent, addr, 1);
    if (sm->parent.cmd.status == AEMU_ACCEL_BUSY || sm->parent.cmd.status == AEMU_ACCEL_DONE) {
        update_reference(c, c->active.reference, false);
    }
    if (sm->grid.null_grid && sm->parent.cmd.status == AEMU_ACCEL_DONE) {
        qemu_log_mask(CPU_LOG_GB100_CMD, "gb100 QMD empty channel=%#x addr=%#" PRIx64 "\n",
                      c->owner->handle, addr);
        return gb100_finish_grid(s, c);
    }
    if (sm->parent.cmd.status != AEMU_ACCEL_BUSY) {
        const AccelCommand* cmd = &sm->parent.cmd;
        qemu_log_mask(CPU_LOG_GB100, "gb100 QMD reject channel=%#x addr=%#" PRIx64 " version=%#x error=%u detail=%#x fault=%#" PRIx64 " pc=%#" PRIx64 " grid=%ux%ux%u block=%ux%ux%u cb0=%u shared=%u\n",
                      c->owner->handle, addr, version, cmd->error, cmd->detail, cmd->fault,
                      sm->grid.entry, sm->grid.shape.dim[0], sm->grid.shape.dim[1], sm->grid.shape.dim[2],
                      sm->grid.shape.block[0], sm->grid.shape.block[1], sm->grid.shape.block[2],
                      sm->grid.bank[0].size, sm->grid.shared_size);
        if (cmd->error == AEMU_ACCEL_DMA_ERROR && ctx->fault_type) {
            gb100_channel_fault(s, c, 31, cmd->fault);
        }
        return false;
    }
#ifdef CONFIG_STAT
    if (qemu_loglevel_mask(CPU_LOG_GB100)) {
        /* A short code fingerprint correlates a relocated kernel with
         * its CUBIN text. Never fault the launch on a diagnostic read. */
        uint8_t code[256];
        ctx->code_crc = b200_read_pages(gb100_probe_map, ctx, sm->grid.entry, code, sizeof(code)) ? crc32(0, code, sizeof(code)) : 0;
        ctx->host_ns = 0;
    }
#endif
    b200_native_begin(sm);
    if (sm->capture) {
        for (GspChannel* other = s->gsp.channels; other; other = other->next) {
            if (other != c && (other->running || other->blit_flags)) {
                b200_capture_abort(sm, "concurrent GPU work");
                break;
            }
        }
    }
    qemu_log_mask(CPU_LOG_GB100, "gb100 QMD=%x launch pc=%#" PRIx64 " grid=%ux%ux%u block=%ux%ux%u cluster=%ux%ux%u channel=%#x client=%#x\n",
                  version, sm->grid.entry, sm->grid.shape.dim[0], sm->grid.shape.dim[1], sm->grid.shape.dim[2],
                  sm->grid.shape.block[0], sm->grid.shape.block[1], sm->grid.shape.block[2],
                  sm->grid.shape.cluster[0], sm->grid.shape.cluster[1], sm->grid.shape.cluster[2],
                  c->owner->handle, c->owner->client);
    return true;
}
