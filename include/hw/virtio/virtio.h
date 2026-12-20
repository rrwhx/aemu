#ifndef AEMU_VIRTIO_H
#define AEMU_VIRTIO_H

#include "hw/core/device.h"
#include "hw/core/dma.h"
#include "hw/core/ioport.h"

#include <sys/uio.h>

typedef struct VirtioQueue {
    uint64_t desc, avail, used;
    uint32_t num;
    uint16_t last_avail, last_used;
    bool ready, deferred;
} VirtioQueue;

typedef struct VirtioRequest {
    struct iovec *out, *in;
    unsigned out_num, in_num;
    unsigned head, queue;
    uint64_t features; /* Negotiated, including transport features. */
} VirtioRequest;

typedef enum VirtioResult {
    VIRTIO_COMPLETE,
    VIRTIO_PENDING,
    VIRTIO_INVALID,
} VirtioResult;

typedef struct VirtioDevice VirtioDevice;

typedef struct VirtioDeviceOps {
    DeviceKind kind;
    unsigned id, queues, queue_size;
    VirtioResult (*request)(void* opaque, VirtioRequest* request, uint32_t* used);
    /* Called once the transport owns the stable device and its queues. */
    void (*bind)(VirtioDevice* dev);
    void (*write_config)(void* opaque, uint64_t offset, uint64_t value, unsigned size);
    void (*reset)(void* opaque);
    void (*destroy)(void* opaque);
    void (*poll_prepare)(void* opaque, IoPoll* poll);
    void (*poll_dispatch)(void* opaque, const IoPoll* poll);
} VirtioDeviceOps;

enum { VIRTIO_NOTIFY_QUEUE = 1,
       VIRTIO_NOTIFY_CONFIG = 2 };
typedef void (*VirtioNotify)(VirtioDevice* device, unsigned index, unsigned events);

struct VirtioDevice {
    const VirtioDeviceOps* ops;
    void* opaque;
    uint64_t features;
    const void* config;
    unsigned config_size;
    FILE* trace;

    /* The transport owns the queue storage and DMA address space. */
    VirtioQueue* queues;
    const DMAAddressSpace* dma;
    VirtioNotify notify;
    DeferredWork* work;
    uint64_t driver_features;
    uint32_t status;
    uint8_t generation;
};

void virtio_init(VirtioDevice* dev, VirtioQueue* queues, const DMAAddressSpace* dma,
                 VirtioNotify notify);
void virtio_bind_transport(VirtioDevice* dev, DeviceState* transport);
void virtio_cleanup(VirtioDevice* dev);
uint64_t virtio_read_config(const VirtioDevice* dev, uint64_t offset, unsigned size);
void virtio_write_config(VirtioDevice* dev, uint64_t offset, uint64_t value, unsigned size);
void virtio_config_changed(VirtioDevice* dev);
uint32_t virtio_features(const VirtioDevice* dev, unsigned select);
void virtio_set_features(VirtioDevice* dev, unsigned select, uint32_t features);
void virtio_resume_dma(VirtioDevice* dev);
void virtio_set_status(VirtioDevice* dev, uint32_t status);
bool virtio_driver_ready(const VirtioDevice* dev);
VirtioQueue* virtio_queue_config(VirtioDevice* dev, unsigned index);
void virtio_queue_set_size(VirtioDevice* dev, unsigned index, uint64_t size);
void virtio_queue_set_ready(VirtioDevice* dev, unsigned index, bool ready);
/* Pending requests remain available until the device can complete them. */
void virtio_process_queue(VirtioDevice* dev, unsigned index);

uint64_t virtio_iov_size(const struct iovec* iov, unsigned count);
size_t virtio_iov_read(const struct iovec* iov, unsigned count, size_t offset,
                       void* buffer, size_t size);
size_t virtio_iov_write(const struct iovec* iov, unsigned count, size_t offset,
                        const void* buffer, size_t size);

#endif
