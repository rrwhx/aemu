/* BAR5 and packet-accessible register state. Offsets are in bytes.
 * Queue selection, indirect access and side effects are handled here. */
static MIQueue *hqd(MIPCI *s)
{
    unsigned me = extract32(s->grbm, 2, 2);
    unsigned pipe = s->grbm & 3;
    unsigned queue = extract32(s->grbm, 8, 3);
    return &s->q[(me == 2 ? 32 : 0) + pipe * 8 + queue];
}

static MIQueue *selected(MIPCI *s)
{
    return s->sdma_sel ? &s->q[CP_QUEUES + s->sdma_sel - 1] : hqd(s);
}

/* Page and RLC rings share the graphics SDMA register layout. */
static MIQueue *sdma_ring(MIPCI *s, uint32_t *reg)
{
    static const uint32_t base[] = {
        AEMU_MI_SDMA_RB_CNTL, AEMU_MI_SDMA(0x130), AEMU_MI_SDMA(0x188), AEMU_MI_SDMA(0xd8),
        AEMU_MI_SDMA(0x1e0), AEMU_MI_SDMA(0x238), AEMU_MI_SDMA(0x290),
        AEMU_MI_SDMA(0x2e8), AEMU_MI_SDMA(0x340), AEMU_MI_SDMA(0x398),
    };
    for (unsigned i = 0; i < ARRAY_SIZE(base); i++) {
        uint32_t delta = *reg - base[i];
        if (delta < 0x58 * 4) {
            *reg = AEMU_MI_SDMA_RB_CNTL + delta;
            return &s->q[CP_QUEUES + i];
        }
    }
    return hqd(s);
}

static uint32_t diagnostic_read(MIPCI *s, unsigned reg)
{
    MIQueue *q = selected(s);
    if (reg < AEMU_ACCEL_MODEL) {
        return accel_command_read(&q->cmd, AEMU_MI300X_ID, reg);
    }
    switch (reg) {
    case AEMU_MI_LIMIT: return q->limit;
    case AEMU_MI_QUEUE_LO: return q->queue_ptr;
    case AEMU_MI_QUEUE_HI: return q->queue_ptr >> 32;
    default:
        return q->core ? q->core->ops->read(q->core, reg) : 0;
    }
}

static void diagnostic_write(MIPCI *s, unsigned reg, uint32_t value)
{
    MIQueue *q = selected(s);
    AccelCommand *cmd = &q->cmd;
    switch (reg) {
    case AEMU_ACCEL_CMD:
        if (value & AEMU_ACCEL_RESET) {
            queue_reset(q);
        } else if ((value & AEMU_ACCEL_ACK) && cmd->status == AEMU_ACCEL_FAULT) {
            discard_work(q);
            q->wptr = is_sdma(q) ? q->head : q->head >> 2;
        } else if ((value & AEMU_ACCEL_ACK) && cmd->status != AEMU_ACCEL_BUSY) {
            *cmd = (AccelCommand){ .irq_enabled = cmd->irq_enabled };
        }
        irq_update(s);
        break;
    case AEMU_ACCEL_IRQ_ENABLE:
        if ((value & 1) != cmd->irq_enabled) {
            cmd->irq_enabled = value & 1;
            if (accel_irq_pending(cmd)) {
                notify(q);
            } else {
                irq_update(s);
            }
        }
        break;
    case AEMU_MI_LIMIT:
        if (cmd->status != AEMU_ACCEL_BUSY) {
            q->limit = value ? value : AEMU_MI_DEFAULT_LIMIT;
        }
        break;
    case AEMU_MI_QUEUE_LO: case AEMU_MI_QUEUE_HI:
        io_write_half(&q->queue_ptr, reg == AEMU_MI_QUEUE_HI, value);
        break;
    }
}

/* The two hubs have the same VM register file at different offsets.
 * Linux programs and flushes both, with independent acknowledge bits. */
static VMHub *select_hub(MIPCI *s, uint32_t *reg)
{
    const unsigned mmhub = AEMU_MI_GC(0x800) + AEMU_MI_MMHUB_OFFSET;
    /* Local XCC packets can encode just the low 16 dword bits. */
    if (*reg - (mmhub & 0x3ffff) < 0x160 * 4) {
        *reg |= 0x40000;
    }
    if (*reg - mmhub < 0x160 * 4) {
        *reg = AEMU_MI_GC(0x800) + (*reg - mmhub);
        return &s->mmhub;
    }
    return &s->gfxhub;
}

static uint64_t *vm_register(VMHub *hub, unsigned reg, bool *high)
{
    *high = ((reg - AEMU_MI_VM_BASE(0)) & 4) != 0;
    if (reg >= AEMU_MI_VM_BASE(0) && reg < AEMU_MI_VM_END(VMIDS)) {
        unsigned index = (reg - AEMU_MI_VM_BASE(0)) / 8;
        VMContext *vm = &hub->vm[index % VMIDS];
        return index < VMIDS ? &vm->base : index < 2 * VMIDS ? &vm->start : &vm->end;
    }
    return NULL;
}

static uint8_t *indexed_vram(MIPCI *s)
{
    if (!(s->mm_index & (1u << 31))) {
        return NULL;
    }
    uint64_t offset = ((uint64_t)s->mm_index_hi << 31) | (s->mm_index & 0x7fffffff);
    return local_span(s, offset, 4);
}

/* UMC 12.0 on one AID: 32 channels, exposed in groups of four. The
 * memory model has no injected ECC errors. OdEccErrCnt and MCUMC_STATUS
 * stay zero. The interrupt routing selector is retained per channel. */
static uint32_t *umc_selector(MIPCI *s)
{
    uint64_t offset = s->smn - (0x14000 + 0x32c) * 4;
    if ((offset & ~UINT64_C(0x703000)) != 0) {
        return NULL;
    }
    unsigned index = (offset >> 20) * 4 + ((offset >> 12) & 3);
    return &s->ecc_select[index];
}

static uint32_t mmio_read(MIPCI *s, uint32_t reg)
{
    uint32_t value;
    if (psp_read(s, reg, &value) || smu_read(s, reg, &value) ||
        media_read(s, reg, &value)) {
        return value;
    }
    bool high;
    VMHub *hub = select_hub(s, &reg);
    uint64_t *p = vm_register(hub, reg, &high);
    if (p) {
        return *p >> (high ? 32 : 0);
    }
    MIQueue *q = sdma_ring(s, &reg);
    switch (reg) {
    case IH_LUT ... IH_LUT + 2 * VMIDS * 4 - 1: return s->ih.pasid[(reg - IH_LUT) / 4];
    case IH_CONTROL ... IH_DB: return ih_read(&s->ih, reg);
    case 0: return s->mm_index;
    case 4: {
        uint8_t *ptr = indexed_vram(s);
        return ptr ? ldl_le_p(ptr) : 0;
    }
    case 24: return s->mm_index_hi;
    case 0x0e * 4: return s->smn; /* BIF_BX0_PCIE_INDEX2 */
    case 0x11 * 4: return s->smn >> 32;
    case 0x0f * 4: {
        uint32_t *selector = umc_selector(s);
        if (selector) {
            return *selector;
        }
        return smu_smn_read(s, s->smn, &value) ? value : 0;
    }
    case 0xe81 * 4: case 0xe82 * 4: return 1; /* NBIO: SPX and NPS1 only */
    case 0xe83 * 4: case 0xe84 * 4: return 1u << 4;
    case 0xde3 * 4: return AEMU_MI_VRAM_SIZE >> 20;
    case AEMU_MI_GC(4): /* GRBM_STATUS */
        return 0x300f | (device_timer_pending(&s->timer) ? 0xa0000000 : 0);
    case AEMU_MI_GC(0x947): return 0; /* MC_VM_FB_OFFSET, local physical */
    case AEMU_MI_GC(0x95c): return AEMU_MI_VRAM_BASE >> 24;
    case AEMU_MI_GC(0x95d): return (AEMU_MI_VRAM_BASE + AEMU_MI_VRAM_SIZE - 1) >> 24;
    case AEMU_MI_VM_FAULT_STATUS: return hub->fault_status;
    case AEMU_MI_GC(0x82c): return hub->fault_addr >> 12;
    case AEMU_MI_GC(0x82d): return hub->fault_addr >> 44;
    case AEMU_MI_VM_CNTL(0) ... AEMU_MI_VM_CNTL(VMIDS) - 1:
        return hub->vm[(reg - AEMU_MI_VM_CNTL(0)) / 4].control;
    case VM_SEM ... VM_SEM + VM_ENGINES * 4 - 1: return 1;
    case VM_ACK ... VM_ACK + VM_ENGINES * 4 - 1:
        return hub->ack[(reg - VM_ACK) / 4];
    case SCRATCH ... SCRATCH + SCRATCH_COUNT * 4 - 1:
        return s->scratch[(reg - SCRATCH) / 4];
    case AEMU_MI_GC(0x10af) ... AEMU_MI_GC(0x10b0):
        return s->iq_wait[(reg - AEMU_MI_GC(0x10af)) / 4];
    case AEMU_MI_GC(0x11c7) ... AEMU_MI_GC(0x11d0):
        return s->wave_limit[(reg - AEMU_MI_GC(0x11c7)) / 4];
    case 0xe27 * 4: return s->hdp_done;
    case AEMU_MI_GRBM_GFX_CNTL: return s->grbm;
    case COMPUTE ... COMPUTE + COMPUTE_REGS * 4 - 1: return q->sh[(reg - COMPUTE) / 4];
    case AEMU_MI_CP_HQD_ACTIVE: return q->active;
    case AEMU_MI_CP_HQD_VMID: return q->vmid;
    case AEMU_MI_CP_HQD_PQ_BASE: case AEMU_MI_SDMA_RB_BASE: return q->base;
    case AEMU_MI_CP_HQD_PQ_BASE_HI: case AEMU_MI_SDMA_RB_BASE_HI: return q->base >> 32;
    case AEMU_MI_CP_HQD_RPTR_REPORT: case AEMU_MI_SDMA_RPTR_ADDR: return q->report;
    case AEMU_MI_CP_HQD_RPTR_REPORT_HI: case AEMU_MI_SDMA_RPTR_ADDR_HI: return q->report >> 32;
    case AEMU_MI_CP_HQD_WPTR_POLL: return q->poll;
    case AEMU_MI_CP_HQD_WPTR_POLL_HI: return q->poll >> 32;
    case AEMU_MI_CP_HQD_PQ_CONTROL: case AEMU_MI_SDMA_RB_CNTL: return q->control;
    case AEMU_MI_CP_HQD_DOORBELL_CONTROL: case AEMU_MI_SDMA_DOORBELL: return q->doorbell;
    case AEMU_MI_CP_HQD_PQ_RPTR: return q->head >> 2;
    case AEMU_MI_CP_HQD_PQ_WPTR: case AEMU_MI_SDMA_WPTR: return q->wptr;
    case AEMU_MI_CP_HQD_PQ_WPTR_HI: case AEMU_MI_SDMA_WPTR_HI: return q->wptr >> 32;
    case AEMU_MI_CP_HQD_AQL_CONTROL: return q->aql;
    case AEMU_MI_CP_HQD_AQL_DISPATCH_ID: return q->head >> 6;
    case AEMU_MI_CP_HQD_AQL_DISPATCH_HI: return q->head >> 38;
    case AEMU_MI_SDMA_RPTR: return q->head;
    case AEMU_MI_SDMA_RPTR_HI: return q->head >> 32;
    case AEMU_MI_SDMA_MINOR_PTR_UPDATE: return q->minor_update;
    case AEMU_MI_SDMA_CONTEXT_STATUS: return q->cmd.status == AEMU_ACCEL_BUSY ? 0 : 4;
    case AEMU_MI_SDMA_DOORBELL_OFF: return q->db_offset;
    case AEMU_MI_SDMA(0x25): /* SDMA_STATUS_REG.IDLE */
        for (unsigned i = CP_QUEUES; i < QUEUES; ++i) {
            if (s->q[i].cmd.status == AEMU_ACCEL_BUSY) {
                return 0;
            }
        }
        return 1;
    case AEMU_MI_VRAM_PAGE: return s->bank;
    case AEMU_MI_VRAM_MIB: return AEMU_MI_VRAM_SIZE >> 20;
    case AEMU_MI_SELECT_SDMA: return s->sdma_sel;
    case AEMU_MI_DIAGNOSTIC ... AEMU_MI_DIAGNOSTIC + 0x1ff:
        return diagnostic_read(s, reg - AEMU_MI_DIAGNOSTIC);
    default: return mi300x_discovery_reg(reg);
    }
}

/* MMIO and packet submission both program these registers. A ring
 * cannot reset its own parser by writing an HQD control register. */
static bool shared_register_write(MIQueue *q, uint32_t reg, uint32_t value)
{
    MIPCI *s = q->gpu;
    bool high;
    VMHub *hub = select_hub(s, &reg);
    uint64_t *p = vm_register(hub, reg, &high);
    if (p) {
        io_write_half(p, high, value);
        return true;
    }
    switch (reg) {
    case AEMU_MI_VM_CNTL(0) ... AEMU_MI_VM_CNTL(VMIDS) - 1:
        hub->vm[(reg - AEMU_MI_VM_CNTL(0)) / 4].control = value;
        return true;
    case IH_LUT ... IH_LUT + 2 * VMIDS * 4 - 1:
        s->ih.pasid[(reg - IH_LUT) / 4] = value;
        return true;
    case AEMU_MI_VM_FAULT_CNTL:
        if (value & 1) {
            hub->fault_status = 0;
            hub->fault_addr = 0;
        }
        return true;
    case VM_SEM ... VM_SEM + VM_ENGINES * 4 - 1:
        return true;
    case VM_INVALIDATE ... VM_INVALIDATE + VM_ENGINES * 4 - 1:
        /* No translation cache. The very next access walks the page table. */
        hub->ack[(reg - VM_INVALIDATE) / 4] = value & 0xffff;
        return true;
    case COMPUTE ... COMPUTE + COMPUTE_REGS * 4 - 1:
        q->sh[(reg - COMPUTE) / 4] = value;
        return true;
    case SCRATCH ... SCRATCH + SCRATCH_COUNT * 4 - 1:
        s->scratch[(reg - SCRATCH) / 4] = value;
        return true;
    case AEMU_MI_GC(0x10b5): /* CPC_INT_STATUS, CP_IB2_INTERRUPT */
        return value == 0x20000000 && interrupt_vector(q, 178, 0);
    case AEMU_MI_GC(0x10af) ... AEMU_MI_GC(0x10b0):
        s->iq_wait[(reg - AEMU_MI_GC(0x10af)) / 4] = value;
        return true;
    case AEMU_MI_GC(0x11c7) ... AEMU_MI_GC(0x11d0):
        s->wave_limit[(reg - AEMU_MI_GC(0x11c7)) / 4] = value;
        return true;
    case 0xe26 * 4: /* BIF_BX_PF0_GPU_HDP_FLUSH_REQ */
        s->hdp_done |= value;
        return true;
    case 0xe17 * 4: return true; /* HDP flush: memory is coherent */
    default: return false;
    }
}

static bool packet_register_write(MIQueue *q, uint32_t reg, uint32_t value)
{
    if (vmid(q) && reg - COMPUTE >= COMPUTE_REGS * 4) {
        return false;
    }
    return shared_register_write(q, reg, value);
}

static void mmio_write(MIPCI *s, uint32_t reg, uint32_t value)
{
    if (psp_write(s, reg, value) || smu_write(s, reg, value) ||
        media_write(s, reg, value)) {
        return;
    }
    MIQueue *q = sdma_ring(s, &reg);
    switch (reg) {
    case IH_CONTROL ... IH_DB: ih_write(s, reg, value); return;
    case 0: s->mm_index = value; return;
    case 4: {
        uint8_t *ptr = indexed_vram(s);
        if (ptr) {
            stl_le_p(ptr, value);
        }
        return;
    }
    case 24: s->mm_index_hi = value; return;
    case 0x0e * 4: io_write_half(&s->smn, false, value); return;
    case 0x11 * 4: io_write_half(&s->smn, true, value & 255); return;
    case 0x0f * 4: {
        uint32_t *selector = umc_selector(s);
        if (selector) {
            *selector = value;
        } else {
            smu_smn_write(s, s->smn, value);
        }
        return;
    }
    case AEMU_MI_GRBM_GFX_CNTL: s->grbm = value; return;
    case AEMU_MI_VRAM_PAGE:
        if (value < AEMU_MI_VRAM_SIZE / AEMU_MI_BAR0_SIZE) {
            s->bank = value;
        }
        return;
    case AEMU_MI_SELECT_SDMA:
        if (value <= SDMA_QUEUES) {
            s->sdma_sel = value;
        }
        return;
    case AEMU_MI_DIAGNOSTIC ... AEMU_MI_DIAGNOSTIC + 0x1ff:
        diagnostic_write(s, reg - AEMU_MI_DIAGNOSTIC, value);
        return;
    case AEMU_MI_CP_PQ_WPTR_POLL_CNTL1:
        while (value) {
            MIQueue *target = &s->q[ctz32(value)];
            value &= value - 1;
            target->poll_pending = true;
            if (target->active && !target->ib.length) {
                queue_poll(target);
            }
        }
        return;
    case AEMU_MI_CP_HQD_DEQUEUE_REQUEST:
        if (!value) {
            return;
        }
        /* fall through */
    case AEMU_MI_CP_HQD_ACTIVE:
        if (!(value & 1) || reg == AEMU_MI_CP_HQD_DEQUEUE_REQUEST) {
            queue_stop(q);
        } else if (!q->active) {
            queue_activate(q);
        }
        return;
    case AEMU_MI_SDMA_RB_CNTL:
        if (!(value & AEMU_MI_SDMA_RB_ENABLE) && q->active) {
            queue_stop(q);
        }
        if (!q->active) {
            q->control = value;
            q->vmid = extract32(value, 24, 4);
            if (value & AEMU_MI_SDMA_RB_ENABLE) {
                queue_activate(q);
            }
        }
        return;
    case AEMU_MI_SDMA_MINOR_PTR_UPDATE:
        q->minor_update = value & 1;
        if (!q->minor_update && q->active) {
            kick(q, q->wptr, false);
        }
        return;
    case AEMU_MI_CP_HQD_PQ_WPTR_HI: case AEMU_MI_SDMA_WPTR_HI:
        io_write_half(&q->wptr, true, value);
        return;
    case AEMU_MI_CP_HQD_PQ_WPTR: case AEMU_MI_SDMA_WPTR:
        io_write_half(&q->wptr, false, value);
        if (q->active && !q->minor_update) {
            /* The active ring accepts low-then-high register stores.
             * A valid pointer can cross at most one low-word boundary. */
            uint64_t previous = is_sdma(q) ? q->tail : q->tail >> 2;
            if (q->wptr < previous && (q->wptr >> 32) == (previous >> 32)) {
                q->wptr += UINT64_C(1) << 32;
            }
            kick(q, q->wptr, false);
        }
        return;
    }
    if (shared_register_write(q, reg, value) || q->cmd.status == AEMU_ACCEL_BUSY) {
        return;
    }
    switch (reg) {
    case AEMU_MI_CP_HQD_VMID: q->vmid = value & 15; break;
    case AEMU_MI_CP_HQD_PQ_BASE: case AEMU_MI_SDMA_RB_BASE:
    case AEMU_MI_CP_HQD_PQ_BASE_HI: case AEMU_MI_SDMA_RB_BASE_HI:
        io_write_half(&q->base, reg == AEMU_MI_CP_HQD_PQ_BASE_HI ||
                                reg == AEMU_MI_SDMA_RB_BASE_HI, value);
        break;
    case AEMU_MI_CP_HQD_RPTR_REPORT: case AEMU_MI_SDMA_RPTR_ADDR:
    case AEMU_MI_CP_HQD_RPTR_REPORT_HI: case AEMU_MI_SDMA_RPTR_ADDR_HI:
        io_write_half(&q->report, reg == AEMU_MI_CP_HQD_RPTR_REPORT_HI ||
                                  reg == AEMU_MI_SDMA_RPTR_ADDR_HI, value);
        break;
    case AEMU_MI_CP_HQD_WPTR_POLL: case AEMU_MI_CP_HQD_WPTR_POLL_HI:
        io_write_half(&q->poll, reg == AEMU_MI_CP_HQD_WPTR_POLL_HI, value);
        break;
    case AEMU_MI_CP_HQD_PQ_CONTROL: q->control = value; break;
    case AEMU_MI_CP_HQD_DOORBELL_CONTROL:
        q->doorbell = value;
        q->db_offset = value & 0xffffffc;
        break;
    case AEMU_MI_CP_HQD_PQ_RPTR:
        q->tail = q->head = (uint64_t)value << 2;
        break;
    case AEMU_MI_CP_HQD_AQL_CONTROL: q->aql = value & 1; break;
    case AEMU_MI_CP_HQD_AQL_DISPATCH_ID:
    case AEMU_MI_CP_HQD_AQL_DISPATCH_HI: {
        if (!q->aql) {
            break;
        }
        uint64_t id = q->head >> 6;
        io_write_half(&id, reg == AEMU_MI_CP_HQD_AQL_DISPATCH_HI, value);
        if (id > (UINT64_MAX >> 6)) {
            fault(q, AEMU_ACCEL_BAD_COMMAND, value, id);
            break;
        }
        q->tail = q->head = id << 6;
        break;
    }
    case AEMU_MI_SDMA_RPTR: case AEMU_MI_SDMA_RPTR_HI:
        io_write_half(&q->head, reg == AEMU_MI_SDMA_RPTR_HI, value);
        q->tail = q->head;
        break;
    case AEMU_MI_SDMA_DOORBELL: q->doorbell = value; break;
    case AEMU_MI_SDMA_DOORBELL_OFF: q->db_offset = value & 0x0ffffffc; break;
    }
}
