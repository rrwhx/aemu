/* OSSSYS 4.4.2 IH ring 0, 32-byte SOC15 interrupt vectors. Linux uses
 * system bus addresses; MC_SPACE=4 instead addresses the MMHUB aperture. */
static bool ih_enabled(const MIInterrupt *ih)
{
    return (ih->control & 0x20001) == 0x20001;
}

static uint32_t ih_read(MIInterrupt *ih, unsigned reg)
{
    switch (reg) {
    case IH_CONTROL: return ih->control;
    case IH_BASE: return ih->base;
    case IH_BASE_HI: return ih->base >> 32;
    case IH_RPTR: return ih->rptr;
    case IH_WPTR: return ih->wptr | (ih->overflow ? 1u << 31 : 0);
    case IH_REPORT: return ih->report;
    case IH_REPORT_HI: return ih->report >> 32;
    case IH_DB: return ih->doorbell;
    default: return 0;
    }
}

static void ih_write(MIPCI *s, unsigned reg, uint32_t value)
{
    MIInterrupt *ih = &s->ih;
    switch (reg) {
    case IH_CONTROL:
        if (value >> 31) {
            ih->overflow = false;
        }
        ih->control = value & 0x7fffffff;
        break;
    case IH_BASE: case IH_BASE_HI:
        io_write_half(&ih->base, reg == IH_BASE_HI, value);
        break;
    case IH_RPTR: ih->rptr = value & 0x7fffffe0; break;
    case IH_WPTR: ih->wptr = value & 0x7fffffe0; break;
    case IH_REPORT: case IH_REPORT_HI:
        io_write_half(&ih->report, reg == IH_REPORT_HI, value);
        break;
    case IH_DB: ih->doorbell = value; break;
    }
    irq_update(s);
}

static uint8_t *ih_dma(MIPCI *s, uint64_t addr, size_t bytes)
{
    switch (extract32(s->ih.control, 28, 3)) {
    case 1: return pci_dma_map(&s->parent, addr, bytes, DMA_WRITE);
    case 4: return mmhub_dma(s, addr, bytes, MI_WRITE);
    default: return NULL;
    }
}

/* A completion becomes visible to the guest before the write pointer,
 * and both are visible before the interrupt. */
static bool ih_post(MIPCI *s, unsigned client, unsigned source, unsigned id,
                    unsigned context, uint32_t data)
{
    MIInterrupt *ih = &s->ih;
    if (!(ih->control & 1)) {
        return true;
    }
    unsigned shift = 2 + extract32(ih->control, 1, 5);
    if (shift < 6 || shift > 30 || ih->wptr >= (1u << shift) ||
        ih->base >= (UINT64_C(1) << 40)) {
        return false;
    }
    uint32_t next = (ih->wptr + 32) & ((1u << shift) - 1);
    uint64_t addr = (ih->base << 8) + ih->wptr;
    uint8_t *p = ih_dma(s, addr, 32);
    if (!p) {
        return false;
    }
    uint8_t *report = NULL;
    if (ih->control & 0x100) {
        report = ih_dma(s, ih->report, 4);
        if (!report) {
            return false;
        }
    }
    stl_le_p(p, client | (source << 8) | (id << 16) | (context << 24));
    stq_le_p(p + 4, machine_clock_read(s->parent.parent_obj.machine) & UINT64_C(0xffffffffffff));
    unsigned lut = (client == 0x14 ? 0 : VMIDS) + (context & 15);
    stl_le_p(p + 12, ih->pasid[lut]); /* single die, node ID 0 */
    stl_le_p(p + 16, data);
    memset(p + 20, 0, 12);
    ih->wptr = next;
    ih->overflow |= next == ih->rptr;
    if (report) {
        stl_le_p(report, ih_read(ih, IH_WPTR));
    }
    if (ih_enabled(ih)) {
        pci_notify(&s->parent, 0);
    }
    return true;
}

static bool interrupt_vector(MIQueue *q, unsigned source, uint32_t data)
{
    MIPCI *s = q->gpu;
    MIInterrupt *ih = &s->ih;
    q->cmd.detail = data;
    if (!(ih->control & 1)) {
        /* With no IH programmed, the diagnostic transport routes a trap
         * directly to the queue's own MSI-X vector. */
        if (pci_msi_enabled(&s->parent) || pci_msix_enabled(&s->parent)) {
            pci_notify(&s->parent, q->index);
        }
        return true;
    }
    unsigned client = is_sdma(q) ? 0x08 : 0x14;
    unsigned id = is_sdma(q) ? (q->index == CP_QUEUES + 3)
                             : (q->index & 7) * 16 + q->index / 8 + 4;
    return ih_post(s, client, source, id, vmid(q), data) ||
           fault(q, AEMU_ACCEL_DMA_ERROR, source, (ih->base << 8) + ih->wptr);
}
