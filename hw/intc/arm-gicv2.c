/* One CPU, 64 base GICv2 inputs and one optional 64-vector GICv2m frame. */
#include "qemu/osdep.h"
#include "hw/intc/arm-gicv2.h"
#include "migration/stream.h"

enum {
    GICV2_SPURIOUS_IRQ = 1023,
    GICV2M_FIRST_SPI = 64,
    GICV2M_COUNT = 64,
    GICV2M_TYPER = 8,
    GICV2M_SETSPI_NS = 0x40,
    GIC_MAX_IRQS = GICV2M_FIRST_SPI + GICV2M_COUNT,
};

typedef struct GICBank {
    uint32_t enable, levels, pending;
    uint8_t priority[32];
} GICBank;

struct GICv2State {
    uint32_t dist_ctl, cpu_ctl, pmr, active;
    unsigned pending_irq;
    IRQState output;
    uint64_t frame;
    GICBank banks[GIC_MAX_IRQS / 32];
};

static unsigned bank_count(const GICv2State* s) {
    return s->frame ? ARRAY_SIZE(s->banks) : GICV2M_FIRST_SPI / 32;
}

static void gicv2_update_irq(GICv2State* s);

/* The UART, platform slots and PCI INTx lines are level sensitive.
 * SGIs and MSI doorbells are latched separately until acknowledged. */
static void gicv2_set_input(void* opaque, int irq, int level) {
    GICv2State* s = opaque;
    GICBank* bank = &s->banks[irq / 32];
    uint32_t mask = 1u << (irq % 32);
    uint32_t levels = level ? bank->levels | mask : bank->levels & ~mask;
    if (bank->levels != levels) {
        bank->levels = levels;
        gicv2_update_irq(s);
    }
}

IRQState gicv2_spi(GICv2State* s, unsigned irq) {
    assert(irq >= 32 && irq < GICV2M_FIRST_SPI);
    return (IRQState){.handler = gicv2_set_input, .opaque = s, .n = irq, .target = "gicv2.spi"};
}

static bool gicv2_accepts_irq(const GICv2State* s) {
    return (s->cpu_ctl & s->dist_ctl & 1) && s->active == GICV2_SPURIOUS_IRQ;
}

static unsigned gicv2_pending_irq(const GICv2State* s) {
    if (!gicv2_accepts_irq(s)) {
        return GICV2_SPURIOUS_IRQ;
    }
    /* A smaller priority value wins. Equal priorities keep the first
     * interrupt in ascending INTID order. */
    unsigned best = GICV2_SPURIOUS_IRQ, priority = s->pmr;
    for (unsigned i = 0; i < bank_count(s); i++) {
        const GICBank* bank = &s->banks[i];
        uint32_t pending = (bank->levels | bank->pending) & bank->enable;
        while (pending) {
            unsigned bit = __builtin_ctz(pending);
            if (bank->priority[bit] < priority) {
                priority = bank->priority[bit];
                best = 32 * i + bit;
            }
            pending &= pending - 1;
        }
    }
    return best;
}

static void gicv2_drive_irq(GICv2State* s, bool force) {
    bool was_pending = s->pending_irq != GICV2_SPURIOUS_IRQ;
    s->pending_irq = gicv2_pending_irq(s);
    bool pending = s->pending_irq != GICV2_SPURIOUS_IRQ;
    if (force || was_pending != pending) {
        qemu_set_irq(&s->output, pending);
    }
}

static void gicv2_update_irq(GICv2State* s) {
    gicv2_drive_irq(s, false);
}

IRQState gicv2_ppi(GICv2State* s, unsigned irq) {
    assert(irq >= 16 && irq < 32);
    return (IRQState){.handler = gicv2_set_input, .opaque = s, .n = irq, .target = "gicv2.ppi"};
}

static bool gicd_access_valid(uint64_t off, unsigned size, unsigned count) {
    return size == 4 || (off >= 0x400 && off + size <= 0x400 + count) ||
           (off >= 0x800 && off + size <= 0x800 + count && size <= 4);
}

static bool gicd_accepts(void* opaque, uint64_t off, unsigned size, bool write, uint64_t value) {
    return gicd_access_valid(off, size, GICV2M_FIRST_SPI);
}

static bool gicd_extended_accepts(void* opaque, uint64_t off, unsigned size,
                                  bool write, uint64_t value) {
    return gicd_access_valid(off, size, GIC_MAX_IRQS);
}

static IoResult gicd_read(void* opaque, uint64_t off, unsigned size, uint64_t* value) {
    GICv2State* s = opaque;
    unsigned n = bank_count(s);
    *value = 0;
    if (off >= 0x400 && off < 0x400 + 32 * n) {
        unsigned irq = off - 0x400;
        memcpy(value, &s->banks[irq / 32].priority[irq % 32], size);
    } else if (off >= 0x800 && off < 0x800 + 32 * n) {
        *value = UINT32_C(0x01010101) >> (32 - size * 8); /* CPU 0 */
    } else if (off == 0) {
        *value = s->dist_ctl;
    } else if (off == 4) {
        *value = n - 1;
    } else if (off == 0xfe8) {
        *value = 0x20; /* GICD_PIDR2.ArchRev */
    } else if (off >= 0x100 && off < 0x300 && (off & 0x7f) / 4 < n) {
        const GICBank* bank = &s->banks[(off & 0x7f) / 4];
        *value = off < 0x200 ? bank->enable : bank->levels | bank->pending;
    } else if (s->frame && off >= 0xc10 && off < 0xc20) {
        *value = 0xaaaaaaaa; /* GICD_ICFGR, MSI vectors are edge-triggered. */
    }
    return IO_OK;
}

static IoResult gicd_write(void* opaque, uint64_t off, uint64_t value, unsigned size) {
    GICv2State* s = opaque;
    unsigned n = bank_count(s);
    if (off >= 0x400 && off < 0x400 + 32 * n) {
        unsigned irq = off - 0x400;
        memcpy(&s->banks[irq / 32].priority[irq % 32], &value, size);
    } else if (off == 0) {
        s->dist_ctl = value;
    } else if (off >= 0x100 && off < 0x300 && (off & 0x7f) / 4 < n) {
        unsigned index = (off & 0x7f) / 4;
        GICBank* bank = &s->banks[index];
        switch (off & 0x380) {
        case 0x100:
            bank->enable |= value;
            break;
        case 0x180:
            bank->enable &= ~(uint32_t)value;
            if (!index) {
                bank->enable |= 0xffff; /* SGIs stay enabled. */
            }
            break;
        case 0x200:
        case 0x280:
            if (!index) {
                value &= 0xffff; /* SGIs */
            }
            if (off < 0x280) {
                bank->pending |= value;
            } else {
                bank->pending &= ~value;
            }
            break;
        }
    } else if (off == 0xf00 && ((value >> 24 & 3) == 2 || (value & 0x10000))) {
        s->banks[0].pending |= 1u << (value & 15); /* SGIR, CPU 0 */
    }
    gicv2_update_irq(s);
    return IO_OK;
}

static IoResult gicc_read(void* opaque, uint64_t off, unsigned size, uint64_t* value) {
    GICv2State* s = opaque;
    switch (off) {
    case 0:
        *value = s->cpu_ctl;
        break;
    case 4:
        *value = s->pmr;
        break;
    case 0x18:
        *value = s->pending_irq;
        break; /* HPPIR */
    case 0x0c:
        *value = s->pending_irq;
        if (s->pending_irq != GICV2_SPURIOUS_IRQ) {
            s->active = s->pending_irq;
            s->banks[s->active / 32].pending &= ~(1u << (s->active % 32));
            gicv2_update_irq(s);
        }
        break;
    case 0xfc:
        *value = 0x0202043b;
        break;
    default:
        *value = 0;
        break;
    }
    return IO_OK;
}

static IoResult gicc_write(void* opaque, uint64_t off, uint64_t value, unsigned size) {
    GICv2State* s = opaque;
    switch (off) {
    case 0:
        s->cpu_ctl = value;
        break;
    case 4:
        s->pmr = value & 255;
        break;
    case 0x10:
        if (s->active == (value & GICV2_SPURIOUS_IRQ)) {
            s->active = GICV2_SPURIOUS_IRQ;
        }
        break;
    }
    gicv2_update_irq(s);
    return IO_OK;
}

static int gicv2_checkpoint(void* opaque, FILE* stream, bool save);
static void gicv2_post_load(void* opaque);

static void gicv2_reset(void* opaque) {
    GICv2State* s = opaque;
    *s = (GICv2State){
        .output = s->output,
        .frame = s->frame,
        .banks[0].enable = 0xffff, /* SGIs are always enabled. */
        .active = GICV2_SPURIOUS_IRQ,
        .pending_irq = GICV2_SPURIOUS_IRQ,
    };
}

static const DeviceClass gicd_io_ops = {
    .fini = free,
    .checkpoint_policy = IO_CHECKPOINT_SAVED,
    .reset = gicv2_reset,
    .reset_exit = gicv2_post_load,
    .checkpoint_id = "gicv2",
    .checkpoint = gicv2_checkpoint,
    .post_load = gicv2_post_load,
};

static const MemoryRegionOps gicc_io_ops = {
    .read = gicc_read,
    .write = gicc_write,
    .widths = IO_WIDTH_4,
};

static int gicv2_checkpoint(void* opaque, FILE* stream, bool save) {
    GICv2State* s = opaque;
    /* Checkpointing excludes machines with PCI and their MSI frame. */
    CKPT_FIELD(s->dist_ctl);
    CKPT_FIELD(s->cpu_ctl);
    CKPT_FIELD(s->pmr);
    CKPT_FIELD(s->banks[0].enable);
    CKPT_FIELD(s->banks[1].enable);
    CKPT_FIELD(s->active);
    CKPT_FIELD(s->banks[0].pending);
    CKPT_FIELD(s->banks[1].pending);
    /* Preserve the sampled PPI levels just like wired SPIs. Timer outputs
     * are refreshed after GIC post_load and only drive INTIDs 27 and 30. */
    CKPT_FIELD(s->banks[0].levels);
    CKPT_FIELD(s->banks[1].levels);
    CKPT_BYTES(s->banks[0].priority);
    CKPT_BYTES(s->banks[1].priority);
    return 0;
}

static void gicv2_post_load(void* opaque) {
    /* Reset and restore invalidate the cached level on the CPU side. */
    gicv2_drive_irq(opaque, true);
}

static IoResult frame_read(void* opaque, uint64_t off, unsigned size, uint64_t* value) {
    *value = off == GICV2M_TYPER ? (GICV2M_FIRST_SPI << 16) | GICV2M_COUNT : 0;
    return IO_OK;
}

/* A PCI message write and a CPU write to SETSPI_NS have identical
 * semantics. A subsequent edge while active remains pending after EOI. */
static IoResult frame_write(void* opaque, uint64_t off, uint64_t value, unsigned size) {
    GICv2State* s = opaque;
    unsigned irq = value & 0x3ff;
    if (s->frame && off == GICV2M_SETSPI_NS && irq >= GICV2M_FIRST_SPI && irq < GIC_MAX_IRQS) {
        s->banks[irq / 32].pending |= 1u << (irq % 32);
        gicv2_update_irq(s);
    }
    return IO_OK;
}

void gicv2m_msi(void* opaque, uint64_t address, uint32_t data) {
    GICv2State* s = opaque;
    frame_write(s, address - s->frame, data, 4);
}

GICv2State* gicv2_init(IoBus* bus, IoResource dist, IoResource cpu,
                       IRQState output, const IoResource* frame) {
    static const MemoryRegionOps base = {
        .read = gicd_read,
        .write = gicd_write,
        .widths = IO_WIDTH_ALL,
        .accepts = gicd_accepts,
    };
    static const MemoryRegionOps extended = {
        .read = gicd_read,
        .write = gicd_write,
        .widths = IO_WIDTH_ALL,
        .accepts = gicd_extended_accepts,
    };
    static const DeviceClass msi = {
        .name = "gicv2m",
        .checkpoint_policy = IO_CHECKPOINT_BLOCKED,
        .access = {
            .read = frame_read,
            .write = frame_write,
            .widths = IO_WIDTH_2 | IO_WIDTH_4,
        },
    };
    GICv2State* s = calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    s->output = output;
    s->frame = frame ? frame->base : 0;
    const IoRegionConfig regions[] = {
        {.space = IO_MMIO, .resource = dist, .ops = frame ? &extended : &base, .primary = true},
        {.space = IO_MMIO, .resource = cpu, .ops = &gicc_io_ops},
    };
    IoBusMark mark = io_bus_mark(bus);
    if (!io_register_device_regions(bus, s, &gicd_io_ops, regions, ARRAY_SIZE(regions)) ||
        (frame && !io_register_device(bus, IO_MMIO, *frame, s, &msi))) {
        io_bus_rollback(bus, mark);
        return NULL;
    }
    return s;
}
