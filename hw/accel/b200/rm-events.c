/* Guest-owned GSP system allocations and R620 operational events. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/emu-utils.h"
#include "gb100.h"
#include "rm.h"

/* The guest RM owns the allocation. Preserve GPU-visible page addresses
 * rather than host mappings, which are valid only for the current DMA. */
typedef struct RmMemory {
    uint64_t length;
    unsigned offset, count;
    uint64_t pages[];
} RmMemory;

/* RPC_ALLOC_MEMORY v13_01 and v30_0A share a fixed prefix. The newer
 * wire format adds the PTE granularity and NUMA node before pte_desc. */
uint32_t rm_alloc_memory(PCIDevice* dev, Gsp* g, const uint8_t* p, unsigned len) {
    unsigned desc = g->mctp ? 56 : 48;
    if (len < desc + 8) {
        return NV_ERR_NOT_SUPPORTED;
    }
    uint32_t client = ldl_le_p(p), parent = ldl_le_p(p + 4), handle = ldl_le_p(p + 8);
    uint32_t type = ldl_le_p(p + 12), flags = ldl_le_p(p + 16), offset = ldl_le_p(p + 20);
    uint64_t length = ldq_le_p(p + 32);
    unsigned count = ldl_le_p(p + 40);
    GspObject* owner = rm_lookup(g, client, parent);
    /* Contiguous allocations supply only the first page number. */
    bool contiguous = count == 1 && !(flags & 0xf0);
    if (!owner || owner->type != 0x80 || !handle || rm_lookup(g, client, handle) ||
        type != 0x81 || (flags & 0xf00) || offset >= GSP_PAGE_SIZE || !length ||
        (g->mctp && ldl_le_p(p + 44) != GSP_PAGE_SIZE) ||
        !count || count > UINT16_MAX || (uint32_t)ldl_le_p(p + desc) != (count << 16) ||
        len != desc + 8 + count * 8 || length > UINT32_MAX - offset ||
        (!contiguous && DIV_ROUND_UP(offset + length, GSP_PAGE_SIZE) != count)) {
        return NV_ERR_NOT_SUPPORTED;
    }
    RmMemory* mem = malloc(sizeof(*mem) + count * sizeof(*mem->pages));
    if (!mem) {
        return NV_ERR_NOT_SUPPORTED;
    }
    mem->length = length;
    mem->offset = offset;
    mem->count = count;
    for (unsigned i = 0; i < count; i++) {
        uint64_t page = ldq_le_p(p + desc + 8 + i * 8);
        unsigned size = contiguous ? length + offset : GSP_PAGE_SIZE;
        if (!page || page > UINT64_MAX / GSP_PAGE_SIZE ||
            !pci_dma_map(dev, page * GSP_PAGE_SIZE, size, DMA_RW)) {
            free(mem);
            return NV_ERR_NOT_SUPPORTED;
        }
        mem->pages[i] = page * GSP_PAGE_SIZE;
    }
    GspObject* o = rm_new_object(g, client, parent, handle, type);
    if (!o) {
        free(mem);
        return NV_ERR_NOT_SUPPORTED;
    }
    o->memory = mem;
    qemu_log_mask(CPU_LOG_GB100, "gb100 sysmem client=%#x object=%#x pages=%u bytes=%" PRIu64 "\n",
                  client, handle, count, length);
    return 0;
}

/* Translate fresh for each write, including a record which straddles
 * two noncontiguous pages. The producer publishes PUT only after all
 * record and context bytes have been written. */
static bool store_memory(PCIDevice* dev, const RmMemory* m, uint64_t pos,
                         const uint8_t* p, unsigned len) {
    if (len > m->length || pos > m->length - len) {
        return false;
    }
    pos += m->offset;
    while (len) {
        unsigned index = m->count == 1 ? 0 : pos / GSP_PAGE_SIZE;
        unsigned off = m->count == 1 ? pos : pos % GSP_PAGE_SIZE;
        unsigned n = m->count == 1 ? len : MIN(len, GSP_PAGE_SIZE - off);
        if (!dma_write(&dev->dma, m->pages[index] + off, p, n)) {
            return false;
        }
        pos += n;
        p += n;
        len -= n;
    }
    return true;
}

enum {
    HEADER,
    RECORD,
    VARDATA,
    REGIONS,
    RECORD_SIZE = 104, /* NV_GPU_OPERATIONAL_EVENT_RECORD */
    CONTEXT_ALIGN = 32,
};

/* One device-scoped GOE listener per ring. The binding handle aliases
 * an event in client RM. No guest pointers survive a device callback. */
typedef struct RmEventBuffer {
    RmMemory* memory[REGIONS];
    uint32_t size, count, vardata, records_free, bytes_free;
    uint32_t get, put, vardata_get, vardata_put;
    uint32_t listener;
    uint8_t uuid[16], bind_id;
    bool enabled, pending;
} RmEventBuffer;

void rm_free_resources(Gsp* g, GspObject* o) {
    /* Invalidating dependent bindings prevents a recycled guest handle
     * from receiving events intended for a previous allocation. */
    if (o->memory || o->type == 0x90d0) {
        for (GspObject* obj = g->objects; obj; obj = obj->next) {
            RmEventBuffer* r = obj->ring;
            if (!r || obj->client != o->client) {
                continue;
            }
            if (o->type == 0x90d0 && r->listener == o->handle) {
                r->listener = 0;
                r->pending = false;
            }
            for (unsigned i = 0; o->memory && i < REGIONS; i++) {
                if (r->memory[i] == o->memory) {
                    r->memory[i] = NULL;
                    r->enabled = false;
                }
            }
        }
    }
    free(o->ring);
    free(o->memory);
}

bool rm_alloc_event(Gsp* g, GspObject* o, const uint8_t* p, unsigned len) {
    if (o->type == 0x90d0) {
        if (len != 104 || p[4] != 1 || p[5] || ldq_le_p(p + 32) != UINT64_MAX) {
            return false;
        }
        GspObject* buffer = rm_lookup(g, o->client, ldl_le_p(p));
        RmEventBuffer* r = buffer ? buffer->ring : NULL;
        if (!r || !r->enabled || r->listener || r->size < RECORD_SIZE || p[6] > 50 || p[7] > 30) {
            return false;
        }
        r->listener = o->handle;
        r->bind_id = p[8];
        memcpy(r->uuid, p + 12, sizeof(r->uuid));
        return true;
    }
    if (len != 72 || ldl_le_p(p + 56)) {
        return false;
    }
    GspObject* sub = rm_lookup(g, o->client, ldl_le_p(p + 52));
    RmEventBuffer r = {
        .size = ldl_le_p(p + 16),
        .count = ldl_le_p(p + 20),
        .vardata = ldl_le_p(p + 32),
        .records_free = ldl_le_p(p + 36),
        .bytes_free = ldl_le_p(p + 48),
    };
    if (!sub || sub->type != 0x2080 || r.size < 8 || (r.size & 7) || r.count < 2 ||
        (r.vardata & (CONTEXT_ALIGN - 1)) || r.records_free > r.count || r.bytes_free > r.vardata) {
        return false;
    }
    const uint64_t lengths[] = {32, (uint64_t)r.size * r.count, r.vardata};
    for (unsigned i = 0; i < REGIONS; i++) {
        GspObject* storage = rm_lookup(g, o->client, ldl_le_p(p + 60 + 4 * i));
        if (!storage || !storage->memory || storage->parent != sub->parent ||
            !lengths[i] || lengths[i] > storage->memory->length) {
            return false;
        }
        r.memory[i] = storage->memory;
    }
    o->ring = malloc(sizeof(r));
    if (o->ring) {
        *o->ring = r;
    }
    return o->ring != NULL;
}

/* Client RM consumes the header in system memory and sends the
 * updated GETs back to the producer. The live count excludes drops. */
static unsigned ring_count(const RmEventBuffer* r, unsigned put, unsigned get) {
    return put >= get ? put - get : r->count - get + put;
}

static bool update_count(PCIDevice* dev, const RmEventBuffer* r, unsigned put, unsigned get) {
    uint64_t count = cpu_to_le64(ring_count(r, put, get));
    return r->memory[HEADER] &&
           store_memory(dev, r->memory[HEADER], 8, (const uint8_t*)&count, sizeof(count));
}

bool rm_event_control(PCIDevice* dev, Gsp* g, uint32_t client, uint32_t handle, uint32_t command,
                      const uint8_t* p, unsigned len) {
    GspObject* o = rm_lookup(g, client, handle);
    RmEventBuffer* r = o ? o->ring : NULL;
    if (!r || len != 8) {
        return false;
    }
    uint32_t value = ldl_le_p(p + 4);
    switch (command) {
    case 0x90cd0101: /* ENABLE_EVENTS, keep oldest */
        if (p[0] > 1 || value > 1 ||
            (p[0] && (!value || !r->memory[HEADER] || !r->memory[RECORD] || !r->memory[VARDATA]))) {
            return false;
        }
        r->enabled = p[0];
        return true;
    case 0x90cd0102: /* UPDATE_GET. Vardata may end exactly at the buffer size. */
        if ((uint32_t)ldl_le_p(p) >= r->count || value > r->vardata ||
            !update_count(dev, r, r->put, ldl_le_p(p))) {
            return false;
        }
        r->get = ldl_le_p(p);
        r->vardata_get = value;
        r->pending = false;
        qemu_log_mask(CPU_LOG_GB100, "gb100 event drained client=%#x get=%u bytes=%u\n",
                      client, r->get, r->vardata_get);
        return true;
    default:
        return false;
    }
}

/* Vardata uses byte offsets and never splits a single context at the
 * end of the ring. The low bit marks a context starting at offset 0. */
static unsigned vardata_free(const RmEventBuffer* r) {
    if (r->vardata_get > r->vardata_put) {
        return r->vardata_get - r->vardata_put;
    }
    return r->vardata - r->vardata_put + r->vardata_get;
}

static bool publish(GB100* s, GspObject* buffer, uint8_t* record,
                    const uint8_t* context, unsigned bytes) {
    PCIDevice* dev = &s->pci;
    RmEventBuffer* r = buffer->ring;
    unsigned next = (r->put + 1) % r->count;
    bool wrap = bytes > r->vardata - r->vardata_put;
    unsigned start = wrap ? 0 : r->vardata_put;
    unsigned end = start + bytes;
    /* Keep oldest. Never overwrite unread context bytes, even if record
     * slots are still available. An empty ring may wrap at the end. */
    if (next == r->get || bytes > vardata_free(r) ||
        (wrap && end >= r->vardata_get) || (!wrap && end == r->vardata_get)) {
        return false;
    }
    stl_le_p(record + 4, end | wrap);
    record[55] = r->bind_id;
    memcpy(record + 80, r->uuid, 16);
    uint32_t put = cpu_to_le32(next);
    if (!store_memory(dev, r->memory[VARDATA], start, context, bytes) ||
        !store_memory(dev, r->memory[RECORD], r->put * r->size, record, RECORD_SIZE) ||
        !update_count(dev, r, next, r->get) ||
        !store_memory(dev, r->memory[HEADER], 4, (const uint8_t*)&put, sizeof(put))) {
        return false;
    }
    r->put = next;
    r->vardata_put = end;
    unsigned available = r->count - 1 - ring_count(r, next, r->get);
    if (!r->pending && (available <= r->records_free || vardata_free(r) <= r->bytes_free) &&
        gsp_post_event(dev, &s->gsp, buffer->client, r->listener)) {
        r->pending = true;
        s->gsp.message_irq = true;
        gb100_intr_write(s, TRIGGER, GSP_MESSAGE_VECTOR);
    }
    return true;
}

void gb100_report_error(GB100* s, const GspChannel* c, unsigned xid, uint64_t address) {
    Gsp* g = &s->gsp;
    if (!g->active || !g->mctp || g->suspended) {
        return;
    }
    /* One recoverable engine error with one GPU_LEGACY_XID v1 context.
     * Use an AEMU module signature and Xid as the module-local code. */
    uint8_t context[128] = {0}, record[RECORD_SIZE] = {0};
    int n = snprintf((char*)context + 12, sizeof(context) - 12,
                     "channel=%u engine=%u address=%#" PRIx64, c->cid, c->engine, address);
    if (n < 0 || (unsigned)n >= sizeof(context) - 12) {
        return;
    }
    unsigned bytes = 12 + n + 1;
    stw_le_p(context, 0x8001);
    stw_le_p(context + 2, 0x100);
    stl_le_p(context + 4, bytes - 8);
    stl_le_p(context + 8, xid);
    bytes = ROUND_UP(bytes, CONTEXT_ALIGN);
    uint64_t seq = ++g->event_sequence;
    stw_le_p(record, 17); /* OPERATIONAL_EVENT_GOE */
    stw_le_p(record + 2, 1);
    stq_le_p(record + 8, (UINT64_C(2) << 56) | seq); /* PF GSP originator */
    stq_le_p(record + 16, seq);
    stq_le_p(record + 24, gb100_ptimer(s) / 1000);
    memcpy(record + 32, "AEMU GB100", 10);
    stw_le_p(record + 48, 9); /* ENGINE_ERROR */
    stw_le_p(record + 50, xid);
    record[52] = 30; /* RECOVERABLE */
    stq_le_p(record + 56, seq);
    stl_le_p(record + 64, 1);
    stl_le_p(record + 68, bytes);
    record[76] = 1; /* group size */
    record[96] = 4; /* ENGINE scope */
    record[97] = 2; /* PF_GSP_FW */
    record[98] = c->engine;
    record[101] = 50; /* ERROR */
    for (GspObject* o = g->objects; o; o = o->next) {
        RmEventBuffer* r = o->ring;
        if (r && r->enabled && r->listener) {
            bool ok = publish(s, o, record, context, bytes);
            qemu_log_mask(CPU_LOG_GB100, "gb100 event %s client=%#x xid=%u put=%u bytes=%u\n",
                          ok ? "published" : "dropped", o->client, xid, r->put, r->vardata_put);
        }
    }
}
