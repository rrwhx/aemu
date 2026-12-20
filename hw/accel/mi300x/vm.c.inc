/* GFX9 GPUVM. Page tables and leaves can independently reside in system
 * RAM or local VRAM. VMID 0 also provides the physical addressing mode. */
static bool framebuffer(uint64_t addr)
{
    return addr - AEMU_MI_VRAM_BASE < AEMU_MI_VRAM_SIZE;
}

static uint8_t *physical(MIPCI *s, uint64_t address, bool system, size_t size, unsigned access)
{
    if (system) {
        return pci_dma_map(&s->parent, address, size, mi_dma_access(access));
    }
    if (address >= AEMU_MI_VRAM_BASE) {
        address -= AEMU_MI_VRAM_BASE;
    }
    return local_span(s, address, size);
}

static VMHub *queue_hub(MIQueue *q)
{
    return is_sdma(q) ? &q->gpu->mmhub : &q->gpu->gfxhub;
}

static uint8_t *translate(MIPCI *s, VMHub *hub, unsigned id, uint64_t addr,
                          size_t size, unsigned access)
{
    VMContext *vm = &hub->vm[id];
    /* VMID 0 decodes the framebuffer window before the GART aperture. */
    if (!id && framebuffer(addr)) {
        return physical(s, addr, false, size, access);
    }
    if (!(vm->control & 1)) {
        if (id) {
            return NULL;
        }
        return physical(s, addr, addr < AEMU_MI_VRAM_BASE, size, access);
    }
    const uint64_t mask = UINT64_C(0x0000fffffffff000);
    uint64_t vpn = addr >> 12;
    if (vpn > UINT64_C(0xfffffffff) || vpn < vm->start || vpn > vm->end) {
        return NULL;
    }
    unsigned depth = extract32(vm->control, 1, 2);
    unsigned leaf_bits = 9 + extract32(vm->control, 3, 4);
    uint64_t entry = vm->base;
    if (!(entry & AEMU_MI_PTE_VALID)) {
        return NULL;
    }
    /* Linux programs 4-level GFX9 tables as DEPTH=2, BLOCK_SIZE=9
     * and sets BFS=9 in PDE1. PDE0 may then be a large page or set
     * TRANSLATE_FURTHER to follow one last 4 KiB page table. */
    unsigned shift = depth ? leaf_bits + 9 * (depth - 1) : 0;
    unsigned bits = 36;
    bool further = false;
    while (true) {
        /* A flat GART can have more than 512 entries. The top-level
         * table grows to cover the full START..END interval. */
        uint64_t index = ((vpn - vm->start) >> shift) & ((UINT64_C(1) << bits) - 1);
        const uint8_t *ptr = physical(s, (entry & mask) + index * 8,
                                      entry & AEMU_MI_PTE_SYSTEM, 8, MI_READ);
        if (!ptr) {
            return NULL;
        }
        entry = ldq_le_p(ptr);
        if (!(entry & AEMU_MI_PTE_VALID) || (entry & 8)) {
            return NULL;
        }
        if (!shift || (entry & AEMU_MI_PDE_LEAF) || (further && !(entry & AEMU_MI_PTE_TF))) {
            if ((entry & access) != access) {
                return NULL;
            }
            uint64_t offset = addr & ((UINT64_C(1) << (shift + 12)) - 1);
            return physical(s, (entry & mask) + offset, entry & AEMU_MI_PTE_SYSTEM, size, access);
        }
        unsigned next = shift > leaf_bits ? shift - 9 : 0;
        if (shift == leaf_bits) {
            next = entry >> 59;
            further = next != 0;
        }
        if (next >= shift) {
            return NULL;
        }
        bits = shift - next;
        shift = next;
    }
}

static uint8_t *mmhub_dma(MIPCI *s, uint64_t addr, size_t size, unsigned access)
{
    /* Management and media DMA share VMID 0. A GART page need not
     * be contiguous with its virtual neighbour, even above the FB. */
    if (!size || (!framebuffer(addr) && size > PAGE_BYTES - (addr & (PAGE_BYTES - 1)))) {
        return NULL;
    }
    return translate(s, &s->mmhub, 0, addr, size, access);
}

static uint8_t *map(MIQueue *q, uint64_t addr, size_t size, unsigned access)
{
    VMHub *hub = queue_hub(q);
    uint8_t *p = translate(q->gpu, hub, vmid(q), addr, size, access);
    if (!p || (hub->vm[vmid(q)].control & 1 &&
               size > PAGE_BYTES - (addr & (PAGE_BYTES - 1)))) {
        if (hub->fault_status) {
            hub->fault_status |= 1; /* MORE_FAULTS preserves the first page */
        } else {
            hub->fault_status = (vmid(q) << 20) | access;
            if (access & MI_WRITE) {
                hub->fault_status |= 1u << 18;
            }
            hub->fault_addr = addr;
        }
        fault(q, AEMU_ACCEL_DMA_ERROR, access, addr);
        return NULL;
    }
    return p;
}

static void split_commit(MIQueue *q)
{
    if (q->split.lo) {
        memcpy(q->split.lo, q->split.data, q->split.first);
        memcpy(q->split.hi, q->split.data + q->split.first, q->split.second);
        q->split.lo = NULL;
    }
}

static uint8_t *shader_map(void *opaque, uint64_t addr, size_t size, unsigned access)
{
    MIQueue *q = opaque;
    split_commit(q);
    unsigned first = PAGE_BYTES - (addr & (PAGE_BYTES - 1));
    if (size <= first || !(queue_hub(q)->vm[vmid(q)].control & 1)) {
        return map(q, addr, size, access);
    }
    if (size > sizeof(q->split.data) || addr > UINT64_MAX - first) {
        fault(q, AEMU_ACCEL_DMA_ERROR, access, addr);
        return NULL;
    }
    uint8_t *lo = map(q, addr, first, access);
    uint8_t *hi = map(q, addr + first, size - first, access);
    if (!lo || !hi) {
        return NULL;
    }
    if (access & (MI_READ | MI_EXEC)) {
        memcpy(q->split.data, lo, first);
        memcpy(q->split.data + first, hi, size - first);
    }
    if (access & MI_WRITE) {
        q->split.lo = lo;
        q->split.hi = hi;
        q->split.first = first;
        q->split.second = size - first;
    }
    return q->split.data;
}
