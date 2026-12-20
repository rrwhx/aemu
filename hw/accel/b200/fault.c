/* Replayable faults, cancellation and UVM notifications. */
#include "qemu/osdep.h"
#include "qemu/emu-utils.h"
#include "gb100.h"

/* UVM submits replay and cancellation through the same MEM_OP packet
 * as a TLB invalidate. The next callback discards the old translations. */
bool gb100_replay_faults(GB100* s, const GspChannel* c, uint32_t data) {
    unsigned action = (c->memop[2] >> 2) & 7;
    if (!action) {
        return true;
    }
    if (action > 5) {
        return false;
    }
    uint64_t page = ((uint64_t)c->memop[1] << 32) | (c->memop[0] & 0xfffff000u);
    uint64_t pdb = ((uint64_t)(data & 0x7ffffff) << 32) | (c->memop[2] & 0xfffff000u);
    for (GspChannel* channel = s->gsp.channels; channel; channel = channel->next) {
        ChannelFault* fault = &channel->fault;
        if (!fault->posted) {
            continue;
        }
        if (action == 5 && (pdb != gsp_pdb(channel->owner->va) ||
                            page != (fault->address & ~UINT64_C(4095)))) {
            continue;
        }
        if (action == 3 && (c->memop[0] & 0x7ff)) {
            continue; /* One GPC and one TLB client. */
        }
        qemu_log_mask(CPU_LOG_GB100, "gb100 %s channel=%#x addr=%#" PRIx64 "\n",
                      action <= 2 ? "replay" : "cancel", channel->owner->handle, fault->address);
        if (channel->running && action <= 2) {
            B200* sm = &channel->context->engine;
            AccelCommand* cmd = &sm->parent.cmd;
            cmd->status = AEMU_ACCEL_BUSY;
            cmd->error = cmd->detail = 0;
            cmd->fault = 0;
            sm->vm.retry_access = 0;
        } else if (!channel->running && action > 2) {
            gb100_channel_fault(s, channel, 31, fault->address);
        }
        *fault = (ChannelFault){0};
    }
    return true;
}

/* C369 entries are committed with VALID last. Retain a fault locally
 * if the ring fills. Never overwrite an entry still owned by UVM. */
static bool publish_fault(GB100* s, GspChannel* c) {
    Gsp* g = &s->gsp;
    ChannelFault* fault = &c->fault;
    unsigned offset = g->fault_put * FAULT_ENTRY_BYTES;
    unsigned next = (g->fault_put + 1) % FAULT_ENTRIES;
    if (next == g->fault_get) {
        return true;
    }
    uint8_t* p = gsp_map_page(&s->pci, g->fault_buffer[offset / GSP_PAGE_SIZE], DMA_WRITE);
    if (!p) {
        return false;
    }
    p += offset % GSP_PAGE_SIZE;
    unsigned access = fault->access == DMA_READ ? 0 : fault->access == DMA_WRITE ? 1
                                                                                 : 2;
    unsigned engine = c->running ? gb100_engines[ENGINE_GR].replay : gb100_copy_engine(c->engine)->replay;
    stq_le_p(p, c->instance);
    stq_le_p(p + 8, fault->address & ~UINT64_C(4095));
    stq_le_p(p + 16, gb100_ptimer(s));
    stl_le_p(p + 24, engine);
    stl_le_p(p + 28, 0xc0000080u | (access << 16) | fault->type);
    fault->posted = true;
    g->fault_put = next;
    qemu_log_mask(CPU_LOG_GB100, "gb100 page fault channel=%#x addr=%#" PRIx64 " type=%u access=%u put=%u\n", c->owner->handle, fault->address, fault->type, access, next);
    gb100_intr_write(s, TRIGGER, GSP_FAULT_VECTOR);
    return true;
}

bool gb100_post_fault(GB100* s, GspChannel* c, uint64_t addr, DMAAccess access, unsigned type) {
    if (!access || !type || !c->instance || !s->gsp.fault_buffer[0]) {
        return false;
    }
    c->fault = (ChannelFault){.address = addr, .access = access, .type = type};
    if (!publish_fault(s, c)) {
        c->fault = (ChannelFault){0};
        return false;
    }
    return true;
}

void gb100_fault_get(GB100* s, unsigned get) {
    s->gsp.fault_get = get;
    for (GspChannel* c = s->gsp.channels; c; c = c->next) {
        if (c->fault.access && !c->fault.posted && !publish_fault(s, c)) {
            gb100_channel_fault(s, c, 31, c->fault.address);
        }
    }
    if (s->gsp.fault_put != get) {
        gb100_intr_write(s, TRIGGER, GSP_FAULT_VECTOR);
    }
}

/* The guest owns the C365 notification ring. A GET write rearms a
 * level that the service routine may have acknowledged while busy. */
uint32_t gb100_access_read(Gsp* g, unsigned off) {
    AccessBuffer* b = &g->access[off / ACCESS_STRIDE];
    switch (off % ACCESS_STRIDE) {
    case 0:
        return b->config;
    case 8:
        return b->lo;
    case 12:
        return b->hi;
    case 16:
        return GSP_ACCESS_ENTRIES;
    case 20:
        return b->get;
    case 24:
        return b->put;
    /* PUSHED means the notification pipeline is empty. RM polls it
     * after disabling a buffer, including when no record was emitted. */
    case 28:
        return b->info | 2;
    default:
        return 0;
    }
}

void gb100_access_write(GB100* s, unsigned off, uint32_t data) {
    AccessBuffer* b = &s->gsp.access[off / ACCESS_STRIDE];
    qemu_log_mask(CPU_LOG_GB100_CMD, "gb100 access register=%#x value=%#x\n", off, data);
    switch (off % ACCESS_STRIDE) {
    case 0:
        b->config = data;
        memset(b->counters, 0, sizeof(b->counters));
        break;
    case 8:
        b->lo = data;
        break;
    case 12:
        b->hi = data;
        break;
    case 20:
        data &= GSP_ACCESS_ENTRIES - 1;
        if (data != b->get && data == b->put) {
            qemu_log_mask(CPU_LOG_GB100, "gb100 access drained buffer=%u get=%u\n",
                          off / ACCESS_STRIDE, data);
        }
        b->get = data;
        b->info = 0;
        if (b->get != b->put && (b->lo & 1)) {
            gb100_intr_write(s, TRIGGER, GSP_ACCESS_VECTOR);
        }
        break;
    }
}

void gb100_clear_access(Gsp* g, uint32_t command, uint32_t tag) {
    unsigned mode = command & 3;
    if (mode == 1 || (mode == 3 && (command & 4))) {
        return; /* No remote processors accessing our local memory. */
    }
    for (unsigned i = 0; i < ARRAY_SIZE(g->access); i++) {
        AccessBuffer* b = &g->access[i];
        if (mode != 3) {
            memset(b->counters, 0, sizeof(b->counters));
        } else if ((tag & 0xfffff) < ARRAY_SIZE(b->counters) &&
                   ((command >> 3) & 15) == i) {
            b->counters[tag & 0xfffff] = (AccessCount){0};
        }
    }
}

/* RM can reuse an instance address for another channel. Keep records
 * already owned by UVM but discard the old channel's sample history. */
void gb100_forget_access(Gsp* g, uint64_t instance) {
    for (unsigned i = 0; instance && i < ARRAY_SIZE(g->access); i++) {
        AccessBuffer* b = &g->access[i];
        for (unsigned j = 0; j < ARRAY_SIZE(b->counters); j++) {
            if (b->counters[j].instance == instance) {
                b->counters[j] = (AccessCount){0};
            }
        }
    }
}

static unsigned region_shift(const AccessBuffer* b) {
    static const unsigned shifts[] = {16, 21, 24, 34};
    return shifts[(b->config >> 16) & 3];
}

/* Stripe whole regions across enabled buffers. Choosing the coarsest
 * active granularity also keeps a region together during reconfiguration. */
static AccessBuffer* select_buffer(Gsp* g, uint64_t va) {
    AccessBuffer* active[ARRAY_SIZE(g->access)];
    unsigned count = 0, shift = 0;
    for (unsigned i = 0; i < ARRAY_SIZE(g->access); i++) {
        AccessBuffer* b = &g->access[i];
        if ((b->lo & 1) && (b->config & (1u << 31)) && (b->config & 0xffff) && b->pages[0]) {
            shift = MAX(shift, region_shift(b));
            active[count++] = b;
        }
    }
    return count ? active[(va >> shift) % count] : NULL;
}

/* A successful system-memory page translation is one sample. Use a
 * bounded tagged cache instead of retaining a record for every VA. */
void gb100_count_access(GB100* s, GspChannel* c, uint64_t va, unsigned aperture) {
    AccessBuffer* b = select_buffer(&s->gsp, va);
    if (!b || !c->instance) {
        return;
    }
    unsigned i = b - s->gsp.access;
    unsigned threshold = b->config & 0xffff;
    unsigned shift = region_shift(b);
    uint64_t region = va >> shift;
    unsigned tag = (region ^ (c->instance >> 12)) % ARRAY_SIZE(b->counters);
    AccessCount* counter = &b->counters[tag];
    if (counter->instance != c->instance || counter->base != (region << shift)) {
        *counter = (AccessCount){.instance = c->instance, .base = region << shift};
    }
    if (counter->notified) {
        return;
    }
    counter->subregions |= 1u << ((va >> (shift - 5)) & 31);
    if (counter->count < threshold && ++counter->count < threshold) {
        return;
    }
    unsigned next = (b->put + 1) % GSP_ACCESS_ENTRIES;
    if (next == b->get) {
        b->info |= 1;
        return;
    }
    unsigned offset = b->put * 32;
    uint8_t* p = gsp_map_page(&s->pci, b->pages[offset / GSP_PAGE_SIZE], DMA_WRITE);
    if (!p) {
        b->info |= 1u << 24;
        return;
    }
    p += offset % GSP_PAGE_SIZE;
    stq_le_p(p, (c->instance & ~UINT64_C(4095)) | (aperture << 8) | (i << 2) | 1);
    /* C365 carries the sampled 64 KiB address. The counter may
     * cover a much larger region, as described by SUB_GRANULARITY. */
    uint64_t address = va & ~UINT64_C(0xffff);
    stq_le_p(p + 8, address);
    stl_le_p(p + 16, counter->subregions);
    stl_le_p(p + 20, tag);
    stl_le_p(p + 24, counter->count);
    stl_le_p(p + 28, 0x80000000u | (384u << 20)); /* VALID last */
    counter->notified = true;
    b->put = next;
    b->info = 0;
    qemu_log_mask(CPU_LOG_GB100, "gb100 access counter=%u channel=%#x base=%#" PRIx64 " addr=%#" PRIx64 " tag=%u count=%u mask=%#x put=%u\n",
                  i, c->owner->handle, counter->base, address, tag, counter->count,
                  counter->subregions, next);
    gb100_intr_write(s, TRIGGER, GSP_ACCESS_VECTOR);
}
