/* Single-port VirtIO console and a host vsock service. Both use the
 * machine poll loop and own their buffers across partial host writes. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/virtio/virtio-stream.h"

#include <linux/virtio_ids.h>
#include <linux/virtio_vsock.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>

enum { RX,
       TX,
       EVENT };
enum { HOST_CID = 2,
       BUFFER_SIZE = 65536 };

typedef struct VirtioStream {
    VirtioDevice* dev;
    int fd, poll;
    char* path;
    uint8_t output[BUFFER_SIZE];
    size_t pos, end;
    bool rx_wait, tx_wait, eof;

    /* Port zero selects a plain console. Vsock credit counters wrap at 32 bits. */
    uint64_t guest_cid;
    uint32_t service, peer, sent, forwarded, peer_alloc, peer_fwd, peer_shutdown;
    bool connected, credit, peer_closed;
    struct virtio_vsock_hdr reply;
} VirtioStream;

static int open_stream(int fd, const char* path) {
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    if (path) {
        if (strlen(path) >= sizeof(sa.sun_path)) {
            errno = ENAMETOOLONG;
            return -1;
        }
        strcpy(sa.sun_path, path);
        fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd >= 0 && connect(fd, (struct sockaddr*)&sa, sizeof(sa)) < 0) {
            int error = errno;
            close(fd);
            errno = error;
            return -1;
        }
        return fd;
    }
    int type;
    socklen_t len = sizeof(type);
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) < 0) {
        return -1;
    }
    len = sizeof(sa);
    if (getpeername(fd, (struct sockaddr*)&sa, &len) < 0) {
        return -1;
    }
    if (type != SOCK_STREAM || sa.sun_family != AF_UNIX) {
        errno = EINVAL;
        return -1;
    }
    return fcntl(fd, F_DUPFD_CLOEXEC, 0);
}

static void close_session(VirtioStream* s) {
    /* A connected Unix stream belongs to exactly one vsock session.
     * Only path= can open a fresh stream. Keep an unused fd across reset. */
    if (s->connected) {
        close(s->fd);
        s->fd = -1;
    }
    s->connected = s->credit = s->peer_closed = false;
    s->sent = s->forwarded = s->peer_alloc = s->peer_fwd = s->peer_shutdown = 0;
    s->pos = s->end = 0;
}

static void flush_output(VirtioStream* s) {
    while (s->pos < s->end) {
        ssize_t n = send(s->fd, s->output + s->pos, s->end - s->pos,
                         MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        }
        if (n <= 0) {
            s->eof = true;
            break;
        }
        s->pos += n;
        s->forwarded += n;
        s->credit = s->service != 0;
    }
    s->pos = s->end = 0;
}

static struct virtio_vsock_hdr packet(const VirtioStream* s, unsigned op) {
    return (struct virtio_vsock_hdr){
        .src_cid = cpu_to_le64(HOST_CID),
        .dst_cid = s->guest_cid,
        .src_port = cpu_to_le32(s->service),
        .dst_port = cpu_to_le32(s->peer),
        .type = cpu_to_le16(VIRTIO_VSOCK_TYPE_STREAM),
        .op = cpu_to_le16(op),
        .buf_alloc = cpu_to_le32(BUFFER_SIZE),
        .fwd_cnt = cpu_to_le32(s->forwarded),
    };
}

static void reject(VirtioStream* s, const struct virtio_vsock_hdr* hdr) {
    if (le16_to_cpu(hdr->op) != VIRTIO_VSOCK_OP_RST) {
        s->reply = packet(s, VIRTIO_VSOCK_OP_RST);
        s->reply.src_port = hdr->dst_port;
        s->reply.dst_port = hdr->src_port;
    }
}

/* Linux opens the connection to CID 2. Only this device's configured
 * port is routed to the host socket. Other tuples get an explicit RST. */
static bool accept_packet(VirtioStream* s, const struct virtio_vsock_hdr* hdr) {
    unsigned op = le16_to_cpu(hdr->op);
    uint32_t peer = le32_to_cpu(hdr->src_port);
    if (hdr->src_cid != s->guest_cid || le64_to_cpu(hdr->dst_cid) != HOST_CID ||
        le32_to_cpu(hdr->dst_port) != s->service ||
        le16_to_cpu(hdr->type) != VIRTIO_VSOCK_TYPE_STREAM) {
        reject(s, hdr);
        return false;
    }
    if (op == VIRTIO_VSOCK_OP_REQUEST && !s->connected) {
        if (s->path) {
            s->fd = open_stream(-1, s->path);
        }
        if (s->fd < 0) {
            reject(s, hdr);
            return false;
        }
        s->connected = true;
        s->eof = false;
        s->peer = peer;
        s->peer_shutdown = 0;
        s->reply = packet(s, VIRTIO_VSOCK_OP_RESPONSE);
    } else if (!s->connected || s->peer != peer) {
        reject(s, hdr);
        return false;
    } else if (op == VIRTIO_VSOCK_OP_RST) {
        close_session(s);
        return false;
    } else if (op == VIRTIO_VSOCK_OP_SHUTDOWN) {
        uint32_t flags = le32_to_cpu(hdr->flags) &
                         (VIRTIO_VSOCK_SHUTDOWN_RCV | VIRTIO_VSOCK_SHUTDOWN_SEND);
        if (flags & VIRTIO_VSOCK_SHUTDOWN_SEND) {
            shutdown(s->fd, SHUT_WR);
        }
        s->peer_shutdown |= flags;
        /* Match Linux half-close: retain the remaining direction until
         * the peer has shut down both send and receive. */
        if (s->peer_shutdown == (VIRTIO_VSOCK_SHUTDOWN_RCV | VIRTIO_VSOCK_SHUTDOWN_SEND)) {
            s->reply = packet(s, VIRTIO_VSOCK_OP_RST);
            close_session(s);
            return false;
        }
    } else if (op == VIRTIO_VSOCK_OP_CREDIT_REQUEST) {
        s->credit = true;
    } else if (op != VIRTIO_VSOCK_OP_CREDIT_UPDATE && op != VIRTIO_VSOCK_OP_RW) {
        reject(s, hdr);
        return false;
    }
    s->peer_alloc = le32_to_cpu(hdr->buf_alloc);
    s->peer_fwd = le32_to_cpu(hdr->fwd_cnt);
    return op == VIRTIO_VSOCK_OP_RW;
}

static unsigned receive_credit(const VirtioStream* s) {
    if (!s->service) {
        return BUFFER_SIZE;
    }
    if (!s->connected || (s->peer_shutdown & VIRTIO_VSOCK_SHUTDOWN_RCV)) {
        return 0;
    }
    uint32_t outstanding = s->sent - s->peer_fwd;
    return outstanding < s->peer_alloc ? s->peer_alloc - outstanding : 0;
}

static VirtioResult receive(VirtioStream* s, VirtioRequest* req, uint32_t* used) {
    struct virtio_vsock_hdr hdr = s->reply;
    unsigned prefix = s->service ? sizeof(hdr) : 0;
    uint64_t capacity = virtio_iov_size(req->in, req->in_num);
    if (req->out_num || !req->in_num || capacity < prefix) {
        return VIRTIO_INVALID;
    }
    s->rx_wait = false;
    unsigned size = 0;
    if (hdr.op) {
        s->reply.op = 0;
    } else if (s->credit) {
        s->credit = false;
        hdr = packet(s, VIRTIO_VSOCK_OP_CREDIT_UPDATE);
    } else {
        unsigned limit = MIN(receive_credit(s), MIN(BUFFER_SIZE, capacity - prefix));
        if (!limit || s->peer_closed) {
            s->rx_wait = true;
            return VIRTIO_PENDING;
        }
        uint8_t data[BUFFER_SIZE];
        ssize_t n = s->eof ? 0 : recv(s->fd, data, limit, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            s->rx_wait = true;
            return VIRTIO_PENDING;
        }
        if (n <= 0) {
            s->peer_closed = true;
            if (!s->service) {
                return VIRTIO_PENDING;
            }
            hdr = packet(s, VIRTIO_VSOCK_OP_SHUTDOWN);
            hdr.flags = cpu_to_le32(VIRTIO_VSOCK_SHUTDOWN_RCV | VIRTIO_VSOCK_SHUTDOWN_SEND);
        } else {
            size = n;
            virtio_iov_write(req->in, req->in_num, prefix, data, size);
            if (s->service) {
                hdr = packet(s, VIRTIO_VSOCK_OP_RW);
                hdr.len = cpu_to_le32(size);
                s->sent += size;
            }
        }
    }
    if (prefix) {
        virtio_iov_write(req->in, req->in_num, 0, &hdr, prefix);
    }
    *used = prefix + size;
    return VIRTIO_COMPLETE;
}

static VirtioResult transmit(VirtioStream* s, VirtioRequest* req) {
    struct virtio_vsock_hdr hdr;
    unsigned prefix = s->service ? sizeof(hdr) : 0;
    uint64_t size = virtio_iov_size(req->out, req->out_num);
    if (req->in_num || !req->out_num || size < prefix || size - prefix > BUFFER_SIZE) {
        return VIRTIO_INVALID;
    }
    if (s->end || s->reply.op) {
        s->tx_wait = true;
        return VIRTIO_PENDING;
    }
    s->tx_wait = false;
    size -= prefix;
    if (prefix) {
        virtio_iov_read(req->out, req->out_num, 0, &hdr, prefix);
        if (le32_to_cpu(hdr.len) != size) {
            return VIRTIO_INVALID;
        }
        if (!accept_packet(s, &hdr)) {
            size = 0;
        }
    }
    if (size) {
        virtio_iov_read(req->out, req->out_num, prefix, s->output, size);
        s->end = size;
        flush_output(s);
    }
    if (s->service) {
        virtio_process_queue(s->dev, RX);
    }
    return VIRTIO_COMPLETE;
}

static VirtioResult request(void* opaque, VirtioRequest* req, uint32_t* used) {
    VirtioStream* s = opaque;
    *used = 0;
    switch (req->queue) {
    case RX:
        return receive(s, req, used);
    case TX:
        return transmit(s, req);
    case EVENT:
        return VIRTIO_PENDING; /* No transport reset event. */
    default:
        return VIRTIO_INVALID;
    }
}

static void poll_prepare(void* opaque, IoPoll* poll) {
    VirtioStream* s = opaque;
    s->poll = -1;
    if (!virtio_driver_ready(s->dev) || !s->dev->dma->enabled) {
        return;
    }
    short events = s->end ? POLLOUT : 0;
    if (s->dev->queues[RX].ready && s->rx_wait && !s->peer_closed && receive_credit(s)) {
        events |= POLLIN;
    }
    if (events && s->fd >= 0) {
        s->poll = io_poll_add(poll, s->fd, events);
    }
    if (s->tx_wait && !s->end && !s->reply.op) {
        io_poll_limit_timeout(poll, 0);
    }
}

static void poll_dispatch(void* opaque, const IoPoll* poll) {
    VirtioStream* s = opaque;
    short events = io_poll_revents(poll, s->poll);
    if (events && s->end) {
        flush_output(s);
    }
    if (s->tx_wait && !s->end && !s->reply.op) {
        virtio_process_queue(s->dev, TX);
    }
    if (events || s->credit) {
        virtio_process_queue(s->dev, RX);
    }
}

static void bind_device(VirtioDevice* dev) {
    VirtioStream* s = dev->opaque;
    s->dev = dev;
}

static void reset(void* opaque) {
    VirtioStream* s = opaque;
    close_session(s);
    s->rx_wait = s->tx_wait = s->eof = false;
    s->reply.op = 0;
}

static void destroy(void* opaque) {
    VirtioStream* s = opaque;
    if (s->fd >= 0) {
        close(s->fd);
    }
    free(s->path);
    free(s);
}

bool virtio_stream_init(VirtioDevice* dev, DeviceKind kind, int fd, const char* path,
                        uint32_t cid, uint32_t port) {
#define STREAM_OPS(model, type, count)                                               \
    {                                                                                \
        .kind = model, .id = type, .queues = count, .queue_size = 128,               \
        .request = request, .bind = bind_device, .reset = reset, .destroy = destroy, \
        .poll_prepare = poll_prepare, .poll_dispatch = poll_dispatch,                \
    }
    static const VirtioDeviceOps console = STREAM_OPS(DEVICE_VIRTIO_CONSOLE, VIRTIO_ID_CONSOLE, 2);
    static const VirtioDeviceOps vsock = STREAM_OPS(DEVICE_VIRTIO_VSOCK, VIRTIO_ID_VSOCK, 3);
#undef STREAM_OPS
    bool is_vsock = kind == DEVICE_VIRTIO_VSOCK;
    if ((kind != DEVICE_VIRTIO_CONSOLE && !is_vsock) || is_vsock != !!port ||
        (is_vsock && (cid < 3 || cid == UINT32_MAX))) {
        errno = EINVAL;
        return false;
    }
    VirtioStream* s = calloc(1, sizeof(*s));
    if (!s) {
        return false;
    }
    s->fd = -1;
    if (path && is_vsock) {
        s->path = strdup(path);
        if (!s->path) {
            free(s);
            return false;
        }
    } else {
        s->fd = open_stream(fd, path);
        if (s->fd < 0) {
            free(s);
            return false;
        }
    }
    s->guest_cid = cpu_to_le64(cid);
    s->service = port;
    *dev = (VirtioDevice){
        .ops = is_vsock ? &vsock : &console,
        .opaque = s,
        .config = is_vsock ? &s->guest_cid : NULL,
        .config_size = is_vsock ? sizeof(s->guest_cid) : 0,
    };
    return true;
}
