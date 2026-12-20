#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/virtio/virtio-mmio.h"

#include <inttypes.h>
#include <linux/virtio_config.h>
#include <linux/virtio_mmio.h>

typedef struct VirtioMMIO {
    VirtioDevice device;
    IRQState irq;
    uint32_t device_features_sel, driver_features_sel, queue_sel;
    uint32_t irq_status;
    VirtioQueue queues[];
} VirtioMMIO;

static void set_interrupt_status(VirtioMMIO* s, uint32_t status) {
    s->irq_status = status;
    qemu_set_irq(&s->irq, status != 0);
}

static void notify(VirtioDevice* dev, unsigned index, unsigned events) {
    VirtioMMIO* s = container_of(dev, VirtioMMIO, device);
    uint32_t status = s->irq_status;
    if (events & VIRTIO_NOTIFY_QUEUE) {
        status |= VIRTIO_MMIO_INT_VRING;
    }
    if (events & VIRTIO_NOTIFY_CONFIG) {
        status |= VIRTIO_MMIO_INT_CONFIG;
    }
    set_interrupt_status(s, status);
}

static uint64_t read_register(const VirtioMMIO* s, uint64_t offset, unsigned size) {
    if (offset >= VIRTIO_MMIO_CONFIG) {
        return virtio_read_config(&s->device, offset - VIRTIO_MMIO_CONFIG, size);
    }
    bool selected = s->queue_sel < s->device.ops->queues;
    switch (offset) {
    case VIRTIO_MMIO_MAGIC_VALUE:
        return 0x74726976;
    case VIRTIO_MMIO_VERSION:
        return 2;
    case VIRTIO_MMIO_DEVICE_ID:
        return s->device.ops->id;
    case VIRTIO_MMIO_VENDOR_ID:
        return 0x554d4551;
    case VIRTIO_MMIO_DEVICE_FEATURES:
        return virtio_features(&s->device, s->device_features_sel);
    case VIRTIO_MMIO_QUEUE_NUM_MAX:
        return selected ? s->device.ops->queue_size : 0;
    case VIRTIO_MMIO_QUEUE_READY:
        return selected && s->queues[s->queue_sel].ready;
    case VIRTIO_MMIO_INTERRUPT_STATUS:
        return s->irq_status;
    case VIRTIO_MMIO_STATUS:
        return s->device.status;
    case VIRTIO_MMIO_CONFIG_GENERATION:
        return s->device.generation;
    default:
        return 0;
    }
}

static IoResult read_mmio(void* opaque, uint64_t offset, unsigned size, uint64_t* value) {
    VirtioMMIO* s = opaque;
    *value = read_register(s, offset, size);
    if (s->device.trace) {
        fprintf(s->device.trace, "%s: read [0x%" PRIx64 "] = 0x%" PRIx64 "\n",
                device_name(s->device.ops->kind, DEVICE_BUS_MMIO), offset, *value);
    }
    return IO_OK;
}

static void write_queue(VirtioMMIO* s, uint64_t offset, uint32_t value) {
    if (offset == VIRTIO_MMIO_QUEUE_READY) {
        if (value <= 1) {
            virtio_queue_set_ready(&s->device, s->queue_sel, value);
        }
        return;
    }
    if (offset == VIRTIO_MMIO_QUEUE_NUM) {
        virtio_queue_set_size(&s->device, s->queue_sel, value);
        return;
    }
    VirtioQueue* q = virtio_queue_config(&s->device, s->queue_sel);
    if (!q) {
        return;
    }
    switch (offset) {
    case VIRTIO_MMIO_QUEUE_DESC_LOW:
        io_write_half(&q->desc, false, value);
        break;
    case VIRTIO_MMIO_QUEUE_DESC_HIGH:
        io_write_half(&q->desc, true, value);
        break;
    case VIRTIO_MMIO_QUEUE_AVAIL_LOW:
        io_write_half(&q->avail, false, value);
        break;
    case VIRTIO_MMIO_QUEUE_AVAIL_HIGH:
        io_write_half(&q->avail, true, value);
        break;
    case VIRTIO_MMIO_QUEUE_USED_LOW:
        io_write_half(&q->used, false, value);
        break;
    case VIRTIO_MMIO_QUEUE_USED_HIGH:
        io_write_half(&q->used, true, value);
        break;
    }
}

static void reset_mmio(void* opaque) {
    VirtioMMIO* s = opaque;
    s->device_features_sel = s->driver_features_sel = s->queue_sel = 0;
    set_interrupt_status(s, 0);
    virtio_set_status(&s->device, 0);
}

static IoResult write_mmio(void* opaque, uint64_t offset, uint64_t value, unsigned size) {
    VirtioMMIO* s = opaque;
    if (offset >= VIRTIO_MMIO_CONFIG) {
        virtio_write_config(&s->device, offset - VIRTIO_MMIO_CONFIG, value, size);
        return IO_OK;
    }
    value = (uint32_t)value;
    const char* name = device_name(s->device.ops->kind, DEVICE_BUS_MMIO);
    FILE* trace = s->device.trace;
    if (trace) {
        fprintf(trace, "%s: write [0x%" PRIx64 "] = 0x%" PRIx64 "\n", name, offset, value);
    }
    switch (offset) {
    case VIRTIO_MMIO_STATUS:
        value &= 0xff;
        if (!value) {
            reset_mmio(s);
        } else {
            virtio_set_status(&s->device, value);
        }
        break;
    case VIRTIO_MMIO_DEVICE_FEATURES_SEL:
        s->device_features_sel = value;
        break;
    case VIRTIO_MMIO_DRIVER_FEATURES_SEL:
        s->driver_features_sel = value;
        break;
    case VIRTIO_MMIO_DRIVER_FEATURES:
        virtio_set_features(&s->device, s->driver_features_sel, value);
        break;
    case VIRTIO_MMIO_QUEUE_SEL:
        s->queue_sel = value;
        break;
    case VIRTIO_MMIO_QUEUE_NOTIFY:
        if (trace) {
            fprintf(trace, "%s: queue notify index=%" PRIu64 "\n", name, value);
        }
        virtio_process_queue(&s->device, value);
        break;
    case VIRTIO_MMIO_INTERRUPT_ACK:
        set_interrupt_status(s, s->irq_status & ~value);
        if (trace) {
            fprintf(trace, "%s: irq ack mask=%#" PRIx64 " pending=%#x\n", name, value, s->irq_status);
        }
        break;
    default:
        write_queue(s, offset, value);
        break;
    }
    return IO_OK;
}

/* VirtIO 1.2, Virtio Over MMIO / MMIO Device Register Layout:
 * control registers use aligned 32-bit accesses; device-specific
 * configuration fields use 8-bit, aligned 16-bit or aligned 32-bit
 * accesses according to their width, with 64-bit fields split into
 * two 32-bit accesses. */
static bool accepts(void* opaque, uint64_t offset, unsigned size, bool write, uint64_t value) {
    if (offset < VIRTIO_MMIO_CONFIG) {
        return size == 4 && !(offset & 3);
    }
    return size == 1 || (size == 2 && !(offset & 1)) || (size == 4 && !(offset & 3));
}

static void destroy(void* opaque) {
    VirtioMMIO* s = opaque;
    virtio_cleanup(&s->device);
    free(s);
}

static void poll_prepare(void* opaque, IoPoll* poll) {
    VirtioMMIO* s = opaque;
    if (s->device.ops->poll_prepare) {
        s->device.ops->poll_prepare(s->device.opaque, poll);
    }
}

static void poll_dispatch(void* opaque, const IoPoll* poll) {
    VirtioMMIO* s = opaque;
    if (s->device.ops->poll_dispatch) {
        s->device.ops->poll_dispatch(s->device.opaque, poll);
    }
}

bool virtio_mmio_attach(MachineState* machine, IoResource resource, IRQState irq,
                        VirtioDevice device) {
    static const DeviceClass ops = {
        .access = {
            .read = read_mmio,
            .write = write_mmio,
            .widths = IO_WIDTH_ALL,
            .unaligned = true,
            .accepts = accepts,
        },
        .reset = reset_mmio,
        .fini = destroy,
        .name = "virtio-mmio",
        .checkpoint_policy = IO_CHECKPOINT_BLOCKED,
        .poll_prepare = poll_prepare,
        .poll_dispatch = poll_dispatch,
    };
    if (!irq.handler || !irq.target || machine->line_count == ARRAY_SIZE(machine->lines)) {
        virtio_cleanup(&device);
        errno = !irq.handler || !irq.target ? EINVAL : ENOSPC;
        return false;
    }
    VirtioMMIO* s = calloc(1, sizeof(*s) + device.ops->queues * sizeof(s->queues[0]));
    if (!s) {
        int error = errno;
        virtio_cleanup(&device);
        errno = error;
        return false;
    }
    s->device = device;
    DeviceState* transport = io_register_irq_device(machine_io_bus(machine), IO_MMIO, resource,
                                                    s, &ops, &s->irq);
    if (!transport) {
        return false;
    }

    /* Allocate persistent wiring only after all fallible work succeeds. */
    transport->model = device_name(device.ops->kind, DEVICE_BUS_MMIO);
    machine_connect_device_irq(machine, transport, irq);
    virtio_init(&s->device, s->queues, &machine->platform_dma, notify);
    virtio_bind_transport(&s->device, transport);
    return true;
}
