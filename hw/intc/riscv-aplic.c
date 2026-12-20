/* RISC-V AIA chapter 4. One hart with machine and supervisor domains,
 * each forwarding wired interrupts by MSI to its own interrupt file. */
#include "hw/intc/riscv-aplic.h"

#include <errno.h>
#include <stdlib.h>

enum {
    DOMAINCFG = 0x0000,
    SOURCECFG = 0x0004,
    MMSIADDRCFG = 0x1bc0,
    MMSIADDRCFGH = 0x1bc4,
    SMSIADDRCFG = 0x1bc8,
    SMSIADDRCFGH = 0x1bcc,
    SETIP = 0x1c00,
    SETIPNUM = 0x1cdc,
    IN_CLRIP = 0x1d00,
    CLRIPNUM = 0x1ddc,
    SETIE = 0x1e00,
    SETIENUM = 0x1edc,
    CLRIE = 0x1f00,
    CLRIENUM = 0x1fdc,
    SETIPNUM_LE = 0x2000,
    SETIPNUM_BE = 0x2004,
    GENMSI = 0x3000,
    TARGET = 0x3004,
    DOMAINCFG_MSI = 0x80000004,
    DOMAINCFG_IE = 1 << 8,
    DELEGATE = 1 << 10,
    INACTIVE = 0,
    DETACHED = 1,
    EDGE_RISE = 4,
    LEVEL_HIGH = 6,
    MSI_LOCK = 1u << 31,
};

typedef struct AplicDomain {
    uint16_t source[RISCV_APLIC_SOURCES + 1];
    uint8_t target[RISCV_APLIC_SOURCES + 1];
    uint8_t genmsi;
    uint32_t active, pending, enable;
    bool ie;
    uint64_t msi_page;
} AplicDomain;

typedef struct Aplic {
    AplicDomain m, s;
    uint32_t wires;
    bool locked;
    uint64_t reset_m, reset_s;
    void (*send)(void*, uint64_t, uint32_t);
    void* opaque;
} Aplic;

static void forward(Aplic* a, AplicDomain* d) {
    if (d->ie) {
        uint32_t ready = d->pending & d->enable;
        while (ready) {
            unsigned irq = __builtin_ctz(ready);
            d->pending &= ~(1u << irq);
            a->send(a->opaque, d->msi_page << 12, d->target[irq]);
            ready &= ready - 1;
        }
    }
}

/* The low mode bit selects falling edge or active low. */
static bool asserted(const Aplic* a, const AplicDomain* d, unsigned irq) {
    unsigned mode = d->source[irq];
    return mode >= EDGE_RISE && mode < DELEGATE && (((a->wires >> irq) ^ mode) & 1);
}

static void set_wire(void* opaque, int irq, int level) {
    Aplic* a = opaque;
    if (irq <= 0 || irq > RISCV_APLIC_SOURCES || ((a->wires >> irq) & 1) == !!level) {
        return;
    }
    uint32_t bit = 1u << irq;
    a->wires ^= bit;
    AplicDomain* d = a->m.source[irq] == DELEGATE ? &a->s : &a->m;
    if (asserted(a, d, irq)) {
        d->pending |= bit;
        forward(a, d);
    } else if (d->source[irq] >= LEVEL_HIGH) {
        d->pending &= ~bit;
    }
}

static void deactivate(AplicDomain* d, unsigned irq, unsigned mode) {
    uint32_t keep = ~(1u << irq);
    d->source[irq] = mode;
    d->target[irq] = 0;
    d->active &= keep;
    d->pending &= keep;
    d->enable &= keep;
}

static void configure(Aplic* a, AplicDomain* d, unsigned irq, uint32_t value) {
    if (d == &a->s && a->m.source[irq] != DELEGATE) {
        return;
    }
    if (value & DELEGATE) {
        /* Only child zero exists. The supervisor domain is a leaf. */
        deactivate(d, irq, d == &a->m ? DELEGATE : INACTIVE);
        return;
    }
    if (d == &a->m && d->source[irq] == DELEGATE) {
        deactivate(&a->s, irq, INACTIVE);
    }
    unsigned mode = value & 7;
    if (mode != DETACHED && mode < EDGE_RISE) {
        deactivate(d, irq, INACTIVE);
        return;
    }
    uint32_t bit = 1u << irq;
    d->source[irq] = mode;
    d->active |= bit;
    if (mode >= LEVEL_HIGH) {
        if (asserted(a, d, irq)) {
            d->pending |= bit;
        } else {
            d->pending &= ~bit;
        }
    }
}

/* MSI-mode level interrupts latch on assertion. Linux writes SETIPNUM_LE
 * on EOI to retrigger only if the device is still asserting the line. */
static void set_pending(Aplic* a, AplicDomain* d, uint32_t bits) {
    for (bits &= d->active; bits; bits &= bits - 1) {
        unsigned irq = __builtin_ctz(bits);
        if (d->source[irq] < LEVEL_HIGH || asserted(a, d, irq)) {
            d->pending |= 1u << irq;
        }
    }
}

static uint32_t source_bit(uint32_t n) {
    return n && n <= RISCV_APLIC_SOURCES ? 1u << n : 0;
}

static uint32_t read_reg(Aplic* a, AplicDomain* d, unsigned reg) {
    switch (reg) {
    case DOMAINCFG:
        return DOMAINCFG_MSI | (d->ie ? DOMAINCFG_IE : 0);
    case SOURCECFG ... RISCV_APLIC_SOURCES * 4:
        return d->source[reg / 4];
    case MMSIADDRCFG:
        return d == &a->m ? a->m.msi_page : 0;
    case MMSIADDRCFGH:
        return d == &a->m ? (a->m.msi_page >> 32) | (a->locked ? MSI_LOCK : 0) : 0;
    case SMSIADDRCFG:
        return d == &a->m ? a->s.msi_page : 0;
    case SMSIADDRCFGH:
        return d == &a->m ? a->s.msi_page >> 32 : 0;
    case SETIP:
        return d->pending;
    case IN_CLRIP: {
        uint32_t bits = 0;
        for (uint32_t active = d->active; active; active &= active - 1) {
            unsigned irq = __builtin_ctz(active);
            if (asserted(a, d, irq)) {
                bits |= 1u << irq;
            }
        }
        return bits;
    }
    case SETIE:
        return d->enable;
    case GENMSI:
        return d->genmsi;
    case TARGET ... TARGET + 4 * (RISCV_APLIC_SOURCES - 1):
        return d->target[1 + (reg - TARGET) / 4];
    default:
        return 0;
    }
}

static void write_reg(Aplic* a, AplicDomain* d, unsigned reg, uint32_t value) {
    switch (reg) {
    case DOMAINCFG:
        d->ie = value & DOMAINCFG_IE;
        break;
    case SOURCECFG ... RISCV_APLIC_SOURCES * 4:
        configure(a, d, reg / 4, value);
        break;
    case MMSIADDRCFG:
    case MMSIADDRCFGH:
    case SMSIADDRCFG:
    case SMSIADDRCFGH: {
        /* All hart, group and guest index widths are fixed to zero. */
        if (d != &a->m || a->locked) {
            return;
        }
        uint64_t* page = reg < SMSIADDRCFG ? &a->m.msi_page : &a->s.msi_page;
        if (reg & 4) {
            *page = ((uint64_t)(value & 0xfff) << 32) | (uint32_t)*page;
            a->locked = reg == MMSIADDRCFGH && (value & MSI_LOCK);
        } else {
            *page = (*page & ~UINT64_C(0xffffffff)) | value;
        }
        return;
    }
    case SETIP:
        set_pending(a, d, value);
        break;
    case SETIPNUM:
    case SETIPNUM_LE:
        set_pending(a, d, source_bit(value));
        break;
    case SETIPNUM_BE:
        set_pending(a, d, source_bit(__builtin_bswap32(value)));
        break;
    case IN_CLRIP:
        d->pending &= ~value;
        break;
    case CLRIPNUM:
        d->pending &= ~source_bit(value);
        break;
    case SETIE:
        d->enable |= value & d->active;
        break;
    case SETIENUM:
        d->enable |= source_bit(value) & d->active;
        break;
    case CLRIE:
        d->enable &= ~value;
        break;
    case CLRIENUM:
        d->enable &= ~source_bit(value);
        break;
    case GENMSI:
        /* Synchronous delivery, independent of domaincfg.IE. */
        d->genmsi = value;
        a->send(a->opaque, d->msi_page << 12, d->genmsi);
        return;
    case TARGET ... TARGET + 4 * (RISCV_APLIC_SOURCES - 1): {
        unsigned irq = 1 + (reg - TARGET) / 4;
        if (d->active & (1u << irq)) {
            d->target[irq] = value;
        }
        break;
    }
    default:
        return;
    }
    forward(a, d);
}

static IoResult m_read(void* opaque, uint64_t offset, unsigned size, uint64_t* value) {
    Aplic* a = opaque;
    *value = read_reg(a, &a->m, offset);
    return IO_OK;
}

static IoResult m_write(void* opaque, uint64_t offset, uint64_t value, unsigned size) {
    Aplic* a = opaque;
    write_reg(a, &a->m, offset, value);
    return IO_OK;
}

static IoResult s_read(void* opaque, uint64_t offset, unsigned size, uint64_t* value) {
    Aplic* a = opaque;
    *value = read_reg(a, &a->s, offset);
    return IO_OK;
}

static IoResult s_write(void* opaque, uint64_t offset, uint64_t value, unsigned size) {
    Aplic* a = opaque;
    write_reg(a, &a->s, offset, value);
    return IO_OK;
}

static void reset(void* opaque) {
    Aplic* a = opaque;
    a->locked = false;
    a->wires = 0;
    a->m = (AplicDomain){.msi_page = a->reset_m};
    a->s = (AplicDomain){.msi_page = a->reset_s};
    for (unsigned i = 1; i <= RISCV_APLIC_SOURCES; i++) {
        a->m.source[i] = DELEGATE;
    }
}

bool riscv_aplic_init(MachineState* machine, IoResource m, IoResource s,
                      IoResource m_imsic, IoResource s_imsic,
                      void (*send_msi)(void* opaque, uint64_t address, uint32_t data),
                      void* opaque, IRQState* input) {
    static const DeviceClass ops = {
        .name = "riscv-aplic",
        .reset = reset,
        .fini = free,
        .checkpoint_policy = IO_CHECKPOINT_BLOCKED,
    };
    static const MemoryRegionOps machine_ops = {
        .read = m_read,
        .write = m_write,
        .widths = IO_WIDTH_4,
    };
    static const MemoryRegionOps supervisor_ops = {
        .read = s_read,
        .write = s_write,
        .widths = IO_WIDTH_4,
    };
    const IoRegionConfig regions[] = {
        {IO_MMIO, m, &machine_ops, .primary = true},
        {IO_MMIO, s, &supervisor_ops},
    };
    if (!send_msi || !input || m.size != RISCV_APLIC_SIZE || s.size != RISCV_APLIC_SIZE ||
        ((m_imsic.base | s_imsic.base) & 0xfff)) {
        errno = EINVAL;
        return false;
    }
    Aplic* a = calloc(1, sizeof(*a));
    if (!a) {
        return false;
    }
    a->send = send_msi;
    a->opaque = opaque;
    a->reset_m = m_imsic.base >> 12;
    a->reset_s = s_imsic.base >> 12;
    if (!io_register_device_regions(&machine->io, a, &ops, regions, 2)) {
        return false;
    }
    *input = (IRQState){.handler = set_wire, .opaque = a, .target = "aplic"};
    return true;
}
