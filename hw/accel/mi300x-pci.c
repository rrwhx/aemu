/* AMD Instinct MI300X PCIe compute endpoint (gfx942).
 *
 * Use the GC 9.4.3 queue and graphics VM register layout, SDMA 4.4.2
 * command streams and AMDHSA packets. Firmware-independent bootstrap
 * and completion diagnostics are described in include/aemu/mi300x.h.
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "hw/pci/pci.h"
#include "aemu/mi300x.h"
#include "mi300x/discovery.h"
#include "mi300x/engine.h"
#include "mi300x/psp.h"
#include "mi300x/smu.h"
#include "mi300x/media.h"

#include <linux/pci_regs.h>
#include "qemu/anon-memory.h"

enum {
    CP_QUEUES = 2 * 4 * 8, /* two MECs, four pipes and eight queues per pipe */
    SDMA_QUEUES = 10,      /* graphics, page and eight user queues on SDMA0 */
    QUEUES = CP_QUEUES + SDMA_QUEUES,
    VMIDS = 16,
    PAGE_BYTES = 4096,
    VM_SEM = AEMU_MI_GC(0x871),
    VM_INVALIDATE = AEMU_MI_GC(0x883),
    VM_ACK = AEMU_MI_GC(0x895),
    VM_ENGINES = 18,
    COMPUTE = AEMU_MI_GC(0xe00),
    COMPUTE_REGS = 0x60,
    SCRATCH = 0xc040 * 4, /* regSCRATCH_REG0, GC segment 1 */
    SCRATCH_COUNT = 8,
    IH_LUT = 0x10a0 * 4,
    IH_CONTROL = (0x10a0 + 0x80) * 4,
    IH_BASE = IH_CONTROL + 4,
    IH_BASE_HI = IH_CONTROL + 8,
    IH_RPTR = IH_CONTROL + 12,
    IH_WPTR = IH_CONTROL + 16,
    IH_REPORT_HI = IH_CONTROL + 20,
    IH_REPORT = IH_CONTROL + 24,
    IH_DB = IH_CONTROL + 28,
};

typedef struct VMContext {
    uint32_t control;
    uint64_t base, start, end;
} VMContext;

typedef struct VMHub {
    VMContext vm[VMIDS];
    uint32_t ack[VM_ENGINES], fault_status;
    uint64_t fault_addr;
} VMHub;

typedef struct IndirectBuffer {
    uint64_t addr;
    uint32_t length, pos, vmid;
    uint64_t signal;
} IndirectBuffer;

typedef struct MITransfer {
    enum { LINEAR_COPY,
           CONSTANT_FILL,
           PTE_FILL,
           INLINE_WRITE } kind;
    uint64_t src, dst, value, stride;
    uint32_t left, done, header;
    bool backwards;
} MITransfer;

typedef struct MIQueue {
    struct MIPCI* gpu;
    unsigned index;
    uint64_t base, report, poll, head, tail, queue_ptr;
    uint64_t wptr; /* Programmed units: dwords for CP, bytes for SDMA. */
    uint32_t control, doorbell, db_offset, db_hi, aql, vmid;
    uint32_t limit;
    bool active, computing, poll_pending, minor_update;
    AccelCommand cmd;
    AccelDevice* core;
    uint32_t sh[COMPUTE_REGS];
    IndirectBuffer ib;
    MITransfer move;
    uint32_t packet_bytes;
    uint64_t resources;
    uint16_t vmid_mask;
    uint8_t process;
    bool is_hiq, managed;
    uint64_t mqd;
    /* A scalar or vector access spans at most two GPU pages. */
    struct {
        uint8_t data[64];
        uint8_t *lo, *hi;
        unsigned first, second;
    } split;
} MIQueue;

typedef struct MIInterrupt {
    uint64_t base, report;
    uint32_t control, rptr, wptr, doorbell;
    uint16_t pasid[2 * VMIDS];
    bool overflow;
} MIInterrupt;

typedef struct MIPCI {
    PCIDevice parent;
    DeviceTimer timer;
    AnonMemory vram;
    uint8_t rom[MI300X_ROM_SIZE];
    uint32_t bank, mm_index, mm_index_hi, grbm;
    VMHub gfxhub, mmhub;
    MIPSP psp;
    MISMU smu;
    MIMedia media;
    MIInterrupt ih;
    uint64_t smn;
    uint32_t ecc_select[32];
    uint32_t scratch[SCRATCH_COUNT];
    uint32_t hdp_done, iq_wait[2], wave_limit[10];
    MIQueue q[QUEUES];
    unsigned sdma_sel, next;
} MIPCI;

static bool is_sdma(const MIQueue* q) {
    return q->index >= CP_QUEUES;
}

static bool ih_enabled(const MIInterrupt* ih);

static void irq_update(MIPCI* s) {
    bool level = ih_enabled(&s->ih) && (s->ih.rptr != s->ih.wptr || s->ih.overflow);
    for (unsigned i = 0; i < QUEUES; i++) {
        const AccelCommand* cmd = &s->q[i].cmd;
        if (accel_irq_pending(cmd)) {
            level = true;
            break;
        }
    }
    pci_set_irq(&s->parent, level);
}

static void notify(MIQueue* q) {
    PCIDevice* dev = &q->gpu->parent;
    if (pci_msix_enabled(dev) || pci_msi_enabled(dev)) {
        pci_notify(dev, q->index);
    } else {
        irq_update(q->gpu);
    }
}

static bool fault(MIQueue* q, unsigned code, uint32_t detail, uint64_t address) {
    if (q->cmd.status != AEMU_ACCEL_FAULT) {
        q->cmd.status = AEMU_ACCEL_FAULT;
        q->cmd.error = code;
        q->cmd.detail = detail;
        q->cmd.fault = address;
        if (q->cmd.irq_enabled) {
            notify(q);
        }
    }
    return false;
}

static uint8_t* local_span(MIPCI* s, uint64_t offset, size_t bytes) {
    return anon_memory_span(&s->vram, offset, bytes);
}

static unsigned vmid(const MIQueue* q) {
    return q->ib.length ? q->ib.vmid : q->vmid;
}

#include "mi300x/vm.c.inc"
#include "mi300x/smu.c.inc"
#include "mi300x/interrupt.c.inc"
#include "mi300x/media.c.inc"
#include "mi300x/psp.c.inc"

static unsigned ring_size(const MIQueue* q) {
    unsigned shift = is_sdma(q) ? 2 + extract32(q->control, 1, 5) : 3 + (q->control & 63);
    return shift <= 30 ? 1u << shift : 0;
}

static uint64_t stream_address(const MIQueue* q, uint32_t off) {
    if (q->ib.length) {
        return q->ib.addr + q->ib.pos + off;
    }
    return (q->base << 8) + ((q->head + off) & (ring_size(q) - 1));
}

static unsigned available(const MIQueue* q) {
    return q->ib.length ? q->ib.length - q->ib.pos : q->tail - q->head;
}

static bool read_words(MIQueue* q, uint32_t offset, uint32_t* words, unsigned n) {
    if (offset > available(q) || n > (available(q) - offset) / 4) {
        return fault(q, AEMU_ACCEL_BAD_COMMAND, n, stream_address(q, 0));
    }
    for (unsigned i = 0; i < n; i++) {
        uint8_t* p = map(q, stream_address(q, offset + 4 * i), 4, MI_READ);
        if (!p) {
            return false;
        }
        words[i] = ldl_le_p(p);
    }
    return true;
}

static bool signal_event(void* opaque, uint32_t event_id) {
    return interrupt_vector(opaque, 181, event_id); /* CP_END_OF_PIPE */
}

static bool ensure_core(MIQueue* q, uint64_t packet) {
    if (!q->core) {
        q->core = mi300x_core_new(q->gpu->parent.parent_obj.machine, shader_map, signal_event, q);
        if (!q->core) {
            return fault(q, AEMU_ACCEL_NO_MEMORY, 0, packet);
        }
    }
    return true;
}

/* The indirect buffer is a substream. Do not advance the parent read
 * pointer until the submitted indirect buffer has run to completion. */
static bool end_packet(MIQueue* q) {
    if (q->ib.length) {
        q->ib.pos += q->packet_bytes;
        if (q->ib.pos < q->ib.length) {
            return true;
        }
        if (q->ib.signal && !mi300x_complete_signal(q->core, q->ib.signal)) {
            AccelCommand* cmd = &q->core->cmd;
            return fault(q, cmd->error, cmd->detail, cmd->fault);
        }
        q->ib = (IndirectBuffer){0};
        q->packet_bytes = q->aql ? 64 : is_sdma(q) ? 24
                                                   : 16;
    }
    if (q->aql && (q->control & AEMU_MI_CP_SLOT_WPTR)) {
        /* On a slot-based AQL ring hand the entry back to its producer
         * before publishing the new read index. */
        uint8_t* slot = map(q, stream_address(q, 0), 2, MI_WRITE);
        if (!slot) {
            return false;
        }
        stw_le_p(slot, 1); /* HSA_PACKET_TYPE_INVALID */
    }
    q->head += q->packet_bytes;
    q->cmd.completed++;
    if (q->report && (!is_sdma(q) || (q->control & AEMU_MI_SDMA_RPTR_WRITEBACK))) {
        unsigned bytes = (is_sdma(q) || q->aql) ? 8 : 4;
        uint8_t* p = map(q, q->report, bytes, MI_WRITE);
        if (!p) {
            return false;
        }
        uint64_t ptr = q->aql ? q->head / 64 : is_sdma(q) ? q->head
                                                          : q->head / 4;
        stn_le_p(p, bytes, ptr);
    }
    return true;
}

static bool indirect(MIQueue* q, uint64_t addr, uint32_t words, unsigned context) {
    if (q->ib.length || (addr & 3) || !words || words > (1u << 24) ||
        addr > UINT64_MAX - words * 4) {
        return fault(q, AEMU_ACCEL_BAD_COMMAND, words, addr);
    }
    /* A user queue always runs in its assigned context. Kernel rings
     * can select a process VMID when submitting a user buffer. */
    q->ib = (IndirectBuffer){
        .addr = addr,
        .length = 4 * words,
        .vmid = q->vmid ? q->vmid : context,
    };
    return true;
}

static bool dispatch(MIQueue* q, uint64_t packet, const MIProgram* program) {
    if (q->cmd.steps >= q->limit) {
        return fault(q, AEMU_ACCEL_LIMIT, 0, packet);
    }
    if (!ensure_core(q, packet)) {
        return false;
    }
    mi300x_submit(q->core, packet, q->queue_ptr, q->head / 64, program,
                  q->limit - q->cmd.steps);
    q->computing = true;
    return true;
}

static bool execute(MIQueue* q) {
    AccelDevice* dev = q->core;
    uint64_t before = dev->cmd.steps;
    if (dev->cmd.status == AEMU_ACCEL_BUSY) {
        accel_run(dev);
        split_commit(q);
    }
    q->cmd.steps += dev->cmd.steps - before;
    if (dev->cmd.status == AEMU_ACCEL_BUSY) {
        return true;
    }
    q->computing = false;
    if (dev->cmd.status != AEMU_ACCEL_DONE) {
        return fault(q, dev->cmd.error, dev->cmd.detail, dev->cmd.fault);
    }
    return end_packet(q);
}

static bool aql(MIQueue* q) {
    uint64_t addr = stream_address(q, 0);
    uint8_t* slot = map(q, addr, 64, MI_READ);
    if (!slot) {
        return false;
    }
    if (slot[0] == 1 && (q->control & AEMU_MI_CP_SLOT_WPTR)) {
        /* Another producer may ring a later slot before the head is valid. */
        return true;
    }
    if (!slot[0] && lduw_le_p(slot + 2) == 1) {
        /* ROCr's AMD_AQL_FORMAT_PM4_IB wraps a single INDIRECT_BUFFER
         * command, notably for instruction-cache maintenance after a load. */
        uint32_t header = ldl_le_p(slot + 4);
        uint32_t control = ldl_le_p(slot + 16);
        if ((header >> 8) != 0xc0023f || !(control & (1u << 23)) ||
            ldl_le_p(slot + 20) != 10) {
            return fault(q, AEMU_ACCEL_BAD_COMMAND, header, addr);
        }
        if (!ensure_core(q, addr) ||
            !indirect(q, ldq_le_p(slot + 8), control & 0xfffff, q->vmid)) {
            return false;
        }
        q->ib.signal = ldq_le_p(slot + 56);
        return true;
    }
    q->packet_bytes = 64;
    return dispatch(q, addr, NULL);
}

static void kick(MIQueue* q, uint64_t value, bool doorbell) {
    uint32_t size = ring_size(q);
    unsigned shift = q->aql && doorbell ? 6 : is_sdma(q) ? 0
                                                         : 2;
    if (!q->active || q->cmd.status == AEMU_ACCEL_FAULT) {
        return;
    }
    if (q->aql && doorbell) {
        if (value == UINT64_MAX) {
            fault(q, AEMU_ACCEL_BAD_COMMAND, value, value);
            return;
        }
        value++;
    }
    uint64_t tail = value << shift;
    if (tail < q->tail && q->aql && (q->control & AEMU_MI_CP_WPP_CLAMP) &&
        value <= (UINT64_MAX >> shift)) {
        return; /* An earlier producer published its slot late. */
    }
    if (size < (q->aql ? 64 : 4) || q->base > ((UINT64_MAX - (size - 1)) >> 8) ||
        value > (UINT64_MAX >> shift) || tail < q->tail || tail < q->head ||
        tail - q->head > size || ((tail | q->head) & (q->aql ? 63 : 3))) {
        fault(q, AEMU_ACCEL_BAD_COMMAND, value, tail);
        return;
    }
    q->wptr = is_sdma(q) ? tail : tail >> 2;
    if (tail == q->head) {
        return;
    }
    q->tail = tail;
    if (q->cmd.status != AEMU_ACCEL_BUSY) {
        q->cmd = (AccelCommand){.status = AEMU_ACCEL_BUSY, .irq_enabled = q->cmd.irq_enabled};
        irq_update(q->gpu);
    }
    device_timer_kick(&q->gpu->timer);
}

/* A one-shot poll reads the next write index, while an AQL doorbell
 * carries the last published packet ID. Fetch in the ring's VM context. */
static void queue_poll(MIQueue* q) {
    q->poll_pending = false;
    if (q->poll & 7) {
        fault(q, AEMU_ACCEL_BAD_COMMAND, 8, q->poll);
        return;
    }
    uint8_t* p = map(q, q->poll, 8, MI_READ);
    if (p) {
        uint64_t next = ldq_le_p(p);
        if (q->aql && next > (UINT64_MAX >> 6)) {
            fault(q, AEMU_ACCEL_BAD_COMMAND, next, q->poll);
            return;
        }
        kick(q, q->aql ? next << 4 : next, false);
    }
}

static void queue_activate(MIQueue* q) {
    /* PM4 saves a 32-bit RPTR and a 64-bit WPTR, both in dwords.
     * Restore the most recent read position at or before the producer. */
    if (!is_sdma(q) && !q->aql && (q->wptr >> 32) && q->wptr <= (UINT64_MAX >> 2)) {
        uint64_t read = mi_pair(q->head >> 2, q->wptr >> 32);
        if (read > q->wptr) {
            read -= UINT64_C(1) << 32;
        }
        q->head = q->tail = read << 2;
    }
    q->active = true;
    if (q->poll_pending) {
        queue_poll(q);
    } else if (!q->minor_update && q->wptr != (is_sdma(q) ? q->head : q->head >> 2)) {
        kick(q, q->wptr, false);
    }
}

/* Only discard work in flight. The driver saves RPTR after disabling
 * the ring, and ACK allows a producer to retry an unretired packet. */
static void discard_work(MIQueue* q) {
    q->computing = q->poll_pending = q->minor_update = false;
    q->cmd = (AccelCommand){.irq_enabled = q->cmd.irq_enabled};
    q->ib = (IndirectBuffer){0};
    q->move = (MITransfer){0};
    q->tail = q->head;
    if (q->core) {
        accel_reset(q->core);
    }
}

static void queue_stop(MIQueue* q) {
    q->active = false;
    discard_work(q);
    irq_update(q->gpu);
}

static void queue_reset(MIQueue* q) {
    if (q->core) {
        accel_cleanup(q->core);
        free(q->core);
    }
    *q = (MIQueue){.gpu = q->gpu, .index = q->index, .limit = AEMU_MI_DEFAULT_LIMIT};
}

#include "mi300x/registers.c.inc"
#include "mi300x/packets.c.inc"

static void progress(MIQueue* q) {
    if (q->computing) {
        execute(q);
    } else if (q->move.left) {
        transfer(q);
    } else if (q->cmd.steps >= q->limit) {
        fault(q, AEMU_ACCEL_LIMIT, 0, stream_address(q, 0));
    } else if (is_sdma(q)) {
        q->cmd.steps++;
        sdma(q);
    } else if (q->aql && !q->ib.length) {
        aql(q);
    } else {
        q->cmd.steps++;
        pm4(q);
    }
    if (q->cmd.status == AEMU_ACCEL_BUSY && q->poll_pending && !q->ib.length) {
        queue_poll(q);
    }
    if (q->cmd.status == AEMU_ACCEL_BUSY && q->head == q->tail) {
        q->cmd.status = AEMU_ACCEL_DONE;
        if (q->cmd.irq_enabled) {
            notify(q);
        }
    }
}

/* One queue gets a bounded slice at a time, so a stalled barrier or a
 * long DMA can never starve another queue or the guest CPU. */
static uint32_t run(void* opaque) {
    MIPCI* s = opaque;
    for (unsigned i = 0; i < QUEUES; i++) {
        unsigned index = s->next;
        s->next = (s->next + 1) % QUEUES;
        MIQueue* q = &s->q[index];
        if (q->cmd.status == AEMU_ACCEL_BUSY) {
            progress(q);
            return 1;
        }
    }
    return 0;
}

static uint64_t read_bar(PCIDevice* dev, unsigned bar, uint64_t off, unsigned size) {
    MIPCI* s = (MIPCI*)dev;
    if (bar == 0) {
        return ldn_le_p(s->vram.data + (uint64_t)s->bank * AEMU_MI_BAR0_SIZE + off, size);
    }
    if (bar == 5 && (size == 4 || size == 8)) {
        return size == 8 ? PCI_REG_READ64(mmio_read, s, off) : mmio_read(s, off);
    }
    return 0;
}

static void write_bar(PCIDevice* dev, unsigned bar, uint64_t off, uint64_t value, unsigned size) {
    MIPCI* s = (MIPCI*)dev;
    if (bar == 0) {
        stn_le_p(s->vram.data + (uint64_t)s->bank * AEMU_MI_BAR0_SIZE + off, size, value);
    } else if (bar == 2 && (size == 4 || size == 8)) {
        if (media_doorbell(s, off, value)) {
            return;
        }
        if ((s->ih.doorbell & (1u << 28)) && off == 4 * (s->ih.doorbell & 0x03ffffff)) {
            ih_write(s, IH_RPTR, value);
            return;
        }
        for (unsigned i = 0; i < QUEUES; i++) {
            MIQueue* q = &s->q[i];
            unsigned enable = is_sdma(q) ? AEMU_MI_SDMA_DOORBELL_ENABLE : AEMU_MI_CP_DOORBELL_ENABLE;
            if (!q->active || !(q->doorbell & enable)) {
                continue;
            }
            if (off == q->db_offset) {
                if (size == 8) {
                    q->db_hi = value >> 32;
                }
                kick(q, mi_pair(value, q->db_hi), true);
            } else if (size == 4 && off == (uint64_t)q->db_offset + 4) {
                q->db_hi = value;
            }
        }
    } else if (bar == 5 && (size == 4 || size == 8)) {
        if (size == 8) {
            PCI_REG_WRITE64(mmio_write, s, off, value);
        } else {
            mmio_write(s, off, value);
        }
    }
}

static void reset(PCIDevice* dev) {
    MIPCI* s = (MIPCI*)dev;
    for (unsigned i = 0; i < QUEUES; i++) {
        s->q[i].gpu = s;
        s->q[i].index = i;
        queue_reset(&s->q[i]);
    }
    s->gfxhub = s->mmhub = (VMHub){0};
    memset(s->scratch, 0, sizeof(s->scratch));
    memset(s->iq_wait, 0, sizeof(s->iq_wait));
    memset(s->wave_limit, 0, sizeof(s->wave_limit));
    s->hdp_done = 0;
    psp_reset(s);
    smu_reset(s);
    media_reset(s);
    s->ih = (MIInterrupt){0};
    s->smn = 0;
    memset(s->ecc_select, 0, sizeof(s->ecc_select));
    s->grbm = s->bank = s->sdma_sel = s->next = 0;
    s->mm_index = s->mm_index_hi = 0;
    anon_memory_reset(&s->vram);
    mi300x_discovery_init(s->vram.data, s->vram.size);
}

static void destroy(PCIDevice* dev) {
    MIPCI* s = (MIPCI*)dev;
    for (unsigned i = 0; i < QUEUES; i++) {
        queue_reset(&s->q[i]);
    }
    anon_memory_destroy(&s->vram);
}

bool mi300x_pci_attach(PCIBus* bus, AccelConfig config) {
    static const PCIDeviceOps ops = {
        .kind = DEVICE_MI300X,
        .read = read_bar,
        .write = write_bar,
        .unaligned_bars = 1u << 0, /* VRAM */
        .reset = reset,
        .destroy = destroy,
    };
    PCIDevice* dev = pci_device_new(bus, sizeof(MIPCI), &ops, 0x1002, 0x74a1, 0x038000, 0);
    if (!dev) {
        return false;
    }
    MIPCI* s = (MIPCI*)dev;
    if (!anon_memory_init(&s->vram, AEMU_MI_VRAM_SIZE)) {
        return pci_device_finish(dev, false);
    }
    mi300x_rom_init(s->rom);
    bool ok = pci_register_bar(dev, 0, AEMU_MI_BAR0_SIZE, PCI_BAR_64 | PCI_BAR_PREFETCH) &&
              pci_register_bar(dev, 2, AEMU_MI_BAR2_SIZE, PCI_BAR_64 | PCI_BAR_PREFETCH) &&
              pci_register_bar(dev, 5, AEMU_MI_BAR5_SIZE, 0) &&
              pci_register_rom(dev, s->rom, sizeof(s->rom)) && pci_add_msi(dev) &&
              pci_add_msix(dev, AEMU_MI_MSIX_VECTORS, 5, AEMU_MI_MSIX_TABLE, AEMU_MI_MSIX_PBA) &&
              pci_timer_init(dev, &s->timer, run, s, true);
    return pci_device_finish(dev, ok);
}
