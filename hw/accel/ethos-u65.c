/* Arm Ethos-U65-256. Register layout and command encoding follow the
 * Ethos-U65 TRM 102023_0000_06. Kernels and transfers execute in issue
 * order, so DMA_WAIT and KERNEL_WAIT always find their condition met. */
#include "qemu/osdep.h"
#include "hw/core/ioport.h"
#include "qemu/bswap.h"
#include "ethos-u65/u65.h"

enum {
    ID = 0,
    STATUS = 4,
    CMD = 8,
    RESET = 12,
    QBASE = 0x10,
    QBASE_HI = 0x14,
    QREAD = 0x18,
    QCONFIG = 0x1c,
    QSIZE = 0x20,
    PROT = 0x24,
    CONFIG = 0x28,
    LOCK = 0x2c,
    REGIONCFG = 0x3c,
    AXILIMIT = 0x40,
    BASEP = 0x80,
    PMCR = 0x180,
    PMCNTENSET = 0x184,
    PMCNTENCLR = 0x188,
    PMOVSSET = 0x18c,
    PMOVSCLR = 0x190,
    PMINTSET = 0x194,
    PMINTCLR = 0x198,
    PMCCNTR_LO = 0x1a0,
    PMCCNTR_HI = 0x1a4,
    PMCAXI_CHAN = 0x1ac,
    PMEVCNTR = 0x300,
    PMEVTYPER = 0x380,
    PID4 = 0xfd0,
};

enum { PMU_MASK = 0x8000000fu,
       MAX_QUEUE = 16 << 20 };
#define AXI_MAX ((UINT64_C(1) << 40) - 1)

static void update_irq(EthosU65* s) {
    qemu_set_irq(&s->parent.irq, !!(s->status & (ST_IRQ | ST_PMU_IRQ)));
}

static void pmu_overflow(EthosU65* s, uint32_t flags) {
    s->pmu.overflow |= flags;
    if (s->pmu.overflow & s->pmu.enable) {
        s->status |= ST_PMU_IRQ;
        update_irq(s);
    }
}

/* Functional counters count command/engine ticks, not physical cycles. */
static void pmu_tick(EthosU65* s) {
    Pmu* p = &s->pmu;
    if (!(p->control & 1) || ((p->control & 8) && p->masked)) {
        return;
    }
    if ((p->count >> 31) && ++p->cycles == (UINT64_C(1) << 48)) {
        p->cycles = 0;
        pmu_overflow(s, 1u << 31);
    }
    for (unsigned i = 0; i < 4; i++) {
        bool active;
        switch (p->events[i]) {
        case 0x11: /* CYCLE */
        case 0x23: /* NPU_ACTIVE */
            active = true;
            break;
        case 0x30: /* MAC_ACTIVE */
            active = s->operation == OP_CONV || s->operation == OP_DEPTHWISE;
            break;
        case 0x40: /* AO_ACTIVE */
            active = s->operation && s->operation != OP_DMA;
            break;
        case 0x50: /* WD_ACTIVE */
            active = s->kernel.decoder != NULL;
            break;
        default:
            active = false;
        }
        if (active && (p->count & (1u << i)) && !++p->counters[i]) {
            pmu_overflow(s, 1u << i);
        }
    }
}

static uint32_t read_reg(AccelDevice* dev, unsigned reg) {
    static const uint8_t id[] = {4, 0, 0, 0, 0x80, 0xb5, 0x0b, 0, 0x0d, 0xf0, 5, 0xb1};
    EthosU65* s = (EthosU65*)dev;
    Pmu* p = &s->pmu;

    switch (reg) {
    case ID:
        return 0x10066001;
    case STATUS:
        return s->status;
    case CMD:
        return s->cmd;
    case RESET:
        return s->reset;
    case QBASE:
        return s->qbase;
    case QBASE_HI:
        return s->qbase >> 32;
    case QREAD:
        return s->qread;
    case QCONFIG:
        return s->qconfig;
    case QSIZE:
        return s->qsize;
    case PROT:
        return s->reset;
    case CONFIG:
        return 0x10003008;
    case LOCK:
        return s->lock;
    case REGIONCFG:
        return s->regioncfg;
    case AXILIMIT ... AXILIMIT + 15:
        return s->axi[(reg - AXILIMIT) / 4];
    case BASEP ... BASEP + 63:
        return s->base[(reg - BASEP) / 8] >> ((reg & 4) * 8);
    case PMCR:
        return 0x2000 | p->control;
    case PMCNTENSET:
    case PMCNTENCLR:
        return p->count;
    case PMOVSSET:
    case PMOVSCLR:
        return p->overflow;
    case PMINTSET:
    case PMINTCLR:
        return p->enable;
    case PMCCNTR_LO:
        return p->cycles;
    case PMCCNTR_HI:
        return p->cycles >> 32;
    case PMCAXI_CHAN:
        return p->axi;
    case PMEVCNTR ... PMEVCNTR + 15:
        return p->counters[(reg - PMEVCNTR) / 4];
    case PMEVTYPER ... PMEVTYPER + 15:
        return p->events[(reg - PMEVTYPER) / 4];
    case PID4 ... 0xfff:
        return id[(reg - PID4) / 4];
    default:
        return 0;
    }
}

static void release_kernel(AccelDevice* dev) {
    EthosU65* s = (EthosU65*)dev;
    free(s->kernel.decoder);
    free(s->kernel.weights);
    s->kernel = (Kernel){0};
}

static void reset(AccelDevice* dev) {
    EthosU65* s = (EthosU65*)dev;
    release_kernel(dev);
    memset(&s->status, 0, sizeof(*s) - offsetof(EthosU65, status));
    s->cmd = 12;
    s->config.a_scale = s->config.b_scale = s->config.ofm_scale = 1;
}

static void command(EthosU65* s, uint32_t val) {
    s->cmd = val & 0xffff000f;
    s->status &= ~(val & 0xffff0000);
    if (val & 2) {
        s->status &= ~(ST_IRQ | ST_PMU_IRQ);
    }
    if ((val & 1) && !(s->status & (ST_RUNNING | ST_BUS_ERROR | ST_PARSE_ERROR | ST_END))) {
        s->status |= ST_RUNNING;
        accel_schedule(&s->parent, 1);
    }
    update_irq(s);
}

static void write_reg(AccelDevice* dev, unsigned reg, uint32_t val) {
    EthosU65* s = (EthosU65*)dev;
    Pmu* p = &s->pmu;

    switch (reg) {
    case CMD:
        command(s, val);
        return;
    case RESET:
        accel_reset(dev);
        s->reset = val & 3;
        return;
    case LOCK:
        if (!s->lock || !val) {
            s->lock = val;
        }
        return;
    case PMCR:
        p->control = val & 9;
        if (val & 2) {
            memset(p->counters, 0, sizeof(p->counters));
        }
        if (val & 4) {
            p->cycles = 0;
        }
        return;
    case PMCNTENSET:
        p->count |= val & PMU_MASK;
        return;
    case PMCNTENCLR:
        p->count &= ~val;
        return;
    case PMOVSSET:
        pmu_overflow(s, val & PMU_MASK);
        return;
    case PMOVSCLR:
        p->overflow &= ~val;
        return;
    case PMINTSET:
        p->enable |= val & PMU_MASK;
        pmu_overflow(s, 0);
        return;
    case PMINTCLR:
        p->enable &= ~val;
        return;
    case PMCCNTR_LO:
    case PMCCNTR_HI:
        io_write_half(&p->cycles, reg == PMCCNTR_HI, reg == PMCCNTR_HI ? val & 0xffff : val);
        return;
    case PMCAXI_CHAN:
        p->axi = val;
        return;
    case PMEVCNTR ... PMEVCNTR + 15:
        p->counters[(reg - PMEVCNTR) / 4] = val;
        return;
    case PMEVTYPER ... PMEVTYPER + 15:
        p->events[(reg - PMEVTYPER) / 4] = val & 0x3ff;
        return;
    }
    if (s->status & ST_RUNNING) {
        return;
    }
    switch (reg) {
    case QBASE:
    case QBASE_HI:
    case QSIZE:
        if (reg == QSIZE) {
            s->qsize = val;
        } else {
            io_write_half(&s->qbase, reg == QBASE_HI, reg == QBASE_HI ? val & 255 : val);
        }
        s->qread = 0;
        s->status &= ~ST_END;
        break;
    case QCONFIG:
        s->qconfig = val & 3;
        break;
    case REGIONCFG:
        s->regioncfg = val & 0xffff;
        break;
    case AXILIMIT ... AXILIMIT + 15:
        s->axi[(reg - AXILIMIT) / 4] = val;
        break;
    case BASEP ... BASEP + 63:
        io_write_half(&s->base[(reg - BASEP) / 8], reg & 4, reg & 4 ? val & 255 : val);
        break;
    }
}

uint8_t* u65_access(EthosU65* s, unsigned channel, unsigned region,
                    uint64_t offset, uint64_t size) {
    uint64_t base = channel == READ_CMD ? s->qbase : s->base[region & 7];
    if (size && offset <= AXI_MAX - base && size - 1 <= AXI_MAX - base - offset) {
        DMAAccess access = channel == WRITE_OFM || channel == WRITE_DMA ? DMA_WRITE : DMA_READ;
        uint8_t* p = accel_dma(&s->parent, base + offset, size, access);
        if (p) {
            return p;
        }
    }
    unsigned cfg = channel == READ_CMD ? s->qconfig : s->regioncfg >> (2 * (region & 7));
    s->status |= ST_BUS_ERROR | (channel << 12) | ((cfg & 2) << 10);
    return NULL;
}

static bool dma_start(Dma* d) {
    unsigned src = d->src.region, dst = d->dst.region;
    unsigned mode = MAX(src, dst) >> 9;
    if ((src & 0x1ff) >= 8 || ((dst & 0x100) ? !(dst & 1) : (dst & 255) >= 8) ||
        mode > 2 || !d->length || (mode && !d->size[0]) || (mode == 2 && !d->size[1])) {
        return false;
    }
    d->src_pos = d->src.offset;
    d->dst_pos = d->dst.offset;
    d->pos = d->row = d->plane = 0;
    return true;
}

static bool dma_step(EthosU65* s) {
    Dma* d = &s->dma;
    unsigned mode = MAX(d->src.region, d->dst.region) >> 9;
    unsigned rows = mode ? d->size[0] : 1;
    unsigned planes = mode == 2 ? d->size[1] : 1;
    uint64_t n = MIN(d->length - d->pos, 65536);
    uint8_t* src = u65_access(s, READ_DMA, d->src.region, d->src_pos, n);
    uint8_t* dst;
    if (!src) {
        return false;
    }
    if (d->dst.region & 0x100) {
        if (d->dst_pos >= U65_SHRAM || n > U65_SHRAM - d->dst_pos) {
            return false;
        }
        dst = s->shram + d->dst_pos;
    } else {
        dst = u65_access(s, WRITE_DMA, d->dst.region, d->dst_pos, n);
        if (!dst) {
            return false;
        }
    }
    memmove(dst, src, n);
    d->pos += n;
    d->src_pos += n;
    d->dst_pos += n;
    if (d->pos == d->length) {
        d->pos = 0;
        if (++d->row == rows) {
            d->row = 0;
            if (++d->plane == planes) {
                s->operation = 0;
                return true;
            }
        }
        for (unsigned i = 0; i < (d->row ? 1 : 2); i++) {
            if ((d->src.region >> 9) > i) {
                d->src_pos += d->skip[i];
            }
            if ((d->dst.region >> 9) > i) {
                d->dst_pos += d->skip[i];
            }
        }
    }
    return true;
}

static bool set_payload(EthosU65* s, unsigned reg, uint64_t value) {
    KernelConfig* k = &s->config;
    Dma* d = &s->dma;
    FeatureMap* map;

    switch (reg) {
    case 0x4000 ... 0x4006:
        map = &k->input;
        break;
    case 0x4010 ... 0x4016:
        map = &k->output;
        break;
    case 0x4080 ... 0x4086:
        map = &k->input2;
        break;
    case 0x4020:
        k->weight.offset = value;
        return true;
    case 0x4021:
        k->weight.length = value;
        return value <= UINT32_MAX;
    case 0x4022:
        k->bias.offset = value;
        return true;
    case 0x4023:
        k->bias.length = value;
        return value < (1 << 20);
    case 0x4024:
        k->ofm_scale = value;
        return value >> 38 == 0;
    case 0x4025:
        k->a_scale = value;
        return value >> 38 == 0;
    case 0x4026:
        k->b_scale = value;
        return value <= UINT32_MAX;
    case 0x4030:
        d->src.offset = value;
        return true;
    case 0x4031:
        d->dst.offset = value;
        return true;
    case 0x4032:
        d->length = value;
        return true;
    case 0x4033:
    case 0x4034:
        d->skip[reg - 0x4033] = value;
        return true;
    default:
        return false;
    }
    int64_t stride = (int64_t)(value << 16) >> 16;
    switch (reg & 15) {
    case 4:
        map->stride_x = stride;
        break;
    case 5:
        map->stride_y = stride;
        break;
    case 6:
        map->stride_c = stride;
        break;
    default:
        map->base[reg & 3] = value;
        break;
    }
    return true;
}

static bool set_parameter(EthosU65* s, unsigned reg, unsigned value) {
    KernelConfig* k = &s->config;
    Dma* d = &s->dma;
    FeatureMap* map = reg >= 0x180 ? &k->input2 : reg >= 0x110 ? &k->output
                                                               : &k->input;

    switch (reg) {
    case 0x100:
        k->top = value;
        return value < 128;
    case 0x101:
        k->left = value;
        return value < 128;
    case 0x102:
        k->right = value;
        return value <= 128;
    case 0x103:
        k->bottom = value;
        return value <= 128;
    case 0x104:
        k->in_depth = value + 1;
        break;
    case 0x107:
        k->upscale = value;
        return value <= 2;
    case 0x111:
        k->width = value + 1;
        break;
    case 0x112:
        k->height = value + 1;
        break;
    case 0x113:
        k->depth = value + 1;
        break;
    case 0x117:
        k->block_depth = value + 1;
        return value < 128;
    case 0x120:
        k->kw_m1 = value;
        break;
    case 0x121:
        k->kh_m1 = value;
        break;
    case 0x122:
        k->stride = value;
        return value < 0x1000;
    case 0x123:
        return value == 0; /* One core on U65-256. */
    case 0x124:
        return value <= 1; /* Integer accumulators. */
    case 0x125:
        k->activation = value;
        break;
    case 0x126:
        k->minimum = value;
        break;
    case 0x127:
        k->maximum = value;
        break;
    case 0x128:
        k->weight.region = value;
        return value < 8;
    case 0x129:
        k->bias.region = value;
        return value < 8;
    case 0x130:
        d->src.region = value;
        break;
    case 0x131:
        d->dst.region = value;
        break;
    case 0x132:
    case 0x133:
        d->size[reg - 0x132] = value;
        break;
    case 0x180:
        k->broadcast = value;
        return !(value & ~0xc7);
    case 0x181:
        k->scalar = value;
        break;
    case 0x105:
    case 0x114:
    case 0x185:
        map->precision = value;
        break;
    case 0x109:
    case 0x118:
    case 0x189:
        map->zero = value;
        break;
    case 0x10a:
    case 0x11a:
    case 0x18a:
        map->width = value + 1;
        break;
    case 0x10b:
    case 0x11b:
    case 0x18b:
        map->height[0] = value + 1;
        break;
    case 0x10c:
    case 0x11c:
    case 0x18c:
        map->height[1] = value + 1;
        break;
    case 0x10f:
    case 0x11f:
    case 0x18f:
        map->region = value;
        return value < 8;
    /* Block scheduling and physical SHRAM partitioning are implicit. */
    case 0x115:
        return value < 64;
    case 0x116:
        return value < 32;
    case 0x10d:
    case 0x12d:
    case 0x18d:
        return value <= 48;
    case 0x12f:
        return value <= 3;
    default:
        return false;
    }
    return true;
}

static bool issue(EthosU65* s, unsigned op, unsigned param) {
    switch (op) {
    case OP_STOP:
    case OP_IRQ:
        s->status |= ST_IRQ | (param << 16);
        if (op == OP_STOP) {
            s->status &= ~ST_RUNNING;
            if (s->qread + 4 == s->qsize) {
                s->status |= ST_END;
            }
        }
        update_irq(s);
        return true;
    case OP_DMA_WAIT:
        return param <= 1;
    case OP_KERNEL_WAIT:
        return param <= 3;
    case OP_PMU_MASK:
        s->pmu.masked = param != 0;
        return true;
    case OP_DMA:
        s->operation = op;
        return param <= 1 && dma_start(&s->dma);
    case OP_CONV:
    case OP_DEPTHWISE:
    case OP_POOL:
    case OP_ELEMENTWISE:
        s->operation = op;
        return u65_kernel_start(s, param);
    default:
        return set_parameter(s, op, param);
    }
}

static bool next_command(EthosU65* s) {
    if ((s->qbase & 3) || (s->qsize & 3) || s->qsize > MAX_QUEUE || s->qread >= s->qsize) {
        return false;
    }
    uint8_t* p = u65_access(s, READ_CMD, 0, s->qread, 4);
    if (!p) {
        return false;
    }
    uint32_t word = ldl_le_p(p);
    unsigned op = word & 0xffff, value = word >> 16;
    if (op & 0x4000) {
        if (s->qsize - s->qread < 8) {
            return false;
        }
        p = u65_access(s, READ_CMD, 0, s->qread + 4, 4);
        if (!p || !set_payload(s, op, ((uint64_t)value << 32) | (uint32_t)ldl_le_p(p))) {
            return false;
        }
        s->qread += 8;
    } else {
        if (!issue(s, op, value)) {
            return false;
        }
        s->qread += 4;
    }
    return true;
}

static uint32_t run(AccelDevice* dev) {
    EthosU65* s = (EthosU65*)dev;
    bool ok;

    pmu_tick(s);
    if (s->operation == OP_DMA) {
        ok = dma_step(s);
    } else if (s->operation) {
        ok = u65_kernel_step(s);
        if (!s->operation) {
            release_kernel(dev);
        }
    } else {
        ok = next_command(s);
    }
    if (!ok) {
        release_kernel(dev);
        s->operation = 0;
        s->status &= ~ST_RUNNING;
        s->status |= ST_IRQ;
        if (!(s->status & ST_BUS_ERROR)) {
            s->status |= ST_PARSE_ERROR;
        }
        update_irq(s);
    }
    return s->status & ST_RUNNING ? 1 : 0;
}

const AccelOps ethos_u65_ops = {
    .size = sizeof(EthosU65),
    .reset = reset,
    .destroy = release_kernel,
    .read = read_reg,
    .write = write_reg,
    .run = run,
};
