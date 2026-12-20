#include "qemu/osdep.h"
#include "hw/virtio/virtio-rng.h"

#include <fcntl.h>
#include <linux/virtio_ids.h>

typedef struct VirtioRng {
    int fd;
} VirtioRng;

static void rng_destroy(void* opaque) {
    VirtioRng* rng = opaque;
    close(rng->fd);
    free(rng);
}

static VirtioResult rng_request(void* opaque, VirtioRequest* req, uint32_t* used) {
    VirtioRng* rng = opaque;
    if (req->out_num || !req->in_num) {
        return VIRTIO_INVALID;
    }
    /* Entropy requests may complete after supplying part of the buffer. */
    size_t size = MIN(req->in[0].iov_len, 4096);
    ssize_t count;
    do {
        count = read(rng->fd, req->in[0].iov_base, size);
    } while (count < 0 && errno == EINTR);
    if (count <= 0) {
        return VIRTIO_INVALID;
    }
    *used = count;
    return VIRTIO_COMPLETE;
}

bool virtio_rng_init(VirtioDevice* dev) {
    static const VirtioDeviceOps ops = {
        .kind = DEVICE_VIRTIO_RNG,
        .id = VIRTIO_ID_RNG,
        .queues = 1,
        .queue_size = 8,
        .request = rng_request,
        .destroy = rng_destroy,
    };
    VirtioRng* rng = malloc(sizeof(*rng));
    if (!rng) {
        return false;
    }
    rng->fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (rng->fd < 0) {
        free(rng);
        return false;
    }
    *dev = (VirtioDevice){.ops = &ops, .opaque = rng};
    return true;
}
