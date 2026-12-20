#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/virtio/virtio-net.h"
#include "net/backend.h"

#include <linux/if_ether.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_net.h>
#include <sys/random.h>

enum { RX_QUEUE,
       TX_QUEUE,
       /* Without GSO or mergeable buffers, Linux RX buffers hold one
        * Ethernet frame including a VLAN tag plus the 12-byte header. */
       RX_FRAME_MAX = ETH_FRAME_LEN + 4 };

typedef struct VirtioNet {
    VirtioDevice* device;
    NetBackend* backend;
    uint8_t mac[6];
    size_t rx_size;
    uint8_t rx[NET_FRAME_MAX], tx[NET_FRAME_MAX];
} VirtioNet;

static void net_receive(void* opaque, const uint8_t* data, size_t size) {
    VirtioNet* net = opaque;
    /* Host connections keep polling during reset. Only a running driver
     * can retain a frame while RX buffers or DMA are unavailable. */
    if (!net->device || !virtio_driver_ready(net->device) ||
        !size || size > RX_FRAME_MAX || net->rx_size) {
        return;
    }
    memcpy(net->rx, data, size);
    net->rx_size = size;
    virtio_process_queue(net->device, RX_QUEUE);
}

static VirtioResult receive_request(VirtioNet* net, VirtioRequest* req, uint32_t* used) {
    if (req->out_num || !req->in_num) {
        return VIRTIO_INVALID;
    }
    if (!net->rx_size) {
        return VIRTIO_PENDING;
    }
    struct virtio_net_hdr_v1 header = {0};
    stw_le_p(&header.num_buffers, 1);
    size_t size = sizeof(header) + net->rx_size;
    if (virtio_iov_size(req->in, req->in_num) >= size) {
        virtio_iov_write(req->in, req->in_num, 0, &header, sizeof(header));
        virtio_iov_write(req->in, req->in_num, sizeof(header), net->rx, net->rx_size);
        *used = size;
    }
    net->rx_size = 0;
    return VIRTIO_COMPLETE;
}

static VirtioResult transmit_request(VirtioNet* net, VirtioRequest* req) {
    struct virtio_net_hdr_v1 header;
    uint64_t total = virtio_iov_size(req->out, req->out_num);
    if (req->in_num || total < sizeof(header) ||
        total - sizeof(header) > sizeof(net->tx) ||
        virtio_iov_read(req->out, req->out_num, 0, &header, sizeof(header)) != sizeof(header)) {
        return VIRTIO_INVALID;
    }
    size_t size = total - sizeof(header);
    if (size >= 14 && !header.flags && header.gso_type == VIRTIO_NET_HDR_GSO_NONE) {
        virtio_iov_read(req->out, req->out_num, sizeof(header), net->tx, size);
        net->backend->ops->send(net->backend, net->tx, size);
    }
    return VIRTIO_COMPLETE;
}

static VirtioResult net_request(void* opaque, VirtioRequest* req, uint32_t* used) {
    VirtioNet* net = opaque;
    if (req->queue == RX_QUEUE) {
        return receive_request(net, req, used);
    }
    return transmit_request(net, req);
}

static void net_bind(VirtioDevice* dev) {
    VirtioNet* net = dev->opaque;
    net->device = dev;
}

static void net_reset(void* opaque) {
    VirtioNet* net = opaque;
    net->rx_size = 0;
}

static void net_poll_prepare(void* opaque, IoPoll* poll) {
    VirtioNet* net = opaque;
    net->backend->ops->poll_prepare(net->backend, poll);
}

static void net_poll_dispatch(void* opaque, const IoPoll* poll) {
    VirtioNet* net = opaque;
    net->backend->ops->poll_dispatch(net->backend, poll);
}

static void net_destroy(void* opaque) {
    VirtioNet* net = opaque;
    net->backend->ops->destroy(net->backend);
    free(net);
}

bool virtio_net_init(VirtioDevice* dev, const NetOptions* opts) {
    static const VirtioDeviceOps ops = {
        .kind = DEVICE_VIRTIO_NET,
        .id = VIRTIO_ID_NET,
        .queues = 2,
        .queue_size = 256,
        .request = net_request,
        .bind = net_bind,
        .reset = net_reset,
        .destroy = net_destroy,
        .poll_prepare = net_poll_prepare,
        .poll_dispatch = net_poll_dispatch,
    };
    VirtioNet* net = calloc(1, sizeof(*net));
    if (!net) {
        return false;
    }
    if (getrandom(net->mac, sizeof(net->mac), 0) != sizeof(net->mac)) {
        memcpy(net->mac, (const uint8_t[]){0x52, 0x54, 0, 0x12, 0x34, 0x56}, sizeof(net->mac));
    }
    net->mac[0] = (net->mac[0] & 0xfc) | 2;
    net->backend = net_backend_open(opts, net_receive, net);
    if (!net->backend) {
        free(net);
        return false;
    }
    *dev = (VirtioDevice){
        .ops = &ops,
        .opaque = net,
        .features = UINT64_C(1) << VIRTIO_NET_F_MAC,
        .config = net->mac,
        .config_size = sizeof(net->mac),
    };
    return true;
}
