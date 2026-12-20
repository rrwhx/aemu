/* Exercise a split ring directly, with no MMIO registers or board. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/virtio/virtio.h"
#include "hw/core/machine.h"

#include <linux/virtio_config.h>
#include <linux/virtio_ring.h>

enum { DESC = 0,
       AVAIL = 64,
       SOURCE = 96,
       USED = 128,
       DEST = 256 };
#define RAM_BASE (UINT64_C(1) << 32)

typedef struct QueueTest {
    unsigned requests, notifications, events;
    bool pending;
    _Alignas(16) uint8_t ram[512];
} QueueTest;

static void notify(VirtioDevice* dev, unsigned index, unsigned events) {
    QueueTest* test = dev->opaque;
    test->notifications++;
    test->events = events;
}

static VirtioResult request(void* opaque, VirtioRequest* req, uint32_t* used) {
    QueueTest* test = opaque;
    assert(req->queue == 1 && req->head == 0 && req->features == (UINT64_C(1) << VIRTIO_F_VERSION_1));
    assert(req->out_num == 1 && req->in_num == 1);
    assert(req->out->iov_base == test->ram + SOURCE && req->out->iov_len == 4);
    assert(req->in->iov_base == test->ram + DEST && req->in->iov_len == 4);
    assert(!memcmp(req->out->iov_base, "send", 4));
    test->requests++;
    if (test->pending) {
        return VIRTIO_PENDING;
    }
    *used = virtio_iov_write(req->in, req->in_num, 0, "data", 4);
    return VIRTIO_COMPLETE;
}

static VirtioResult fill_byte(void* opaque, VirtioRequest* req, uint32_t* used) {
    unsigned* processed = opaque;
    assert(req->in_num == 1 && req->in->iov_len == 1);
    *(uint8_t*)req->in->iov_base = ++*processed;
    *used = 1;
    return VIRTIO_COMPLETE;
}

static void complete(VirtioDevice* dev, unsigned index, unsigned events) {
    assert(!index && events == VIRTIO_NOTIFY_QUEUE);
}

static void check_queue_slices(void) {
    enum { N = 32,
           A = 512,
           U = 640,
           DATA = 1024 };
    static const VirtioDeviceOps ops = {.queues = 1, .queue_size = N, .request = fill_byte};
    MachineState m = {0};
    _Alignas(16) uint8_t pages[2][2048] = {0};
    PhysicalAddressSpace space = {
        .backing = (char*)pages[0],
        .region_count = 1,
        .regions = {{.size = sizeof(pages[0])}},
    };
    DMAAddressSpace dma = {.enabled = true, .memory = &space};
    DeviceState transport = {.machine = &m};
    unsigned processed = 0;
    VirtioDevice dev = {.ops = &ops, .opaque = &processed};
    VirtioQueue queue = {.num = N, .avail = A, .used = U};
    virtio_init(&dev, &queue, &dma, complete);
    virtio_bind_transport(&dev, &transport);
    dev.driver_features = dev.features;
    virtio_set_status(&dev, VIRTIO_CONFIG_S_DRIVER | VIRTIO_CONFIG_S_ACKNOWLEDGE |
                                VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK);
    virtio_queue_set_ready(&dev, 0, true);
    struct vring_desc* desc = (void*)pages[0];
    struct vring_avail* avail = (void*)(pages[0] + A);
    for (unsigned i = 0; i < N; i++) {
        stq_le_p(&desc[i].addr, DATA + i);
        stl_le_p(&desc[i].len, 1);
        stw_le_p(&desc[i].flags, VRING_DESC_F_WRITE);
        stw_le_p(&avail->ring[i], i);
    }
    stw_le_p(&avail->idx, N);
    virtio_process_queue(&dev, 0);
    unsigned first = processed;
    assert(first && first < N && m.events.head && queue.last_used == first);
    /* Changing the backing between callbacks must redirect subsequent DMA. */
    memcpy(pages[1], pages[0], sizeof(pages[0]));
    space.backing = (char*)pages[1];
    event_loop_dispatch(&m.events);
    assert(processed > first && !pages[0][DATA + first] && pages[1][DATA + first] == first + 1);
    for (unsigned i = 0; m.events.head && i < N; i++) {
        event_loop_dispatch(&m.events);
    }
    assert(processed == N && queue.last_used == N && !m.events.head);
    stw_le_p(pages[1] + A + 2, 2 * N);
    virtio_process_queue(&dev, 0);
    assert(m.events.head);
    virtio_set_status(&dev, 0);
    assert(!m.events.head && !queue.ready);
    virtio_cleanup(&dev);
}

int main(void) {
    check_queue_slices();
    static const VirtioDeviceOps ops = {.queues = 2, .queue_size = 4, .request = request};
    QueueTest test = {.pending = true};
    PhysicalAddressSpace memory = {
        .backing = (char*)test.ram,
        .size = sizeof(test.ram),
        .region_count = 1,
        .regions = {{.base = RAM_BASE, .size = sizeof(test.ram)}},
    };
    DMAAddressSpace dma = {.memory = &memory, .enabled = true};
    VirtioDevice dev = {.ops = &ops, .opaque = &test};
    VirtioQueue queues[2] = {0};
    virtio_init(&dev, queues, &dma, notify);
    virtio_set_status(&dev, 0);
    VirtioQueue* q = &queues[1];
    *q = (VirtioQueue){
        .num = 3,
        .desc = RAM_BASE + DESC,
        .avail = RAM_BASE + AVAIL,
        .used = RAM_BASE + USED,
    };
    virtio_queue_set_ready(&dev, 1, true);
    assert(!q->ready);
    q->num = 2 * ops.queue_size;
    virtio_queue_set_ready(&dev, 1, true);
    assert(!q->ready);
    q->num = 4;
    virtio_queue_set_ready(&dev, 1, true);
    assert(q->ready);
    struct vring_desc* desc = (void*)(test.ram + DESC);
    struct vring_avail* avail = (void*)(test.ram + AVAIL);
    struct vring_used* used = (void*)(test.ram + USED);
    memcpy(test.ram + SOURCE, "send", 4);
    stq_le_p(&desc[0].addr, RAM_BASE + SOURCE);
    stl_le_p(&desc[0].len, 4);
    stw_le_p(&desc[0].flags, VRING_DESC_F_NEXT);
    stw_le_p(&desc[0].next, 1);
    stq_le_p(&desc[1].addr, RAM_BASE + DEST);
    stl_le_p(&desc[1].len, 4);
    stw_le_p(&desc[1].flags, VRING_DESC_F_WRITE);
    stw_le_p(&avail->idx, 1);

    unsigned ready = VIRTIO_CONFIG_S_DRIVER | VIRTIO_CONFIG_S_ACKNOWLEDGE |
                     VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK;
    virtio_set_status(&dev, ready);
    virtio_process_queue(&dev, 1);
    assert(!test.requests && !(dev.status & VIRTIO_CONFIG_S_FEATURES_OK));
    dev.driver_features = dev.features;
    virtio_set_status(&dev, ready);
    virtio_process_queue(&dev, 1);
    assert(test.requests == 1 && !test.notifications && !q->last_avail && !q->last_used);
    test.pending = false;
    virtio_process_queue(&dev, 1);
    virtio_process_queue(&dev, 1);
    assert(test.requests == 2 && test.notifications == 1 && test.events == VIRTIO_NOTIFY_QUEUE);
    assert(lduw_le_p(&used->idx) == 1 && ldl_le_p(&used->ring[0].len) == 4);
    assert(!memcmp(test.ram + DEST, "data", 4));

    stw_le_p(&avail->flags, VRING_AVAIL_F_NO_INTERRUPT);
    stw_le_p(&avail->idx, 2);
    virtio_process_queue(&dev, 1);
    assert(test.requests == 3 && test.notifications == 1 && q->last_used == 2);
    stw_le_p(&desc->next, 0); /* Descriptor points back to itself. */
    stw_le_p(&avail->idx, 3);
    virtio_process_queue(&dev, 1);
    assert(test.requests == 3 && q->last_avail == 2 && test.events == VIRTIO_NOTIFY_CONFIG);
    assert(dev.status & VIRTIO_CONFIG_S_NEEDS_RESET);
    virtio_set_status(&dev, 0);
    assert(!dev.driver_features && !dev.status && !q->ready && !q->last_used);
    return 0;
}
