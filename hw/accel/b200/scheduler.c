/* Runlist scheduling, saved execution state and completion. */
#include "qemu/osdep.h"
#include "qemu/emu-utils.h"
#include "gb100.h"
#include "capture.h"

void gb100_stop_grid(GspChannel* c) {
    if (c->context && c->context->engine.capture) {
        b200_capture_abort(&c->context->engine, "channel stopped");
    }
    c->fault = (ChannelFault){0};
    c->running = false;
}

/* Report a terminal channel error through the RM-registered
 * NvNotification. Publish completion last, after the timestamp and Xid.
 * GSP owns stall handling. The guest has no direct GR fault handler. */
void gb100_channel_fault(GB100* s, GspChannel* c, unsigned xid, uint64_t addr) {
    /* Keep the original Xid and failing address when a nested command
     * fault propagates back through its enclosing method or grid. */
    if (c->failed) {
        return;
    }
    c->failed = true;
    c->pending = false;
    gb100_stop_grid(c);
    uint8_t* p = NULL;
    if (c->notifier_space == 1) {
        p = pci_dma_map(&s->pci, c->notifier, 16, DMA_WRITE);
    } else if (c->notifier_space == 2) {
        p = gb100_vram(s, c->notifier, 16);
    }
    qemu_log_mask(CPU_LOG_GB100, "gb100 fault channel=%#x engine=%u get=%u xid=%u"
                                 " addr=%#" PRIx64 " notifier=%#" PRIx64 " space=%u client=%#x\n",
                  c->owner->handle, c->engine, c->get, xid, addr, c->notifier, c->notifier_space,
                  c->owner->client);
    if (qemu_loglevel_mask(CPU_LOG_GB100)) {
        fflush(logfile);
    }
    if (p) {
        uint64_t ns = gb100_ptimer(s);
        stl_le_p(p, ns >> 32);
        stl_le_p(p + 4, ns);
        stl_le_p(p + 8, xid);
        stw_le_p(p + 12, c->engine);
        stw_le_p(p + 14, UINT16_MAX);
    }
    gb100_report_error(s, c, xid, addr);
}

#ifdef CONFIG_STAT
static void log_profile(const ComputeContext* ctx) {
    const B200* sm = &ctx->engine;
    qemu_log("gb100 profile entry=%#" PRIx64 " crc=%08x host_ns=%" PRIu64,
             sm->grid.entry, ctx->code_crc, ctx->host_ns);
    b200_print_profile(logfile, &sm->profile);
}
#endif

/* A NULL_GRID retires synchronously. Dependency failures are grid
 * failures on both paths, never malformed channel methods. */
bool gb100_finish_grid(GB100* s, GspChannel* c) {
    B200* sm = &c->context->engine;
    const AccelCommand* cmd = &sm->parent.cmd;
    gb100_stop_grid(c);
    if (cmd->status != AEMU_ACCEL_DONE || !gb100_complete_qmd(s, c)) {
        qemu_log_mask(CPU_LOG_GB100, "gb100 compute failure channel=%#x pc=%#" PRIx64 " insn=%016" PRIx64 "%016" PRIx64 " warp=%u cta=%u,%u,%u"
                                     " entry=%#" PRIx64 " reason=%s client=%#x\n",
                      c->owner->handle, sm->pc, sm->hi, sm->lo, sm->warp_id,
                      sm->cta ? sm->cta->id[0] : 0, sm->cta ? sm->cta->id[1] : 0,
                      sm->cta ? sm->cta->id[2] : 0, sm->grid.entry,
                      cmd->status == AEMU_ACCEL_DONE ? "dependency" : "execution", c->owner->client);
        gb100_channel_fault(s, c, cmd->error == AEMU_ACCEL_DMA_ERROR ? 31 : 13,
                            cmd->status == AEMU_ACCEL_DONE ? c->active_qmd : cmd->fault);
        return false;
    }
    return true;
}

/* Run one bounded quantum. An outstanding fault retains the entire
 * context, while a completed grid releases dependencies exactly once. */
static bool advance_context(GB100* s, ComputeContext* ctx) {
    GspChannel* c = ctx->channel;
    B200* sm = &ctx->engine;
    AccelCommand* cmd = &sm->parent.cmd;
#ifdef CONFIG_STAT
    bool profiling = qemu_loglevel_mask(CPU_LOG_GB100);
    uint64_t start = profiling ? host_monotonic_ns() : 0;
#endif
    bool running = cmd->status == AEMU_ACCEL_BUSY;
    bool busy = b200_native_step(sm, NULL);
#ifdef CONFIG_STAT
    if (profiling) {
        ctx->host_ns += host_monotonic_ns() - start;
    }
#endif
    if (busy || (running && cmd->error == AEMU_ACCEL_DMA_ERROR &&
                 gb100_post_fault(s, c, cmd->fault, sm->vm.retry_access, ctx->fault_type))) {
        return true;
    }
#ifdef CONFIG_STAT
    if (profiling) {
        log_profile(ctx);
    }
#endif
    gb100_finish_grid(s, c);
    qemu_log_mask(CPU_LOG_GB100, "gb100 grid pc=%#" PRIx64 " steps=%" PRIu64 " status=%u error=%u detail=%#x address=%#" PRIx64 " channel=%#x client=%#x\n",
                  sm->pc, cmd->steps, cmd->status, cmd->error, cmd->detail, cmd->fault,
                  c->owner->handle, c->owner->client);
    return false;
}

/* A channel owns its grid, including every CTA, outstanding transfer
 * and replay cursor. Allocate this state only on the first dispatch.
 * A preempted or faulted channel holds no global execution slot. */
static ComputeContext* get_context(GB100* s, GspChannel* c) {
    if (!c->context) {
        ComputeContext* ctx = calloc(1, sizeof(*ctx));
        if (!ctx) {
            return NULL;
        }
        c->context = ctx;
        ctx->gpu = s;
        ctx->channel = c;
        B200* sm = &ctx->engine;
        accel_init(&sm->parent, &b200_ops, s->pci.parent_obj.machine, &s->pci.dma);
        sm->map_atomic = gb100_sm_atomic;
        sm->map_gpu = gb100_sm_map;
        sm->probe_gpu = gb100_probe_map;
        sm->is_doorbell = gb100_sm_is_doorbell;
        sm->ring_doorbell = gb100_sm_ring_doorbell;
        sm->release = gb100_grid_release;
        sm->opaque = ctx;
        accel_reset(&sm->parent);
    }
    return c->context;
}

void gb100_free_context(GspChannel* c) {
    if (c->context) {
        B200* sm = &c->context->engine;
#ifdef CONFIG_STAT
        const DecodeStats* stats = &sm->decode_stats;
        qemu_log_mask(CPU_LOG_GB100, "gb100 SASS channel=%#x hits=%" PRIu64 " fills=%" PRIu64 " fallback=%" PRIu64 "\n",
                      c->owner->handle, stats->hits, stats->fills, stats->fallback);
#endif
        accel_cleanup(&sm->parent);
        free(c->context);
    }
}

/* Charge fixed issue quanta against a group's virtual service time.
 * A larger timeslice or interleave level buys proportionally more
 * turns without increasing the duration of a single device callback. */
static unsigned service_cost(const GspObject* group) {
    unsigned us = group->timeslice ? MIN(group->timeslice, 65536) : 1024;
    return (1u << 20) / (us << group->interleave);
}

static GspChannel* select_compute(Gsp* g, unsigned* ready) {
    GspChannel* best = NULL;
    *ready = 0;
    for (GspChannel* c = g->channels; c; c = c->next) {
        if (!c->running || !c->owner->scheduled || c->fault.access) {
            continue;
        }
        ++*ready;
        GspObject* group = c->group;
        if (group->preempt) {
            continue; /* Yield this callback, including the second issue opportunity. */
        }
        group->service = MAX(group->service, g->min_service);
        if (!best || group->service < best->group->service ||
            (group->service == best->group->service && c->last_run < best->last_run)) {
            best = c;
        }
    }
    if (best) {
        g->min_service = best->group->service;
        best->group->service += service_cost(best->group);
        best->last_run = ++g->tick;
    }
    return best;
}

static GspChannel* select_push(Gsp* g) {
    GspChannel* best = NULL;
    for (GspChannel* c = g->channels; c; c = c->next) {
        c->group->preempt = false;
        if (c->running || c->fault.access || c->wait_vector || c->failed || !c->owner->scheduled ||
            (!c->pending && !c->queue.head)) {
            continue;
        }
        if (!best || c->last_push < best->last_push) {
            best = c;
        }
    }
    if (best) {
        best->last_push = ++g->tick;
    }
    return best;
}

uint32_t gb100_run_channel(void* opaque) {
    GB100* s = opaque;
    Gsp* g = &s->gsp;
    if (!g->active) {
        return 0;
    }
    bool active = false;
    for (unsigned i = 0; i < 2; i++) {
        unsigned ready;
        GspChannel* c = select_compute(g, &ready);
        if (!c) {
            active |= ready != 0;
            break;
        }
        if (advance_context(s, c->context) && !c->fault.access) {
            active = true;
        }
        if (ready == 1) {
            break;
        }
        active = true;
    }
    GspChannel* c = select_push(g);
    if (!c) {
        return active;
    }
    for (unsigned n = 0; n < 32 && (c->pending || c->queue.head); n++) {
        bool ok;
        if (c->queue.head) {
            ok = get_context(s, c) && gb100_schedule_grid(s, c);
        } else {
            ok = gb100_channel_step(s, c);
        }
        if (!ok) {
            gb100_channel_fault(s, c, 69, c->qmd_addr);
            qemu_log_mask(CPU_LOG_GB100, "gb100 stopped channel=%#x get=%u\n",
                          c->owner->handle, c->get);
            break;
        }
        if (c->running || c->blit_flags || c->wait_vector) {
            break;
        }
        if (c->waiting) {
            return active ? 1 : 64;
        }
    }
    return 1;
}
