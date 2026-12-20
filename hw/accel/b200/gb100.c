/* GB100 PCI front end for the NVIDIA open kernel driver. Keep the
 * native register layout independent of the AEMU compute bridge. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/emu-utils.h"
#include "hw/accel/accelerator.h"
#include "gb100.h"
#include <linux/pci_regs.h>

enum {
    PMC_BOOT_0 = 0,
    PMC_BOOT_42 = 0xa00,
};

enum {
    EMEMC = 0x8f2ac0,
    EMEMD = 0x8f2ac4,
    CMD_HEAD = 0x8f2c00,
    CMD_TAIL = 0x8f2c04,
    MSG_HEAD = 0x8f2c80,
    MSG_TAIL = 0x8f2c84,
    AINCW = 1 << 24,
    AINCR = 1 << 25,
    NVDM_COT = 0x14,
    NVDM_RESPONSE = 0x15,
    NVDM_CAPS = 0x16,
    NVDM_CLOCK_BOOST = 0x20,
    FSP_INVALID = 0xa1,
    FSP_UNSUPPORTED = 0xa0,
};

/* The RM channel uses one KiB of external Falcon memory. */
static uint32_t emem_port(Fsp* f, bool store, uint32_t data) {
    unsigned addr = f->ptr & 0xfffc;
    if (addr >= EMEM_BYTES) {
        return 0;
    }
    if (store) {
        stl_le_p(f->emem + addr, data);
    } else {
        data = ldl_le_p(f->emem + addr);
    }
    if (f->ptr & (store ? AINCW : AINCR)) {
        f->ptr += 4;
    }
    return data;
}

static uint32_t cot(GB100* s, const uint8_t* p, uint32_t len) {
    if (len != 860 || lduw_le_p(p) != 2 || lduw_le_p(p + 2) != len) {
        return FSP_INVALID;
    }
    /* NVDM_PAYLOAD_COT v2 ends in the system address of the FMC
     * arguments. This model implements the GSP protocol in C. */
    return gsp_boot(&s->pci, &s->gsp, ldq_le_p(p + 852)) ? 0 : FSP_INVALID;
}

static uint32_t process(GB100* s, unsigned cmd, const uint8_t* p, unsigned len) {
    Fsp* f = &s->fsp;
    switch (cmd) {
    case NVDM_CAPS:
        return len && p[0] == NVDM_CLOCK_BOOST ? 0 : FSP_UNSUPPORTED;
    case NVDM_CLOCK_BOOST:
        if (!len || p[0] > 2) {
            return FSP_INVALID;
        }
        f->clock_boost = p[0] == 1;
        return 0;
    case NVDM_COT:
        return cot(s, p, len);
    default:
        return FSP_UNSUPPORTED;
    }
}

static void submit(GB100* s) {
    Fsp* f = &s->fsp;
    unsigned start = f->head, end = f->tail;
    f->tail = f->head;
    if (start == end || f->reply != f->end) {
        return;
    }
    uint32_t err = FSP_INVALID, cmd = 0;
    if (start < end && end <= EMEM_BYTES - 4 && !((start | end) & 3)) {
        uint8_t* p = f->emem + start;
        uint32_t hdr = ldl_le_p(p + 4);
        cmd = hdr >> 24;
        if ((uint32_t)ldl_le_p(p) >> 30 == 3 && (hdr & 0xffffff) == 0x10de7e) {
            err = process(s, cmd, p + 8, end - start - 4);
        }
    }
    qemu_log_mask(CPU_LOG_GB100, "gb100 FSP type=%#x status=%#x\n", cmd, err);
    if (err && qemu_loglevel_mask(CPU_LOG_GB100)) {
        fflush(logfile);
    }
    stl_le_p(f->emem, 0xc0000000);
    stl_le_p(f->emem + 4, (NVDM_RESPONSE << 24) | 0x10de7e);
    stl_le_p(f->emem + 8, 0);
    stl_le_p(f->emem + 12, cmd);
    stl_le_p(f->emem + 16, err);
    f->reply = 0;
    f->end = 16;
}

static uint32_t reg_read(GB100* s, uint32_t off) {
    if (off >= LEAF && off < TOP_DISABLE + 8) {
        return gb100_intr_read(&s->intr, off);
    }
    if (off >= 0x1400 && off < 0x1500) {
        return s->scratch[(off - 0x1400) / 4];
    }
    if (off >= 0x580 && off < 0x5c0) {
        return s->reset2[(off - 0x580) / 4];
    }
    switch (off) {
    case 0xbb0080:
        off = 0x810080;
        break;
    case 0xbb0084:
        off = 0x810084;
        break;
    default:
        break;
    }
    switch (off) {
    case 0x110804:
    case 0x110808: /* GSP-RM and LibOS heartbeat mailboxes */
        if (s->gsp.active) {
            s->gsp.last_heartbeat = gb100_elapsed_ns(s) / 1000000;
        }
        return s->gsp.last_heartbeat;
    case 0x110008:
        return s->gsp.message_irq ? GSP_SWGEN0 : 0; /* FALCON_IRQSTAT */
    case 0x110018:
    case 0x11001c: /* FALCON_IRQMASK, IRQDEST */
    case 0x111528:
    case 0x11152c: /* RISCV_IRQMASK, IRQDEST */
        return GSP_SWGEN0;
    case 0x118df4:
        return s->timer_latch;
    case 0x118df8:
        return s->timer_latch >> 32;
    case 0x118f54:
        return gb100_elapsed_ns(s) & 0xffffffe0u;
    case 0x118f58:
        return (gb100_elapsed_ns(s) >> 32) & 0x1fffffffu;
    case 0x810080:
    case 0x9400:
        return gb100_ptimer(s) & 0xffffffe0u;
    case 0x810084:
    case 0x9410:
        return (gb100_ptimer(s) >> 32) & 0x1fffffffu;
    case FAULT_GET:
        return s->gsp.fault_get;
    case FAULT_PUT:
        return s->gsp.fault_put;
    case ACCESS_BASE ... ACCESS_BASE + 2 * ACCESS_STRIDE - 1:
        return gb100_access_read(&s->gsp, off - ACCESS_BASE);
    case 0x10fd40:
        return s->window;
    case 0x200bc:
        return s->thermal;
    case EMEMC:
        return s->fsp.ptr;
    case EMEMD:
        return emem_port(&s->fsp, false, 0);
    case CMD_HEAD:
        return s->fsp.head;
    case CMD_TAIL:
        return s->fsp.tail;
    case MSG_HEAD:
        return s->fsp.reply;
    case MSG_TAIL:
        return s->fsp.end;
    case PMC_BOOT_0:
        return 0x1a0000a1;
    case PMC_BOOT_42:
        return 0x1a0a1000;
    case 0x110040:
        return s->gsp.suspended ? 0x80000000 : 0;
    case 0x111388:
        return s->gsp.active ? 0x80 : 0x10;
    case 0x110080:
        return s->gsp.os;
    case 0x110c00:
        return s->gsp.cmd_head;
    case 0x110c04:
        return s->gsp.read;
    case 0x110c80:
        return s->gsp.write;
    case 0x110c84:
        return s->gsp.msg_tail;
    case 0x1100f4:
        return 0x80000400;
    case 0x224fc:
        return 2;
    default:
        return 0;
    }
}

uint64_t gb100_fb_size(PCIDevice* dev) {
    return ((GB100*)dev)->fb.size;
}

static uint64_t read_bar(PCIDevice* dev, unsigned bar, uint64_t off, unsigned size) {
    GB100* s = (GB100*)dev;
    if (bar || (off >= 0x700000 && off < 0x800000)) {
        uint32_t mmio = 0;
        const uint8_t* p = gb100_aperture(s, bar, off, size, DMA_READ, &mmio);
        if (mmio) {
            return size == 4 ? reg_read(s, mmio) : 0;
        }
        if (!p) {
            qemu_log_mask(CPU_LOG_GB100, "gb100 BAR%u read miss %#" PRIx64 "\n", bar, off);
        }
        return p ? ldn_le_p(p, size) : UINT64_MAX;
    }
    return size == 4 ? reg_read(s, off) : 0;
}

static void write_bar(PCIDevice* dev, unsigned bar, uint64_t off, uint64_t v, unsigned size) {
    GB100* s = (GB100*)dev;
    if (bar || (off >= 0x700000 && off < 0x800000)) {
        uint32_t mmio = 0;
        uint8_t* p = gb100_aperture(s, bar, off, size, DMA_WRITE, &mmio);
        if (mmio && size == 4) {
            if (mmio == 0xbb0090) {
                gb100_submit_work(s, v);
            }
            return;
        }
        if (p) {
            stn_le_p(p, size, v);
        } else {
            qemu_log_mask(CPU_LOG_GB100, "gb100 BAR%u write miss %#" PRIx64 "\n", bar, off);
        }
        return;
    }
    if (size != 4) {
        return;
    }
    if ((off >= LEAF && off < TOP_DISABLE + 8) || off == TRIGGER) {
        gb100_intr_write(s, off, v);
    } else if (off >= 0x1400 && off < 0x1500) {
        s->scratch[(off - 0x1400) / 4] = v;
    } else if (off >= 0x580 && off < 0x5c0) {
        s->reset2[(off - 0x580) / 4] = v;
    } else if (off == 0x200bc) {
        s->thermal = v;
    } else {
        switch (off) {
        case ACCESS_BASE ... ACCESS_BASE + 2 * ACCESS_STRIDE - 1:
            gb100_access_write(s, off - ACCESS_BASE, v);
            break;
        case FAULT_GET:
            /* GET also accepts write-one-to-clear error flags. */
            if ((v & 0xfffff) < FAULT_ENTRIES) {
                gb100_fault_get(s, v & 0xfffff);
            }
            break;
        case 0x10fd40:
            s->window = v & 0x7fffff;
            break;
        case 0x118df4: /* SYS_TIMER_OFFSET_0.UPDATE commits both halves. */
            io_write_half(&s->timer_latch, false, v & 0xffffffe0u);
            if (v & 1) {
                s->timer_offset = s->timer_latch;
            }
            break;
        case 0x118df8:
            io_write_half(&s->timer_latch, true, v & 0x1fffffffu);
            break;
        case 0x110004: /* FALCON_IRQSCLR */
            if (v & GSP_SWGEN0) {
                s->gsp.message_irq = false;
            }
            break;
        case 0x110080:
            s->gsp.os = v;
            break;
        case 0x110c00:
            s->gsp.cmd_head = v;
            gsp_doorbell(dev, &s->gsp);
            break;
        case 0x110c84:
            s->gsp.msg_tail = v;
            break;
        case EMEMC:
            s->fsp.ptr = v & (AINCW | AINCR | 0xfffc);
            break;
        case EMEMD:
            emem_port(&s->fsp, true, v);
            break;
        case CMD_HEAD:
            s->fsp.head = v;
            submit(s);
            break;
        case CMD_TAIL:
            s->fsp.tail = v;
            break;
        case MSG_HEAD:
            s->fsp.reply = v;
            break;
        case MSG_TAIL:
            s->fsp.end = v;
            break;
        case 0x810090:
        case 0xbb0090:
            gb100_submit_work(s, v);
            break;
        }
    }
}

static void reset(PCIDevice* dev) {
    GB100* s = (GB100*)dev;
    memset(s->scratch, 0, sizeof(s->scratch));
    memset(s->reset2, 0, sizeof(s->reset2));
    s->intr = (Interrupts){0};
    s->window = 0;
    s->timer_offset = s->timer_latch = 0;
    s->fsp = (Fsp){0};
    gsp_reset(&s->gsp);
    /* FSP firmware is ready to receive GSP bootstrap requests. */
    s->thermal = 0xff;
    anon_memory_reset(&s->fb);
}

static void destroy(PCIDevice* dev) {
    GB100* s = (GB100*)dev;
    gsp_reset(&s->gsp);
    anon_memory_destroy(&s->fb);
}

bool gb100_pci_attach(PCIBus* bus, AccelConfig config) {
    static const PCIDeviceOps ops = {
        .kind = DEVICE_GB100,
        .reset = reset,
        .destroy = destroy,
        /* NV_EP_PCFG_GPU_DEVICE_CONTROL_STATUS_2 lives at 0x88. */
        .express_offset = 0x60,
        .atomic_requester = true,
        .unaligned_bars = (1 << 1) | (1 << 3),
        .read = read_bar,
        .write = write_bar,
    };
    uint64_t size = config.vram_size ? config.vram_size : GB100_DEFAULT_VRAM;
    if (!gb100_valid_vram_size(size)) {
        errno = EINVAL;
        return false;
    }
    PCIDevice* dev = pci_device_new(bus, sizeof(GB100), &ops, 0x10de, 0x2901, 0x030200, 0xa1);
    if (!dev) {
        return false;
    }
    GB100* s = (GB100*)dev;
    if (!anon_memory_init(&s->fb, size)) {
        return pci_device_finish(dev, false);
    }
    stw_le_p(dev->config + PCI_SUBSYSTEM_ID, 0x1999);
    /* NV_PF0_DVSEC0. No management network is present. */
    unsigned dvsec = pci_add_ext_capability(dev, PCI_EXT_CAP_ID_DVSEC, 1, 28);
    if (!dvsec) {
        return pci_device_finish(dev, false);
    }
    stl_le_p(dev->config + dvsec + 4, (28u << 20) | 0x10de);
    uint32_t sizes[PCI_BAR_COUNT] = {0};
    for (uint64_t aperture = GB100_BAR1_SIZE; aperture <= size; aperture <<= 1) {
        sizes[1] |= aperture >> 20;
    }
    bool ok = pci_register_bar(dev, 0, GB100_REG_SIZE, 0) &&
              pci_register_bar(dev, 1, GB100_BAR1_SIZE, PCI_BAR_64 | PCI_BAR_PREFETCH) &&
              pci_register_bar(dev, 3, GB100_INST_SIZE, PCI_BAR_64 | PCI_BAR_PREFETCH) &&
              pci_add_rebar(dev, sizes) && pci_add_msi(dev) && pci_add_msix(dev, 8, 0, 0x3f00000, 0x3f01000) &&
              pci_timer_init(dev, &s->work, gb100_run_channel, dev, true);
    return pci_device_finish(dev, ok);
}
