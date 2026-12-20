/* Modern VirtIO PCI transport. Queue execution and all device state
 * belong to the same VirtioDevice implementations used by VirtIO-MMIO. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/virtio/virtio-pci.h"

#include <linux/pci_regs.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_pci.h>

enum {
    VIRTIO_BAR = 0,
    MSIX_BAR = 2,
    BAR_SIZE = 0x4000,
    COMMON = 0,
    ISR = 0x1000,
    DEVICE = 0x2000,
    NOTIFY = 0x3000,
    NOTIFY_STRIDE = 4,
};

typedef struct VirtioPCI {
    PCIDevice parent;
    VirtioDevice device;
    uint32_t device_sel, driver_sel;
    uint16_t queue_sel, config_vector;
    uint8_t isr, config_cap;
    uint16_t* vectors;
    VirtioQueue queues[];
} VirtioPCI;

static void notify(VirtioDevice* v, unsigned queue, unsigned events) {
    VirtioPCI* s = container_of(v, VirtioPCI, device);
    if (pci_msix_enabled(&s->parent)) {
        if (events & VIRTIO_NOTIFY_QUEUE) {
            pci_notify(&s->parent, s->vectors[queue]);
        }
        if (events & VIRTIO_NOTIFY_CONFIG) {
            pci_notify(&s->parent, s->config_vector);
        }
    } else {
        s->isr |= events;
        pci_set_irq(&s->parent, true);
    }
}

static void reset(PCIDevice* dev) {
    VirtioPCI* s = (VirtioPCI*)dev;
    s->device_sel = s->driver_sel = s->queue_sel = s->isr = 0;
    s->config_vector = VIRTIO_MSI_NO_VECTOR;
    pci_set_irq(dev, false);
    virtio_set_status(&s->device, 0);
    pci_msix_clear_pending(dev);
    for (unsigned i = 0; i < s->device.ops->queues; i++) {
        s->vectors[i] = VIRTIO_MSI_NO_VECTOR;
        s->queues[i].num = s->device.ops->queue_size;
    }
}

static uint64_t read_bar(PCIDevice* dev, unsigned bar, uint64_t off, unsigned size) {
    VirtioPCI* s = (VirtioPCI*)dev;
    VirtioDevice* v = &s->device;

    if (bar != VIRTIO_BAR) {
        return 0;
    }
    if (off >= DEVICE && off < NOTIFY) {
        return virtio_read_config(v, off - DEVICE, size);
    }
    if (off == ISR) {
        uint8_t status = s->isr;
        s->isr = 0;
        pci_set_irq(dev, false);
        return status;
    }
    switch (off) {
    case VIRTIO_PCI_COMMON_DFSELECT:
        return s->device_sel;
    case VIRTIO_PCI_COMMON_DF:
        return virtio_features(v, s->device_sel);
    case VIRTIO_PCI_COMMON_GFSELECT:
        return s->driver_sel;
    case VIRTIO_PCI_COMMON_GF:
        return s->driver_sel < 2 ? (uint32_t)(v->driver_features >> (32 * s->driver_sel)) : 0;
    case VIRTIO_PCI_COMMON_MSIX:
        return s->config_vector;
    case VIRTIO_PCI_COMMON_NUMQ:
        return v->ops->queues;
    case VIRTIO_PCI_COMMON_STATUS:
        return v->status;
    case VIRTIO_PCI_COMMON_CFGGENERATION:
        return v->generation;
    case VIRTIO_PCI_COMMON_Q_SELECT:
        return s->queue_sel;
    }
    if (s->queue_sel >= v->ops->queues) {
        return 0;
    }
    VirtioQueue* q = &s->queues[s->queue_sel];
    switch (off) {
    case VIRTIO_PCI_COMMON_Q_SIZE:
        return q->num;
    case VIRTIO_PCI_COMMON_Q_MSIX:
        return s->vectors[s->queue_sel];
    case VIRTIO_PCI_COMMON_Q_ENABLE:
        return q->ready;
    case VIRTIO_PCI_COMMON_Q_NOFF:
        return s->queue_sel;
    case VIRTIO_PCI_COMMON_Q_DESCLO:
        return size == 8 ? q->desc : (uint32_t)q->desc;
    case VIRTIO_PCI_COMMON_Q_DESCHI:
        return q->desc >> 32;
    case VIRTIO_PCI_COMMON_Q_AVAILLO:
        return size == 8 ? q->avail : (uint32_t)q->avail;
    case VIRTIO_PCI_COMMON_Q_AVAILHI:
        return q->avail >> 32;
    case VIRTIO_PCI_COMMON_Q_USEDLO:
        return size == 8 ? q->used : (uint32_t)q->used;
    case VIRTIO_PCI_COMMON_Q_USEDHI:
        return q->used >> 32;
    default:
        return 0;
    }
}

static void set_address(uint64_t* address, uint64_t off, uint64_t value, unsigned size) {
    if (size == 8) {
        *address = value;
    } else if (size == 4) {
        io_write_half(address, off & 4, value);
    }
}

static void write_bar(PCIDevice* dev, unsigned bar, uint64_t off, uint64_t value, unsigned size) {
    VirtioPCI* s = (VirtioPCI*)dev;
    VirtioDevice* v = &s->device;
    uint16_t vector = value <= v->ops->queues ? value : VIRTIO_MSI_NO_VECTOR;

    if (bar != VIRTIO_BAR) {
        return;
    }
    if (off >= DEVICE && off < NOTIFY) {
        virtio_write_config(v, off - DEVICE, value, size);
        return;
    }
    if (off >= NOTIFY) {
        if ((size == 2 || size == 4) && off - NOTIFY == (uint16_t)value * NOTIFY_STRIDE) {
            virtio_process_queue(v, (uint16_t)value);
        }
        return;
    }
    switch (off) {
    case VIRTIO_PCI_COMMON_DFSELECT:
        s->device_sel = value;
        return;
    case VIRTIO_PCI_COMMON_GFSELECT:
        s->driver_sel = value;
        return;
    case VIRTIO_PCI_COMMON_GF:
        virtio_set_features(v, s->driver_sel, value);
        return;
    case VIRTIO_PCI_COMMON_MSIX:
        s->config_vector = vector;
        return;
    case VIRTIO_PCI_COMMON_STATUS:
        if ((uint8_t)value) {
            virtio_set_status(v, (uint8_t)value);
        } else {
            reset(dev);
        }
        return;
    case VIRTIO_PCI_COMMON_Q_SELECT:
        s->queue_sel = value;
        return;
    }
    if (off == VIRTIO_PCI_COMMON_Q_MSIX && s->queue_sel < v->ops->queues) {
        s->vectors[s->queue_sel] = vector;
        return;
    }
    if (off == VIRTIO_PCI_COMMON_Q_SIZE) {
        virtio_queue_set_size(v, s->queue_sel, value);
        return;
    }
    VirtioQueue* q = virtio_queue_config(v, s->queue_sel);
    if (q) {
        switch (off) {
        case VIRTIO_PCI_COMMON_Q_ENABLE:
            if (value == 1) {
                virtio_queue_set_ready(v, s->queue_sel, true);
            }
            break;
        case VIRTIO_PCI_COMMON_Q_DESCLO:
        case VIRTIO_PCI_COMMON_Q_DESCHI:
            set_address(&q->desc, off, value, size);
            break;
        case VIRTIO_PCI_COMMON_Q_AVAILLO:
        case VIRTIO_PCI_COMMON_Q_AVAILHI:
            set_address(&q->avail, off, value, size);
            break;
        case VIRTIO_PCI_COMMON_Q_USEDLO:
        case VIRTIO_PCI_COMMON_Q_USEDHI:
            set_address(&q->used, off, value, size);
            break;
        }
    }
}

static void dma_changed(PCIDevice* dev) {
    if (dev->dma.enabled) {
        virtio_resume_dma(&((VirtioPCI*)dev)->device);
    }
}

/* The PCI_CFG capability is a window into the same transport registers.
 * The selected transfer length is independent of the config cycle width. */
static void config_access(PCIDevice* dev, unsigned offset, unsigned size, bool write) {
    VirtioPCI* s = (VirtioPCI*)dev;
    unsigned start = s->config_cap + 16;
    if (offset >= start + 4 || offset + size <= start) {
        return;
    }
    uint8_t* cap = dev->config + s->config_cap;
    uint32_t off = ldl_le_p(cap + VIRTIO_PCI_CAP_OFFSET);
    uint32_t len = ldl_le_p(cap + VIRTIO_PCI_CAP_LENGTH);
    if (!pci_in_d0(dev) || cap[VIRTIO_PCI_CAP_BAR] != VIRTIO_BAR ||
        (len != 1 && len != 2 && len != 4) ||
        (off & (len - 1)) || off > BAR_SIZE - len) {
        if (!write) {
            stl_le_p(dev->config + start, UINT32_MAX);
        }
        return;
    }
    if (write) {
        write_bar(dev, VIRTIO_BAR, off, ldn_le_p(dev->config + start, len), len);
    } else {
        stl_le_p(dev->config + start, read_bar(dev, VIRTIO_BAR, off, len));
    }
}

static void destroy(PCIDevice* dev) {
    virtio_cleanup(&((VirtioPCI*)dev)->device);
}

static void poll_prepare(PCIDevice* dev, IoPoll* poll) {
    VirtioDevice* v = &((VirtioPCI*)dev)->device;
    if (v->ops->poll_prepare) {
        v->ops->poll_prepare(v->opaque, poll);
    }
}

static void poll_dispatch(PCIDevice* dev, const IoPoll* poll) {
    VirtioDevice* v = &((VirtioPCI*)dev)->device;
    if (v->ops->poll_dispatch) {
        v->ops->poll_dispatch(v->opaque, poll);
    }
}

static bool add_cap(PCIDevice* dev, unsigned type, uint32_t offset, uint32_t length) {
    unsigned size = (type == VIRTIO_PCI_CAP_NOTIFY_CFG || type == VIRTIO_PCI_CAP_PCI_CFG) ? 20 : 16;
    unsigned pos = pci_add_capability(dev, PCI_CAP_ID_VNDR, size);
    if (!pos) {
        return false;
    }
    uint8_t* cap = dev->config + pos;
    cap[VIRTIO_PCI_CAP_LEN] = size;
    cap[VIRTIO_PCI_CAP_CFG_TYPE] = type;
    cap[VIRTIO_PCI_CAP_BAR] = VIRTIO_BAR;
    stl_le_p(cap + VIRTIO_PCI_CAP_OFFSET, offset);
    stl_le_p(cap + VIRTIO_PCI_CAP_LENGTH, length);
    if (type == VIRTIO_PCI_CAP_NOTIFY_CFG) {
        stl_le_p(cap + 16, NOTIFY_STRIDE);
    } else if (type == VIRTIO_PCI_CAP_PCI_CFG) {
        ((VirtioPCI*)dev)->config_cap = pos;
        pci_config_writable(dev, pos + VIRTIO_PCI_CAP_BAR, 1);
        pci_config_writable(dev, pos + VIRTIO_PCI_CAP_OFFSET, 12);
    }
    return true;
}

bool virtio_pci_attach(PCIBus* bus, VirtioDevice device) {
    static const PCIDeviceOps ops = {
        .name = "virtio-pci",
        .reset = reset,
        .destroy = destroy,
        .read = read_bar,
        .write = write_bar,
        .config_access = config_access,
        .dma_changed = dma_changed,
        .poll_prepare = poll_prepare,
        .poll_dispatch = poll_dispatch,
    };
    unsigned id = device.ops->id;
    unsigned class_code = id == VIRTIO_ID_BLOCK ? 0x010000 : id == VIRTIO_ID_NET ? 0x020000
                                                                                 : 0x00ff00;
    size_t count = device.ops->queues;
    size_t size = sizeof(VirtioPCI) + count * (sizeof(VirtioQueue) + sizeof(uint16_t));
    PCIDevice* dev = pci_device_new(bus, size, &ops, 0x1af4, 0x1040 + id, class_code, 1);
    if (!dev) {
        virtio_cleanup(&device);
        return false;
    }
    VirtioPCI* s = (VirtioPCI*)dev;
    dev->parent_obj.model = device_name(device.ops->kind, DEVICE_BUS_PCI);
    s->device = device;
    s->vectors = (uint16_t*)(s->queues + count);
    virtio_init(&s->device, s->queues, &dev->dma, notify);
    virtio_bind_transport(&s->device, &dev->parent_obj);
    bool ok = pci_register_bar(dev, VIRTIO_BAR, BAR_SIZE, PCI_BAR_64) &&
              pci_register_bar(dev, MSIX_BAR, 4096, 0) &&
              pci_add_msix(dev, count + 1, MSIX_BAR, 0, 0x800) &&
              add_cap(dev, VIRTIO_PCI_CAP_COMMON_CFG, COMMON, 56) &&
              add_cap(dev, VIRTIO_PCI_CAP_ISR_CFG, ISR, 1) &&
              (!device.config_size || add_cap(dev, VIRTIO_PCI_CAP_DEVICE_CFG, DEVICE, device.config_size)) &&
              add_cap(dev, VIRTIO_PCI_CAP_NOTIFY_CFG, NOTIFY, 4096) &&
              add_cap(dev, VIRTIO_PCI_CAP_PCI_CFG, 0, 0);
    return pci_device_finish(dev, ok);
}
