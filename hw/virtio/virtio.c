#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/virtio/virtio.h"
#include "hw/core/machine.h"

#include <linux/virtio_config.h>
#include <linux/virtio_ring.h>

enum { QUEUE_MAX = 1024,
       QUEUE_SLICE = 8 };

void virtio_init(VirtioDevice* dev, VirtioQueue* queues, const DMAAddressSpace* dma,
                 VirtioNotify notify) {
    assert(dev->ops->queues && dev->ops->queue_size && dev->ops->queue_size <= QUEUE_MAX);
    dev->queues = queues;
    dev->dma = dma;
    dev->notify = notify;
    dev->features |= UINT64_C(1) << VIRTIO_F_VERSION_1;
    if (dev->ops->bind) {
        dev->ops->bind(dev);
    }
}

static void continue_queues(void* opaque) {
    virtio_resume_dma(opaque);
}

void virtio_bind_transport(VirtioDevice* dev, DeviceState* transport) {
    dev->work = &transport->work;
    work_init(dev->work, &transport->machine->events, continue_queues, dev);
}

void virtio_cleanup(VirtioDevice* dev) {
    if (dev->work) {
        work_cancel(dev->work);
    }
    if (dev->ops->destroy) {
        dev->ops->destroy(dev->opaque);
    }
}

uint64_t virtio_read_config(const VirtioDevice* dev, uint64_t offset, unsigned size) {
    if (size > dev->config_size || offset > dev->config_size - size) {
        return 0;
    }
    return ldn_le_p((const uint8_t*)dev->config + offset, size);
}

void virtio_write_config(VirtioDevice* dev, uint64_t offset, uint64_t value, unsigned size) {
    if (dev->ops->write_config && size <= dev->config_size && offset <= dev->config_size - size) {
        dev->ops->write_config(dev->opaque, offset, value, size);
    }
}

void virtio_config_changed(VirtioDevice* dev) {
    dev->generation++;
    if (virtio_driver_ready(dev)) {
        dev->notify(dev, 0, VIRTIO_NOTIFY_CONFIG);
    }
}

uint32_t virtio_features(const VirtioDevice* dev, unsigned select) {
    return select < 2 ? dev->features >> (32 * select) : 0;
}

void virtio_set_features(VirtioDevice* dev, unsigned select, uint32_t features) {
    if (select < 2 && !(dev->status & VIRTIO_CONFIG_S_FEATURES_OK)) {
        io_write_half(&dev->driver_features, select, features);
    }
}

void virtio_set_status(VirtioDevice* dev, uint32_t status) {
    status &= 0xff;
    if (!status) {
        if (dev->work) {
            work_cancel(dev->work);
        }
        memset(dev->queues, 0, dev->ops->queues * sizeof(*dev->queues));
        dev->status = 0;
        dev->driver_features = 0;
        if (dev->ops->reset) {
            dev->ops->reset(dev->opaque);
        }
        return;
    }
    dev->status = status | (dev->status & VIRTIO_CONFIG_S_NEEDS_RESET);
    if ((dev->driver_features & ~dev->features) ||
        !(dev->driver_features & (UINT64_C(1) << VIRTIO_F_VERSION_1))) {
        dev->status &= ~VIRTIO_CONFIG_S_FEATURES_OK;
    }
}

/* Ring geometry is immutable while enabled, on both transports. */
VirtioQueue* virtio_queue_config(VirtioDevice* dev, unsigned index) {
    return index < dev->ops->queues && !dev->queues[index].ready ? &dev->queues[index] : NULL;
}

void virtio_queue_set_size(VirtioDevice* dev, unsigned index, uint64_t size) {
    VirtioQueue* q = virtio_queue_config(dev, index);
    if (q && size <= dev->ops->queue_size) {
        q->num = size;
    }
}

void virtio_queue_set_ready(VirtioDevice* dev, unsigned index, bool ready) {
    if (index >= dev->ops->queues) {
        return;
    }
    VirtioQueue* q = &dev->queues[index];
    if (!ready) {
        q->ready = q->deferred = false;
        q->last_avail = q->last_used = 0;
    } else if (!q->ready && q->num && q->num <= dev->ops->queue_size && !(q->num & (q->num - 1)) &&
               !(q->desc & 15) && !(q->avail & 1) && !(q->used & 3)) {
        q->ready = true;
    }
}

uint64_t virtio_iov_size(const struct iovec* iov, unsigned count) {
    uint64_t size = 0;
    for (unsigned i = 0; i < count; i++) {
        size += iov[i].iov_len;
    }
    return size;
}

static size_t iov_copy(const struct iovec* iov, unsigned count, size_t offset,
                       void* buffer, size_t size, bool write) {
    size_t copied = 0;
    for (unsigned i = 0; i < count && copied < size; i++) {
        if (offset >= iov[i].iov_len) {
            offset -= iov[i].iov_len;
            continue;
        }
        size_t len = MIN(iov[i].iov_len - offset, size - copied);
        uint8_t* guest = (uint8_t*)iov[i].iov_base + offset;
        uint8_t* host = (uint8_t*)buffer + copied;
        if (write) {
            memcpy(guest, host, len);
        } else {
            memcpy(host, guest, len);
        }
        offset = 0;
        copied += len;
    }
    return copied;
}

size_t virtio_iov_read(const struct iovec* iov, unsigned count, size_t offset,
                       void* buffer, size_t size) {
    return iov_copy(iov, count, offset, buffer, size, false);
}

size_t virtio_iov_write(const struct iovec* iov, unsigned count, size_t offset,
                        const void* buffer, size_t size) {
    return iov_copy(iov, count, offset, (void*)buffer, size, true);
}

/* Validate the chain and DMA spans before handing any buffers to the device. */
static bool collect_buffers(const VirtioDevice* dev, const VirtioQueue* q,
                            const struct vring_desc* desc, VirtioRequest* req) {
    bool writable = false;
    unsigned index = req->head;
    for (unsigned n = 0; n < q->num && index < q->num; n++) {
        const struct vring_desc* d = &desc[index];
        uint16_t flags = lduw_le_p(&d->flags);
        bool write = flags & VRING_DESC_F_WRITE;
        if ((flags & VRING_DESC_F_INDIRECT) || (writable && !write)) {
            return false;
        }
        writable = write;
        uint32_t len = ldl_le_p(&d->len);
        if (len) {
            void* ptr = dma_map(dev->dma, ldq_le_p(&d->addr), len, write ? DMA_WRITE : DMA_READ);
            if (!ptr) {
                return false;
            }
            req->out[req->out_num + req->in_num] = (struct iovec){ptr, len};
            if (write) {
                req->in_num++;
            } else {
                req->out_num++;
            }
        }
        if (!(flags & VRING_DESC_F_NEXT)) {
            req->in = req->out + req->out_num;
            return true;
        }
        index = lduw_le_p(&d->next);
    }
    return false;
}

static unsigned process_queue(VirtioDevice* dev, unsigned index) {
    VirtioQueue* q = &dev->queues[index];
    const struct vring_desc* desc = (void*)dma_map(dev->dma, q->desc,
                                                   q->num * sizeof(*desc), DMA_READ);
    const struct vring_avail* avail = (void*)dma_map(dev->dma, q->avail,
                                                     offsetof(struct vring_avail, ring) + q->num * sizeof(uint16_t), DMA_READ);
    struct vring_used* used = (void*)dma_map(dev->dma, q->used,
                                             offsetof(struct vring_used, ring) + q->num * sizeof(used->ring[0]), DMA_WRITE);
    if (!desc || !avail || !used) {
        return VIRTIO_NOTIFY_CONFIG;
    }
    uint16_t count = lduw_le_p(&avail->idx) - q->last_avail;
    if (count > q->num) {
        return VIRTIO_NOTIFY_CONFIG;
    }
    uint16_t start = q->last_used;
    unsigned events = 0;
    for (unsigned i = 0; i < count; i++) {
        /* Leave only ring indices across slices. In particular, no DMA
         * pointers survive a change of bus mastering or address mapping. */
        if (i == QUEUE_SLICE && dev->work) {
            q->deferred = true;
            work_schedule(dev->work);
            break;
        }
        struct iovec buffers[QUEUE_MAX];
        VirtioRequest req = {
            .out = buffers,
            .queue = index,
            .features = dev->driver_features,
            .head = lduw_le_p(&avail->ring[q->last_avail & (q->num - 1)]),
        };
        if (!collect_buffers(dev, q, desc, &req)) {
            events |= VIRTIO_NOTIFY_CONFIG;
            break;
        }
        uint64_t capacity = virtio_iov_size(req.in, req.in_num);
        uint32_t size = 0;
        VirtioResult result = dev->ops->request(dev->opaque, &req, &size);
        if (result == VIRTIO_PENDING) {
            break;
        }
        if (result != VIRTIO_COMPLETE || size > capacity) {
            events |= VIRTIO_NOTIFY_CONFIG;
            break;
        }
        struct vring_used_elem* entry = &used->ring[q->last_used & (q->num - 1)];
        stl_le_p(&entry->id, req.head);
        stl_le_p(&entry->len, size);
        q->last_avail++;
        stw_le_p(&used->idx, ++q->last_used);
    }
    if (start != q->last_used && !(lduw_le_p(&avail->flags) & VRING_AVAIL_F_NO_INTERRUPT)) {
        events |= VIRTIO_NOTIFY_QUEUE;
    }
    return events;
}

bool virtio_driver_ready(const VirtioDevice* dev) {
    const uint32_t required = VIRTIO_CONFIG_S_DRIVER_OK | VIRTIO_CONFIG_S_FEATURES_OK;
    const uint32_t failed = VIRTIO_CONFIG_S_FAILED | VIRTIO_CONFIG_S_NEEDS_RESET;
    return (dev->status & (required | failed)) == required;
}

void virtio_process_queue(VirtioDevice* dev, unsigned index) {
    if (index >= dev->ops->queues || !dev->queues[index].ready ||
        !virtio_driver_ready(dev)) {
        return;
    }
    /* A transport may suspend DMA while the driver owns the rings. A
     * later kick or asynchronous backend completion is still valid. */
    dev->queues[index].deferred = !dev->dma->enabled;
    if (dev->queues[index].deferred) {
        return;
    }
    unsigned events = process_queue(dev, index);
    if (events & VIRTIO_NOTIFY_CONFIG) {
        dev->status |= VIRTIO_CONFIG_S_NEEDS_RESET;
    }
    if (events) {
        dev->notify(dev, index, events);
    }
}

void virtio_resume_dma(VirtioDevice* dev) {
    for (unsigned i = 0; i < dev->ops->queues; i++) {
        if (dev->queues[i].deferred) {
            virtio_process_queue(dev, i);
        }
    }
}
