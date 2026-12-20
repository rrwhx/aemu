#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "block/block.h"
#include "hw/block/virtio-blk.h"

#include <inttypes.h>
#include <linux/virtio_blk.h>
#include <linux/virtio_ids.h>

enum { SECTOR_SIZE = 512,
       QUEUE_MAX = 1024 };

typedef struct VirtioBlkState {
    BlockBackend* backend;
    uint64_t capacity;
    FILE* trace;
} VirtioBlkState;

static void blk_destroy(void* opaque) {
    VirtioBlkState* s = opaque;
    block_close(s->backend);
    free(s);
}

static bool read_header(struct iovec** iov, unsigned* count,
                        struct virtio_blk_outhdr* req) {
    uint8_t* header = (uint8_t*)req;
    size_t left = sizeof(*req);
    while (left && *count) {
        struct iovec* buf = *iov;
        size_t len = MIN(left, buf->iov_len);
        memcpy(header, buf->iov_base, len);
        header += len;
        left -= len;
        buf->iov_len -= len;
        if (buf->iov_len) {
            buf->iov_base = (uint8_t*)buf->iov_base + len;
        } else {
            ++*iov;
            --*count;
        }
    }
    return left == 0;
}

static uint8_t execute_request(VirtioBlkState* s, uint64_t features,
                               const struct virtio_blk_outhdr* req,
                               const struct iovec* out, unsigned out_num,
                               const struct iovec* in, unsigned in_num,
                               uint32_t* used_len) {
    uint32_t type = ldl_le_p(&req->type);
    uint64_t sector = ldq_le_p(&req->sector);
    uint64_t out_size = virtio_iov_size(out, out_num);
    uint64_t in_size = virtio_iov_size(in, in_num);
    bool writeback = features & (UINT64_C(1) << VIRTIO_BLK_F_FLUSH);

    if (s->trace) {
        fprintf(s->trace, "virtio-blk: type=%u sector=%" PRIu64 " out=%" PRIu64 " in=%" PRIu64 "\n",
                type, sector, out_size, in_size);
    }
    if (type == VIRTIO_BLK_T_FLUSH) {
        if (!writeback) {
            return VIRTIO_BLK_S_UNSUPP;
        }
        if (out_size || in_size) {
            return VIRTIO_BLK_S_IOERR;
        }
        return block_flush(s->backend) ? VIRTIO_BLK_S_OK : VIRTIO_BLK_S_IOERR;
    }
    if (type != VIRTIO_BLK_T_IN && type != VIRTIO_BLK_T_OUT) {
        return VIRTIO_BLK_S_UNSUPP;
    }

    bool write = type == VIRTIO_BLK_T_OUT;
    uint64_t capacity = le64_to_cpu(s->capacity);
    uint64_t len = write ? out_size : in_size;
    if ((write ? in_size : out_size) || len % SECTOR_SIZE ||
        len >= UINT32_MAX || sector > capacity ||
        len / SECTOR_SIZE > capacity - sector) {
        return VIRTIO_BLK_S_IOERR;
    }
    bool ok = block_transfer(s->backend, write ? out : in, write ? out_num : in_num,
                             sector * SECTOR_SIZE, write, used_len);
    /* Without CONFIG_WCE, FLUSH negotiation also selects write-back. */
    if (ok && write && !writeback) {
        ok = block_flush(s->backend);
    }
    return ok ? VIRTIO_BLK_S_OK : VIRTIO_BLK_S_IOERR;
}

static VirtioResult blk_request(void* opaque, VirtioRequest* request, uint32_t* used) {
    VirtioBlkState* s = opaque;
    if (!request->out_num || !request->in_num) {
        return VIRTIO_INVALID;
    }
    struct iovec *out = request->out, *in = request->in;
    unsigned out_num = request->out_num, in_num = request->in_num;
    struct iovec* tail = &in[in_num - 1];
    uint8_t* status = (uint8_t*)tail->iov_base + --tail->iov_len;
    struct virtio_blk_outhdr req;
    if (!read_header(&out, &out_num, &req)) {
        return VIRTIO_INVALID;
    }
    *used = 1; /* The status byte is device-writable. */
    uint8_t result = execute_request(s, request->features, &req,
                                     out, out_num, in, in_num, used);
    *status = result;
    if (s->trace) {
        fprintf(s->trace, "virtio-blk: completed head=%u status=%u used=%u\n",
                request->head, result, *used);
    }
    return VIRTIO_COMPLETE;
}

bool virtio_blk_init(VirtioDevice* dev, const VirtioBlkConfig* config) {
    static const VirtioDeviceOps ops = {
        .kind = DEVICE_VIRTIO_BLK,
        .id = VIRTIO_ID_BLOCK,
        .queues = 1,
        .queue_size = QUEUE_MAX,
        .request = blk_request,
        .destroy = blk_destroy,
    };
    VirtioBlkState* s = calloc(1, sizeof(*s));
    if (!s) {
        return false;
    }
    s->backend = block_open(&config->disk);
    if (!s->backend) {
        int saved_errno = errno;
        free(s);
        errno = saved_errno;
        return false;
    }
    s->trace = config->trace;
    s->capacity = cpu_to_le64(block_length(s->backend) / SECTOR_SIZE);
    *dev = (VirtioDevice){
        .ops = &ops,
        .opaque = s,
        .features = UINT64_C(1) << (config->disk.readonly ? VIRTIO_BLK_F_RO : VIRTIO_BLK_F_FLUSH),
        .config = &s->capacity,
        .config_size = sizeof(s->capacity),
        .trace = s->trace,
    };
    return true;
}
