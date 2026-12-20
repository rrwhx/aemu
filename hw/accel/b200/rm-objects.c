/* GSP-RM object lifetimes. Guest handles are scoped to one RM client. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/emu-utils.h"
#include "gb100.h"
#include "rm.h"

GspObject* rm_lookup(Gsp* g, uint32_t client, uint32_t handle) {
    for (GspObject* o = g->objects; o; o = o->next) {
        if (o->client == client && o->handle == handle) {
            return o;
        }
    }
    return NULL;
}

void rm_bind_va(GspObject* o, GspAddressSpace* va) {
    if (va) {
        va->refs++;
    }
    if (o->va && !--o->va->refs) {
        gb100_free_latches(o->va);
        free(o->va);
    }
    o->va = va;
}

/* RM handles and VA spaces must keep stable addresses while other
 * clients allocate, duplicate and release objects. Only channels enter
 * the runlist, in allocation order for the first USERD doorbell. */
GspObject* rm_new_object(Gsp* g, uint32_t client, uint32_t parent, uint32_t handle, uint32_t type) {
    GspObject* o = calloc(1, sizeof(*o));
    if (o) {
        *o = (GspObject){.client = client, .parent = parent, .handle = handle, .type = type, .next = g->objects};
        g->objects = o;
    }
    return o;
}

static void remove_object(Gsp* g, GspObject** link) {
    GspObject* o = *link;
    *link = o->next;
    if (o->channel) {
        GspChannel* c = o->channel;
        GspChannel** entry = &g->channels;
        while (*entry != c) {
            entry = &(*entry)->next;
        }
        *entry = c->next;
        gb100_forget_access(g, c->instance);
        gb100_free_context(c);
        free(c->queue.slots);
        free(c);
    } else if (o->type == 0xa06c) {
        for (GspChannel* c = g->channels; c; c = c->next) {
            if (c->group == o) {
                c->group = c->owner;
                c->owner->scheduled = false;
            }
        }
    }
    rm_bind_va(o, NULL);
    rm_free_resources(g, o);
    free(o);
}

void gsp_free_objects(Gsp* g) {
    while (g->objects) {
        remove_object(g, &g->objects);
    }
}

uint32_t rm_allocate(PCIDevice* dev, Gsp* g, uint8_t* p, unsigned len,
                     const RmLayout* layout) {
    if (len != 32) {
        return NV_ERR_NOT_SUPPORTED;
    }
    uint32_t client = ldl_le_p(p), parent = ldl_le_p(p + 4);
    uint32_t handle = ldl_le_p(p + 8), type = ldl_le_p(p + 12);
    GspObject* owner = rm_lookup(g, client, parent);
    qemu_log_mask(CPU_LOG_GB100, "gb100 alloc client=%#x object=%#x class=%#x\n",
                  client, handle, type);
    if (!client || (unsigned)ldl_le_p(p + 20) > GSP_PAGE_SIZE - 112) {
        return NV_ERR_NOT_SUPPORTED;
    }
    switch (type) {
    case 0:
        if (parent || handle) {
            return NV_ERR_NOT_SUPPORTED;
        }
        handle = client;
        break;
    case 0x80:
        if (!owner || owner->type != 0) {
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    case 0x83de: /* GPU exception notifications */
    case 0xa06c: /* Channel group */
    case 0x70:   /* Virtual memory */
    case 0x90f1: /* Address space */
    case 0x2080:
        if (!owner || owner->type != 0x80) {
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    case 0xc36f: /* Legacy GPFIFO */
    case 0xc96f: /* Blackwell GPFIFO */
        if (!owner || (owner->type != 0x80 && owner->type != 0xa06c)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    case 0xc574: { /* UVM_CHANNEL_RETAINER */
        if (!owner || owner->type != 0xa06c || ldl_le_p(p + 20) != 8) {
            return NV_ERR_NOT_SUPPORTED;
        }
        GspObject* channel = rm_lookup(g, ldl_le_p(p + 32), ldl_le_p(p + 36));
        if (!channel || !channel->channel) {
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    }
    case 0x90cd: /* NV_EVENT_BUFFER */
    case 0x90d0: /* NV_OPERATIONAL_EVENT_BUFFER_BIND */
        if (!owner || owner->type) {
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    case 0x9067: /* FERMI_CONTEXT_SHARE_A */
        if (!owner || owner->type != 0xa06c || ldl_le_p(p + 20) != layout->ctx_share) {
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    case 0xc863: /* UVM retains a vidmem access-bit buffer. Logging is unsupported. */
        if (!owner || owner->type != 0x2080 || ldl_le_p(p + 20) != 528) {
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    case 0x902d: /* 2D class on the watchdog channel */
    case 0xcdc0: /* Blackwell compute */
    case 0xc076: /* GP100_UVM_SW */
    case 0xc9b5: /* DMA copy */
        if (!owner || (owner->type != 0xc96f && owner->type != 0xc36f)) {
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    case 0x79: /* OS notification event */
        if (!owner) {
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    case 0x90e6: /* GF100_SUBDEVICE_MASTER */
    case 0x90e7: /* GF100_SUBDEVICE_INFOROM */
    case 0x208f: /* NV20_SUBDEVICE_DIAG */
    case 0x2081: /* Binary API */
    case 0x402c: /* I2C */
    case 0x7e:
        if (!owner || owner->type != 0x2080) {
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    default:
        return NV_ERR_NOT_SUPPORTED;
    }
    if (!handle || rm_lookup(g, client, handle)) {
        return NV_ERR_NOT_SUPPORTED;
    }
    GspObject* slot = rm_new_object(g, client, parent, handle, type);
    if (!slot) {
        return NV_ERR_NOT_SUPPORTED;
    }
    if (type == 0x90f1) {
        GspAddressSpace* space = calloc(1, sizeof(*space));
        if (!space) {
            remove_object(g, &g->objects);
            return NV_ERR_NOT_SUPPORTED;
        }
        rm_bind_va(slot, space);
    }
    if ((type == 0x90cd || type == 0x90d0) &&
        !rm_alloc_event(g, slot, p + 32, ldl_le_p(p + 20))) {
        remove_object(g, &g->objects);
        return NV_ERR_NOT_SUPPORTED;
    }
    if (type == 0xc574) {
        rm_bind_va(slot, owner->va);
    }
    if (type == 0xc9b5) {
        owner->channel->classes[4] = type; /* NVA06F_SUBCHANNEL_COPY_ENGINE */
    }
    if (type == 0xcdc0 || (type == 0xc9b5 && !owner->channel->engine)) {
        owner->channel->engine = gb100_engines[type == 0xcdc0 ? ENGINE_GR : ENGINE_CE0].rm;
    }
    if (type == 0x9067) {
        slot->context[0] = ldl_le_p(p + 32); /* address space */
        slot->context[1] = ldl_le_p(p + 40); /* subcontext */
        GspObject* va = rm_lookup(g, client, slot->context[0]);
        if (va && va->type == 0x90f1) {
            rm_bind_va(slot, va->va);
            rm_bind_va(owner, va->va);
        }
    }
    if (type == 0xc96f || type == 0xc36f) {
        const uint8_t* args = p + 32;
        uint32_t bytes = ldl_le_p(p + 20);
        /* R620 added hHandleVASpace before the aligned USERD arrays.
         * The remaining layout is relative to engineType. */
        unsigned engine = layout->channel_engine;
        if (bytes < engine + 120 || bytes > GSP_PAGE_SIZE - 112) {
            remove_object(g, &g->objects);
            return NV_ERR_NOT_SUPPORTED;
        }
        GspChannel* channel = calloc(1, sizeof(*channel));
        if (!channel) {
            remove_object(g, &g->objects);
            return NV_ERR_NOT_SUPPORTED;
        }
        slot->channel = channel;
        channel->owner = slot;
        channel->group = owner->type == 0xa06c ? owner : slot;
        GspChannel** tail = &g->channels;
        while (*tail) {
            tail = &(*tail)->next;
        }
        *tail = channel;
        /* An explicit VA space or shared subcontext overrides the
         * parent channel group's (or device's) page directory. */
        uint32_t vaspace = ldl_le_p(args + 28);
        uint32_t share = ldl_le_p(args + 24);
        GspObject* va = rm_lookup(g, client, vaspace ? vaspace : share);
        if (va && (va->type == 0x9067 || va->type == 0x90f1)) {
            rm_bind_va(slot, va->va);
        } else {
            rm_bind_va(slot, owner->va);
            if (!slot->va && owner->type == 0xa06c) {
                /* A copy group can inherit its client's active VA space
                 * without a graphics subcontext. */
                GspAddressSpace* space = NULL;
                for (GspObject* candidate = g->objects; candidate; candidate = candidate->next) {
                    if (candidate->client == client && candidate->type == 0x90f1 &&
                        (!space || !space->external || candidate->va->external)) {
                        /* Prefer a UVM-installed directory. Among peers
                         * the oldest (primary) VA is last in this list. */
                        space = candidate->va;
                    }
                }
                rm_bind_va(slot, space);
            }
        }
        channel->fifo = ldq_le_p(args + 8);
        channel->entries = ldl_le_p(args + 16);
        channel->engine = ldl_le_p(args + engine);
        channel->cid = ldl_le_p(args + engine + 4);
        channel->instance = ldq_le_p(args + engine + 16);
        channel->userd = ldq_le_p(args + engine + 40);
        channel->userd_space = ldl_le_p(args + engine + 56);
        /* NV_CHANNEL_ALLOC_PARAMS.errorNotifierMem, including the
         * offset already applied by kernel RM. */
        if (bytes >= engine + 144 && ldq_le_p(args + engine + 128) >= 16) {
            channel->notifier = ldq_le_p(args + engine + 120);
            channel->notifier_space = ldl_le_p(args + engine + 136);
        }
        gb100_init_userd(dev, channel);
        slot->scheduled = owner->type == 0xa06c && owner->scheduled;
        qemu_log_mask(CPU_LOG_GB100, "gb100 VA pdb=%#" PRIx64 " fifo=%#" PRIx64 " userd=%#" PRIx64 " target=%u\n",
                      gsp_pdb(slot->va), channel->fifo, channel->userd, channel->userd_space);
        qemu_log_mask(CPU_LOG_GB100, "gb100 channel id=%u engine=%u entries=%u\n",
                      channel->cid, channel->engine, channel->entries);
    }
    stl_le_p(p + 16, 0);
    return 0;
}

/* UVM retains the VA space, channel group and subcontext by duplicating
 * handles. They reference the same VA space and never schedule work. */
uint32_t rm_duplicate(Gsp* g, uint8_t* p, unsigned len) {
    if (len != 28 || ldl_le_p(p + 20)) {
        return NV_ERR_NOT_SUPPORTED;
    }
    uint32_t client = ldl_le_p(p), parent = ldl_le_p(p + 4), handle = ldl_le_p(p + 8);
    GspObject* src = rm_lookup(g, ldl_le_p(p + 12), ldl_le_p(p + 16));
    GspObject* owner = rm_lookup(g, client, parent);
    if (!client || !handle || !src || !owner || rm_lookup(g, client, handle)) {
        return NV_ERR_NOT_SUPPORTED;
    }
    switch (src->type) {
    case 0x90f1:
    case 0xa06c:
        if (owner->type != 0x80) {
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    case 0x9067:
        if (owner->type != 0xa06c) {
            return NV_ERR_NOT_SUPPORTED;
        }
        break;
    default:
        return NV_ERR_NOT_SUPPORTED;
    }
    GspObject* slot = rm_new_object(g, client, parent, handle, src->type);
    if (!slot) {
        return NV_ERR_NOT_SUPPORTED;
    }
    rm_bind_va(slot, src->va);
    qemu_log_mask(CPU_LOG_GB100, "gb100 dup src=%#x type=%#x handle=%#x\n",
                  src->handle, src->type, handle);
    stl_le_p(p + 24, 0);
    return 0;
}

uint32_t rm_release(Gsp* g, uint8_t* p, unsigned len) {
    if (len != 16 || !ldl_le_p(p)) {
        return NV_ERR_NOT_SUPPORTED;
    }
    uint32_t client = ldl_le_p(p), handle = ldl_le_p(p + 8);
    GspObject** link = &g->objects;
    while (*link && ((*link)->client != client || (*link)->handle != handle)) {
        link = &(*link)->next;
    }
    if (!*link) {
        return NV_ERR_NOT_SUPPORTED;
    }
    remove_object(g, link);
    stl_le_p(p + 12, 0);
    return 0;
}
