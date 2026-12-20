/* GB100 GPU address translation, apertures and access permissions. */
#include "qemu/osdep.h"
#include "qemu/emu-utils.h"
#include "gb100.h"
#include "capture.h"

uint8_t* gb100_vram(GB100* s, uint64_t addr, unsigned size) {
    return anon_memory_span(&s->fb, addr, size);
}

static uint64_t physical_address(uint64_t entry, unsigned shift, uint64_t offset) {
    uint64_t mask = UINT64_C(0xfffffffffffff) & -(UINT64_C(1) << shift);
    return (entry & mask) + offset;
}

/* NV_MMU_VER3. Directory entries encode FB as 1, leaf entries encode
 * it as 0. Apertures 2 and 3 both go through PCI bus-master DMA. */
static uint8_t* physical(GB100* s, uint64_t entry, unsigned shift, uint64_t offset,
                         unsigned size, DMAAccess access) {
    uint64_t addr = physical_address(entry, shift, offset);
    unsigned ap = (entry >> 1) & 3;
    if (ap >= 2) {
        return pci_dma_map(&s->pci, addr, size, access);
    }
    unsigned local = (entry & 1) ? 0 : 1;
    return ap == local ? gb100_vram(s, addr, size) : NULL;
}

/* The PEER aperture names a framebuffer address. R580 programs the
 * remote XAL domain (BAR0) and write mailbox (BAR1) for each peer ID.
 * Resolve both against the current bus on every translation. Never save
 * another device's host pointer across BAR relocation, D3hot or FLR. */
static uint8_t* peer_memory(GB100* s, unsigned id, uint64_t addr, unsigned size,
                            DMAAccess access) {
    Gsp* g = &s->gsp;
    if (!(g->peer_mask & (1u << id)) || access == DMA_RW) {
        return NULL; /* No peer AtomicOps. */
    }
    PCIDevice* dev = pci_peer_bar(&s->pci, g->peer_domain[id], 0, 0x826000);
    uint64_t mailbox = g->peer_mailbox[id];
    if (!dev || dev == &s->pci || dev->ops != s->pci.ops ||
        pci_peer_bar(&s->pci, mailbox, 1, mailbox & (pci_bar_size(dev, 1) - 1)) != dev) {
        return NULL;
    }
    GB100* peer = (GB100*)dev;
    unsigned reverse = g->peer_reverse[id];
    if (!peer->gsp.active || !(peer->gsp.peer_mask & (1u << reverse)) ||
        pci_peer_bar(dev, peer->gsp.peer_domain[reverse], 0, 0x826000) != &s->pci) {
        return NULL;
    }
    qemu_log_mask(CPU_LOG_GB100_CMD, "gb100 peer %u->%u fb=%#" PRIx64 " bytes=%u access=%u\n",
                  s->pci.devfn, dev->devfn, addr, size, access);
    return gb100_vram(peer, addr, size);
}

/* Different requesters share the page walk but have distinct
 * permissions, fault consumers and special register apertures. */
typedef enum { MAP_BAR,
               MAP_CHANNEL,
               MAP_COPY,
               MAP_SHADER,
               MAP_PCAS } Requester;

typedef struct Translation {
    Requester requester;
    DMAAtomicOp atomic;
    unsigned fault;
    uint32_t mmio;
    unsigned counted_aperture;
    bool doorbell;
    uint8_t* atomic_page;
} Translation;

/* PCF privilege and atomic restrictions apply only to shader requests.
 * Return the reason that denied this access, even when several bits are set. */
static unsigned leaf_fault(uint64_t desc, Requester requester, DMAAccess access) {
    unsigned pcf = (desc >> 3) & 31;
    bool shader = requester == MAP_SHADER || requester == MAP_PCAS;
    if (!(desc & 1)) {
        return FAULT_PTE;
    }
    if (shader && (pcf & 2)) {
        return FAULT_PRIV;
    }
    if ((access & DMA_WRITE) && (pcf & 4)) {
        return FAULT_RO;
    }
    return shader && access == DMA_RW && (pcf & 8) ? FAULT_ATOMIC : 0;
}

static uint8_t* walk(GB100* s, uint64_t desc, unsigned root_shift, uint64_t va,
                     unsigned size, DMAAccess access, Translation* result) {
    static const unsigned levels[] = {56, 47, 38, 29, 21};
    unsigned level = 0;
    while (level < ARRAY_SIZE(levels) && levels[level] != root_shift) {
        level++;
    }
    if (!desc || level == ARRAY_SIZE(levels) || va >> root_shift) {
        return NULL;
    }
    result->fault = FAULT_PTE;
    unsigned shift = levels[level];
    while (!(desc & 1) && shift > 21) {
        unsigned next = levels[++level];
        uint64_t index = (va & ((UINT64_C(1) << shift) - 1)) >> next;
        bool dual = next == 21;
        unsigned stride = dual ? 16 : 8;
        const uint8_t* p = physical(s, desc, 12, index * stride, stride, DMA_READ);
        if (!p) {
            return NULL;
        }
        desc = ldq_le_p(p);
        if (dual && !(desc & 1)) {
            uint64_t small = ldq_le_p(p + 8);
            uint64_t off = va & 0x1fffff;
            if (small & 6) {
                const uint8_t* pte = physical(s, small, 12, (off >> 12) * 8, 8, DMA_READ);
                if (!pte) {
                    return NULL;
                }
                uint64_t value = ldq_le_p(pte);
                if (value) {
                    desc = value;
                    shift = 12;
                    break;
                }
            }
            const uint8_t* pte = physical(s, desc, 8, (off >> 16) * 8, 8, DMA_READ);
            if (!pte) {
                return NULL;
            }
            desc = ldq_le_p(pte);
            shift = 16;
            break;
        }
        shift = next;
    }
    unsigned pcf = (desc >> 3) & 31;
    result->fault = leaf_fault(desc, result->requester, access);
    if (result->fault) {
        if (result->requester != MAP_BAR && result->requester != MAP_CHANNEL) {
            qemu_log_mask(CPU_LOG_GB100, "gb100 MMU %s va=%#" PRIx64 " access=%s pcf=%#x\n",
                          desc & 1 ? "protection" : "unmapped", va,
                          access == DMA_RW ? "atomic" : access == DMA_WRITE ? "write"
                                                                            : "read",
                          pcf);
        }
        return NULL;
    }
    /* A valid translation followed by a DMA or aperture failure is a
     * device error. UVM cannot fix it by replacing the PTE. */
    uint64_t span = UINT64_C(1) << shift;
    uint64_t offset = va & (span - 1);
    if (size > span - offset) {
        return NULL;
    }
    /* Special PTEs address device registers. A shader reduction to
     * the PCAS page and an access via BAR1 have different targets.
     * Never return host RAM, even to the page translation cache. */
    if (((desc >> 8) & 15) == 15) {
        if (result->requester == MAP_PCAS && shift == 12 && !offset && desc == 0xf0f) {
            result->doorbell = true;
        }
        if (result->requester == MAP_BAR && shift == 12 && (desc & UINT64_C(0xffffffffff000)) == 0x30000) {
            result->mmio = 0xbb0000 + offset;
        }
        return NULL;
    }
    /* NV_MMU_VER3_PTE_APERTURE in NVIDIA dev_mmu.h. */
    enum { VRAM,
           PEER,
           SYS_COHERENT,
           SYS_NONCOHERENT };
    unsigned aperture = (desc >> 1) & 3;
    if (aperture == PEER && result->requester != MAP_BAR) {
        return peer_memory(s, desc >> 61, physical_address(desc, shift, offset), size, access);
    }
    uint8_t* ptr;
    /* Only a local VRAM leaf authorizes all atomic operations on the
     * entire page. System memory still needs per-request PCIe checks and
     * access counters. The permission and special-PTE checks precede this. */
    if (result->atomic && aperture == VRAM) {
        unsigned off = offset % B200_PAGE_SIZE;
        if (size <= B200_PAGE_SIZE - off) {
            result->atomic_page = physical(s, desc, shift, offset - off, B200_PAGE_SIZE, access);
            if (result->atomic_page) {
                return result->atomic_page + off;
            }
        }
    }
    if (result->atomic && aperture == SYS_COHERENT && pci_atomic_enabled(&s->pci) &&
        pci_atomic_supported(result->atomic, size)) {
        /* Only coherent system memory can take the PCIe path. Other
         * targets retain the GPU's own read-modify-write semantics. */
        uint64_t dma = physical_address(desc, shift, offset);
        ptr = pci_dma_atomic_map(&s->pci, dma, size, result->atomic);
        if (ptr) {
            qemu_log_mask(CPU_LOG_GB100_CMD,
                          "gb100 PCIe atomic op=%u bytes=%u iova=%#" PRIx64 "\n",
                          result->atomic, size, dma);
        }
    } else {
        ptr = physical(s, desc, shift, offset, size, access);
    }
    /* NV_MMU_VER3 ACE is active low. Count shader translations to
     * system memory, excluding BAR, RM and special doorbell lookups. */
    if (ptr && result->requester == MAP_SHADER && !(pcf & 16) && aperture >= SYS_COHERENT) {
        result->counted_aperture = aperture;
    }
    return ptr;
}

uint8_t* gb100_aperture(GB100* s, unsigned bar, uint64_t off, unsigned size,
                        DMAAccess access, uint32_t* mmio) {
    if (!bar) {
        return gb100_vram(s, ((uint64_t)s->window << 16) + off - 0x700000, size);
    }
    /* R620 also maps the USERMODE doorbell through BAR2 at PCI BAR3. */
    unsigned idx = bar == 1 ? 0 : 1;
    uint64_t root = s->gsp.pde[idx];
    unsigned shift = s->gsp.shift[idx];
    if (bar == 1 && !root && s->gsp.active) {
        root = ldq_le_p(s->fb.data + GB100_BAR1_PDB);
        shift = 56;
    }
    Translation result = {.requester = MAP_BAR};
    uint8_t* p = walk(s, root, shift, off, size, access, &result);
    *mmio = result.mmio;
    return p;
}

static uint8_t* map_va(GB100* s, GspChannel* c, uint64_t va, unsigned size,
                       DMAAccess access, Translation* result) {
    uint64_t pdb = c ? gsp_pdb(c->owner->va) : 0;
    /* The channel's two root entries each cover 2^56 bytes. */
    if (!pdb || (pdb & 4095) || pdb > s->fb.size - 16 || (va >> 57)) {
        return NULL;
    }
    uint64_t desc = ldq_le_p(s->fb.data + pdb + 8 * (va >> 56));
    return walk(s, desc, 56, extract64(va, 0, 56), size, access, result);
}

uint8_t* gb100_channel_map(GB100* s, GspChannel* c, uint64_t va, unsigned size,
                           DMAAccess access) {
    Translation result = {.requester = MAP_CHANNEL};
    uint8_t* p = map_va(s, c, va, size, access, &result);
    /* Command and semaphore accesses are outside the SM replay path.
     * UVM handles PBDMA faults through a separate RM shadow queue
     * (uvm_gpu_non_replayable_faults.c). Until that path is modeled,
     * report the failed translation and stop just the issuing channel. */
    if (!p && result.fault) {
        gb100_channel_fault(s, c, 31, va);
    }
    return p;
}

/* Captures and code fingerprints must not generate MMU faults or
 * access samples, including on a speculative read past the code. */
uint8_t* gb100_probe_map(void* opaque, uint64_t addr, unsigned size, DMAAccess access) {
    ComputeContext* ctx = opaque;
    Translation result = {.requester = MAP_CHANNEL};
    return map_va(ctx->gpu, ctx->channel, addr, size, access, &result);
}

uint8_t* gb100_copy_map(GB100* s, GspChannel* c, uint64_t va, unsigned bytes, DMAAccess access) {
    Translation result = {.requester = MAP_COPY};
    uint8_t* ptr = map_va(s, c, va, bytes, access, &result);
    if (!ptr && result.fault) {
        gb100_post_fault(s, c, va, access, result.fault);
    }
    return ptr;
}

static uint8_t* sm_translate(ComputeContext* ctx, uint64_t addr, unsigned bytes,
                             DMAAccess access, DMAAtomicOp atomic) {
    Translation result = {.requester = MAP_SHADER, .atomic = atomic};
    uint8_t* p = map_va(ctx->gpu, ctx->channel, addr, bytes, access, &result);
    ctx->fault_type = result.fault;
    if (result.atomic_page) {
        ctx->engine.vm.atomic = (GpuMapping){
            .base = addr - addr % B200_PAGE_SIZE,
            .host = result.atomic_page,
            .size = B200_PAGE_SIZE,
        };
    }
    if (result.counted_aperture) {
        /* Preserve VA bit 56, which selected the page directory. */
        gb100_count_access(ctx->gpu, ctx->channel, addr, result.counted_aperture);
    }
    return p;
}

static uint8_t* sm_map_exact(void* opaque, uint64_t addr, unsigned bytes, DMAAccess access) {
    return sm_translate(opaque, addr, bytes, access, DMA_ATOMIC_NONE);
}

uint8_t* gb100_sm_atomic(void* opaque, uint64_t addr, unsigned bytes, DMAAtomicOp op) {
    ComputeContext* ctx = opaque;
    uint8_t* p = b200_cached_ptr(&ctx->engine.vm.atomic, addr, bytes);
    if (!p) {
        p = sm_translate(ctx, addr, bytes, DMA_RW, op);
    }
    if (p && ctx->engine.capture) {
        b200_capture_access(&ctx->engine, addr, bytes, DMA_RW, p, NULL);
    }
    return p;
}

uint8_t* gb100_sm_map(void* opaque, uint64_t addr, unsigned bytes,
                      DMAAccess access, GpuMapping* range) {
    return b200_map_page(sm_map_exact, opaque, addr, bytes, access, range);
}

bool gb100_sm_is_doorbell(void* opaque, uint64_t addr) {
    ComputeContext* ctx = opaque;
    Translation result = {.requester = MAP_PCAS};
    if (!(addr & 4095)) {
        map_va(ctx->gpu, ctx->channel, addr, 8, DMA_RW, &result);
    }
    return result.doorbell;
}
