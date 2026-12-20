/* Single-hart RISC-V AIA incoming MSI controller. An external write
 * and a CPU store to SETEIPNUM use the same pending-bit operation. */
#include "qemu/osdep.h"
#include "exec/interp-runtime.h"
#include "hw/intc/riscv-imsic.h"

enum {
    SETEIPNUM_LE = 0,
    SETEIPNUM_BE = 4,
    WORDS = (RISCV_IMSIC_IDS + 1) / 64,
};

typedef struct InterruptFile {
    IRQState output;
    uint64_t base;
    bool delivery, asserted;
    uint32_t threshold;
    uint64_t pending[WORDS], enabled[WORDS];
} InterruptFile;

struct RiscvImsic {
    CPURISCVState* env;
    InterruptFile m, s;
};

/* Identity 0 is hardwired to zero. Lower identities have higher priority.
 * xTOPEI is independent of the delivery gate. */
static unsigned top_id(const InterruptFile* file) {
    for (unsigned i = 0; i < WORDS; i++) {
        uint64_t bits = file->pending[i] & file->enabled[i];
        if (bits) {
            unsigned id = i * 64 + __builtin_ctzll(bits);
            return !file->threshold || id < file->threshold ? id : 0;
        }
    }
    return 0;
}

static void update(InterruptFile* file) {
    bool level = file->delivery && top_id(file);
    if (level != file->asserted) {
        file->asserted = level;
        qemu_set_irq(&file->output, level);
    }
}

static int imsic_rmw(void* opaque, target_ulong reg, target_ulong* old,
                     target_ulong value, target_ulong mask) {
    InterruptFile* file = opaque;
    unsigned sel = AIA_IREG_ISEL(reg);
    uint64_t prev;

    if (AIA_IREG_VIRT(reg) || AIA_IREG_XLEN(reg) != 64) {
        return -EINVAL;
    }
    switch (sel) {
    case ISELECT_IMSIC_EIDELIVERY:
        prev = file->delivery;
        file->delivery = ((prev & ~mask) | (value & mask)) & 1;
        break;
    case ISELECT_IMSIC_EITHRESHOLD:
        prev = file->threshold;
        file->threshold = ((prev & ~mask) | (value & mask)) & IMSIC_TOPEI_IID_MASK;
        break;
    case ISELECT_IMSIC_TOPEI: {
        unsigned id = top_id(file);
        prev = (id << IMSIC_TOPEI_IID_SHIFT) | id;
        if (mask && id) {
            file->pending[id / 64] &= ~(UINT64_C(1) << (id % 64));
        }
        break;
    }
    case ISELECT_IMSIC_EIP0 ... ISELECT_IMSIC_EIP63:
    case ISELECT_IMSIC_EIE0 ... ISELECT_IMSIC_EIE63: {
        bool enable = sel >= ISELECT_IMSIC_EIE0;
        unsigned index = (sel - (enable ? ISELECT_IMSIC_EIE0 : ISELECT_IMSIC_EIP0)) / 2;
        if ((sel & 1) || index >= WORDS) {
            return -EINVAL;
        }
        uint64_t* word = enable ? &file->enabled[index] : &file->pending[index];
        if (!index) {
            mask &= ~UINT64_C(1);
        }
        prev = *word;
        *word = (prev & ~mask) | (value & mask);
        break;
    }
    default:
        return -EINVAL;
    }
    if (old) {
        *old = prev;
    }
    if (mask) {
        update(file);
    }
    return 0;
}

static void set_pending(InterruptFile* file, unsigned offset, uint32_t value) {
    if (offset == SETEIPNUM_BE) {
        value = __builtin_bswap32(value);
    } else if (offset != SETEIPNUM_LE) {
        return;
    }
    if (value && value <= RISCV_IMSIC_IDS) {
        file->pending[value / 64] |= UINT64_C(1) << (value % 64);
        update(file);
    }
}

void riscv_imsic_msi(void* opaque, uint64_t address, uint32_t data) {
    RiscvImsic* s = opaque;
    if (address - s->m.base < RISCV_IMSIC_SIZE) {
        set_pending(&s->m, address - s->m.base, data);
    } else if (address - s->s.base < RISCV_IMSIC_SIZE) {
        set_pending(&s->s, address - s->s.base, data);
    }
}

static IoResult mmio_read(void* opaque, uint64_t off, unsigned width, uint64_t* value) {
    *value = 0;
    return IO_OK;
}

static IoResult m_write(void* opaque, uint64_t off, uint64_t value, unsigned width) {
    RiscvImsic* s = opaque;
    set_pending(&s->m, off, value);
    return IO_OK;
}

static IoResult s_write(void* opaque, uint64_t off, uint64_t value, unsigned width) {
    RiscvImsic* s = opaque;
    set_pending(&s->s, off, value);
    return IO_OK;
}

static void reset_file(InterruptFile* file) {
    *file = (InterruptFile){.base = file->base, .output = file->output};
    qemu_irq_lower(&file->output);
}

static void reset(void* opaque) {
    RiscvImsic* s = opaque;
    reset_file(&s->m);
    reset_file(&s->s);
}

static void destroy(void* opaque) {
    RiscvImsic* s = opaque;
    if (s->env) {
        riscv_cpu_set_aia_ireg_rmw_fn(s->env, PRV_M, NULL, NULL);
        riscv_cpu_set_aia_ireg_rmw_fn(s->env, PRV_S, NULL, NULL);
    }
    free(s);
}

RiscvImsic* riscv_imsic_init(MachineState* machine, IoResource m, IoResource s) {
    static const DeviceClass ops = {
        .name = "imsic",
        .reset = reset,
        .fini = destroy,
        .checkpoint_policy = IO_CHECKPOINT_BLOCKED,
    };
    static const MemoryRegionOps machine_ops = {
        .read = mmio_read,
        .write = m_write,
        .widths = IO_WIDTH_4,
    };
    static const MemoryRegionOps supervisor_ops = {
        .read = mmio_read,
        .write = s_write,
        .widths = IO_WIDTH_4,
    };
    const IoRegionConfig regions[] = {
        {.space = IO_MMIO, .resource = m, .ops = &machine_ops, .primary = true},
        {.space = IO_MMIO, .resource = s, .ops = &supervisor_ops},
    };

    RiscvImsic* imsic = calloc(1, sizeof(*imsic));
    if (!imsic || !io_register_device_regions(&machine->io, imsic, &ops, regions,
                                              ARRAY_SIZE(regions))) {
        return NULL;
    }
    imsic->env = cpu_env(machine->cpu);
    IRQState input = {.handler = riscv_cpu_set_irq, .opaque = machine->cpu, .target = "cpu.irq"};
    input.n = IRQ_M_EXT;
    imsic->m.output = machine_connect_irq(machine, "imsic.m", input);
    imsic->m.base = m.base;
    input.n = IRQ_S_EXT;
    imsic->s.output = machine_connect_irq(machine, "imsic.s", input);
    imsic->s.base = s.base;
    riscv_cpu_set_aia_ireg_rmw_fn(imsic->env, PRV_M, imsic_rmw, &imsic->m);
    riscv_cpu_set_aia_ireg_rmw_fn(imsic->env, PRV_S, imsic_rmw, &imsic->s);
    return imsic;
}
