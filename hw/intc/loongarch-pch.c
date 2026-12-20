/* Single-core LoongArch external interrupt routing. The 7A-style PIC
 * converts wired inputs to vectors, while PCI MSI writes inject vectors
 * directly. Both paths feed the same IOCSR-controlled EIOINTC. */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "hw/intc/loongarch-pch.h"

enum {
    PIC_ID = 0,
    PIC_MASK = 0x20,
    PIC_HTMSI_EN = 0x40,
    PIC_EDGE = 0x60,
    PIC_CLEAR = 0x80,
    PIC_ROUTE = 0x100,
    PIC_VECTOR = 0x200,
    PIC_REQUEST = 0x380,
    PIC_STATUS = 0x3a0,
    PIC_POLARITY = 0x3e0,
    IOCSR_MISC = 0x420,
    EIO_BASE = 0x1400,
    EIO_NODEMAP = 0x14a0,
    EIO_IPMAP = 0x14c0,
    EIO_ENABLE = 0x1600,
    EIO_BOUNCE = 0x1680,
    EIO_ISR = 0x1700,
    EIO_COREISR = 0x1800,
    EIO_COREMAP = 0x1c00,
};
#define EIO_ENABLED (UINT64_C(1) << 48)

typedef struct PchPic {
    uint64_t mask, htmsi, edge, polarity, levels, latched, forwarded;
    uint8_t route[LA_PIC_LINES], vector[LA_PIC_LINES];
} PchPic;

typedef struct ExtIOI {
    uint64_t misc;
    uint64_t pending[LA_EIO_VECTORS / 64];
    uint64_t enable[LA_EIO_VECTORS / 64];
    uint64_t node[LA_EIO_VECTORS / 64], bounce[LA_EIO_VECTORS / 64];
    uint8_t ipmap[LA_EIO_VECTORS / 32], coremap[LA_EIO_VECTORS];
    unsigned active;
} ExtIOI;

struct LoongArchPCH {
    PchPic pic;
    ExtIOI eio;
    IRQState output[8];
};

/* Only enabled inputs routed to node 0 core 0 are visible in COREISR. */
static uint64_t core_pending(const ExtIOI* e, unsigned index) {
    uint64_t pending = e->pending[index] & e->enable[index];
    for (uint64_t bits = pending; bits; bits &= bits - 1) {
        unsigned bit = ctz64(bits);
        if (!(e->coremap[64 * index + bit] & 1)) {
            pending &= ~(UINT64_C(1) << bit);
        }
    }
    return pending;
}

static void eio_update(LoongArchPCH* s) {
    ExtIOI* e = &s->eio;
    unsigned active = 0;
    if (e->misc & EIO_ENABLED) {
        for (unsigned i = 0; i < ARRAY_SIZE(e->pending); i++) {
            uint64_t bits = core_pending(e, i);
            if ((uint32_t)bits) {
                active |= e->ipmap[2 * i];
            }
            if (bits >> 32) {
                active |= e->ipmap[2 * i + 1];
            }
        }
    }
    unsigned changed = active ^ e->active;
    e->active = active;
    while (changed) {
        unsigned pin = ctz32(changed);
        qemu_set_irq(&s->output[pin], (active >> pin) & 1);
        changed &= changed - 1;
    }
}

static uint64_t pic_request(const PchPic* pic) {
    return (pic->levels & ~pic->edge) | (pic->latched & pic->edge);
}

static void pic_update(LoongArchPCH* s) {
    PchPic* pic = &s->pic;
    uint64_t requests = pic_request(pic) & pic->htmsi & ~pic->mask;
    uint64_t vectors = 0;
    while (requests) {
        unsigned pin = ctz64(requests);
        if ((pic->route[pin] & 1) && pic->vector[pin] < LA_PIC_LINES) {
            vectors |= UINT64_C(1) << pic->vector[pin];
        }
        requests &= requests - 1;
    }
    /* COREISR is W1C. Trigger once per rising edge at the PIC output,
     * including when Linux unmasks a still-asserted level interrupt. */
    s->eio.pending[0] &= vectors;
    s->eio.pending[0] |= vectors & ~pic->forwarded;
    pic->forwarded = vectors;
    eio_update(s);
}

static void pic_input(void* opaque, int pin, int level) {
    LoongArchPCH* s = opaque;
    PchPic* pic = &s->pic;
    uint64_t bit = UINT64_C(1) << pin;
    if (level) {
        pic->latched |= pic->edge & ~pic->levels & bit;
        pic->levels |= bit;
    } else {
        pic->levels &= ~bit;
    }
    pic_update(s);
}

IRQState loongarch_pch_input(LoongArchPCH* s, unsigned pin) {
    assert(pin < LA_PIC_LINES);
    return (IRQState){.handler = pic_input, .opaque = s, .n = pin, .target = "pch-pic"};
}

void loongarch_pch_msi(void* opaque, uint64_t address, uint32_t value) {
    LoongArchPCH* s = opaque;
    if (address == LA_MSI_BASE && value >= LA_PIC_LINES && value < LA_EIO_VECTORS) {
        s->eio.pending[value / 64] |= UINT64_C(1) << (value % 64);
        eio_update(s);
    }
}

static IoResult msi_read(void* opaque, uint64_t off, unsigned size, uint64_t* value) {
    *value = 0;
    return IO_OK;
}

static IoResult msi_write(void* opaque, uint64_t off, uint64_t val, unsigned size) {
    loongarch_pch_msi(opaque, LA_MSI_BASE + off, val);
    return IO_OK;
}

static uint64_t* pic_reg(PchPic* pic, uint64_t reg) {
    switch (reg) {
    case PIC_MASK:
        return &pic->mask;
    case PIC_HTMSI_EN:
        return &pic->htmsi;
    case PIC_EDGE:
        return &pic->edge;
    case PIC_POLARITY:
        return &pic->polarity;
    default:
        return NULL;
    }
}

static uint8_t* pic_mapping(PchPic* pic, uint64_t off) {
    if (off - PIC_VECTOR < LA_PIC_LINES) {
        return pic->vector + (off - PIC_VECTOR);
    }
    if (off - PIC_ROUTE < LA_PIC_LINES) {
        return pic->route + (off - PIC_ROUTE);
    }
    return NULL;
}

static IoResult pic_read(void* opaque, uint64_t off, unsigned size, uint64_t* value) {
    LoongArchPCH* s = opaque;
    PchPic* pic = &s->pic;
    uint8_t* map = pic_mapping(pic, off);
    if (map) {
        *value = ldn_le_p(map, size);
    } else {
        uint64_t reg = off & ~UINT64_C(7);
        uint64_t* p = pic_reg(pic, reg);
        uint64_t result = p ? *p : 0;
        switch (reg) {
        case PIC_ID:
            result = ((uint64_t)(LA_PIC_LINES - 1) << 48) | (UINT64_C(1) << 32) | (7u << 24);
            break;
        case PIC_REQUEST:
            result = pic_request(pic);
            break;
        case PIC_STATUS:
            result = pic_request(pic) & ~pic->mask;
            break;
        }
        *value = extract64(result, (off & 7) * 8, size * 8);
    }
    return IO_OK;
}

static IoResult pic_write(void* opaque, uint64_t off, uint64_t value, unsigned size) {
    LoongArchPCH* s = opaque;
    PchPic* pic = &s->pic;
    uint8_t* map = pic_mapping(pic, off);
    unsigned shift = (off & 7) * 8;
    if (map) {
        stn_le_p(map, size, value);
    } else if ((off & ~UINT64_C(7)) == PIC_CLEAR) {
        pic->latched &= ~deposit64(0, shift, size * 8, value);
    } else {
        uint64_t* reg = pic_reg(pic, off & ~UINT64_C(7));
        if (!reg) {
            return IO_OK;
        }
        *reg = deposit64(*reg, shift, size * 8, value);
    }
    pic_update(s);
    return IO_OK;
}

static uint64_t* eio_reg(ExtIOI* e, uint64_t reg) {
    unsigned word = (reg >> 3) & 3;
    switch (reg) {
    case IOCSR_MISC:
        return &e->misc;
    case EIO_NODEMAP ... EIO_NODEMAP + 31:
        return &e->node[word];
    case EIO_ENABLE ... EIO_ENABLE + 31:
        return &e->enable[word];
    case EIO_BOUNCE ... EIO_BOUNCE + 31:
        return &e->bounce[word];
    case EIO_ISR ... EIO_ISR + 31:
    case EIO_COREISR ... EIO_COREISR + 31:
        return &e->pending[word];
    default:
        return NULL;
    }
}

static uint8_t* eio_map(ExtIOI* e, uint64_t addr) {
    if (addr - EIO_COREMAP < sizeof(e->coremap)) {
        return e->coremap + (addr - EIO_COREMAP);
    }
    if (addr - EIO_IPMAP < sizeof(e->ipmap)) {
        return e->ipmap + (addr - EIO_IPMAP);
    }
    return NULL;
}

uint64_t loongarch_pch_iocsr_read(LoongArchPCH* s, uint64_t addr, unsigned size) {
    if (!s || (addr & (size - 1))) {
        return 0;
    }
    ExtIOI* e = &s->eio;
    uint8_t* map = eio_map(e, addr);
    if (map) {
        return ldn_le_p(map, size);
    }
    if (addr - EIO_COREISR < 32) {
        return extract64(core_pending(e, (addr - EIO_COREISR) / 8), (addr & 7) * 8, size * 8);
    }
    uint64_t* reg = eio_reg(e, addr & ~UINT64_C(7));
    return reg ? extract64(*reg, (addr & 7) * 8, size * 8) : 0;
}

void loongarch_pch_iocsr_write(LoongArchPCH* s, uint64_t addr, uint64_t val, unsigned size) {
    if (!s || (addr & (size - 1))) {
        return;
    }
    ExtIOI* e = &s->eio;
    uint8_t* map = eio_map(e, addr);
    if (map) {
        stn_le_p(map, size, val);
    } else {
        uint64_t* reg = eio_reg(e, addr & ~UINT64_C(7));
        if (!reg) {
            return;
        }
        unsigned shift = (addr & 7) * 8;
        if (addr - EIO_COREISR < 32 || addr - EIO_ISR < 32) {
            *reg &= ~deposit64(0, shift, size * 8, val);
        } else {
            *reg = deposit64(*reg, shift, size * 8, val);
            if (reg == &e->misc) {
                e->misc &= EIO_ENABLED;
            }
        }
    }
    eio_update(s);
}

/* The MMIO alias and IOCSR accesses address the same EIOINTC state. */
static IoResult eio_read(void* opaque, uint64_t off, unsigned size, uint64_t* value) {
    *value = loongarch_pch_iocsr_read(opaque, EIO_BASE + off, size);
    return IO_OK;
}

static IoResult eio_write(void* opaque, uint64_t off, uint64_t value, unsigned size) {
    loongarch_pch_iocsr_write(opaque, EIO_BASE + off, value, size);
    return IO_OK;
}

static void reset(void* opaque) {
    LoongArchPCH* s = opaque;
    s->pic = (PchPic){.mask = UINT64_MAX};
    memset(s->pic.route, 1, sizeof(s->pic.route));
    s->eio = (ExtIOI){.misc = EIO_ENABLED};
    for (unsigned i = 0; i < ARRAY_SIZE(s->output); i++) {
        qemu_irq_lower(&s->output[i]);
    }
}

LoongArchPCH* loongarch_pch_init(MachineState* machine, IRQState cpu_irq) {
    static const DeviceClass ops = {
        .name = "loongarch-pch",
        .access = {.read = pic_read, .write = pic_write, .widths = IO_WIDTH_ALL},
        .reset = reset,
        .fini = free,
        .checkpoint_policy = IO_CHECKPOINT_BLOCKED,
    };
    static const MemoryRegionOps msi_ops = {.read = msi_read, .write = msi_write, .widths = IO_WIDTH_4};
    static const MemoryRegionOps eio_ops = {.read = eio_read, .write = eio_write, .widths = IO_WIDTH_ALL};
    const IoRegionConfig regions[] = {
        {IO_MMIO, {LA_PIC_BASE, LA_PIC_SIZE}, &ops.access, .primary = true},
        {IO_MMIO, {LA_MSI_BASE, LA_MSI_SIZE}, &msi_ops},
        {IO_MMIO, {LA_EIO_BASE, LA_EIO_SIZE}, &eio_ops},
    };
    LoongArchPCH* s = calloc(1, sizeof(*s));
    if (!s || !io_register_device_regions(&machine->io, s, &ops, regions, ARRAY_SIZE(regions))) {
        return NULL;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(s->output); i++) {
        cpu_irq.n = LA_HWI0 + i;
        s->output[i] = machine_connect_irq(machine, "eiointc", cpu_irq);
    }
    return s;
}
